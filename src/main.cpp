#ifdef FASTBOOK_AF_XDP
#include "af_xdp_source.hpp"
#endif
#include "feed_handler.hpp"
#include "file_source.hpp"
#include "itch_parser.hpp"
#include "length_prefix_framer.hpp"
#include "logger.hpp"
#include "mcast_udp_source.hpp"
#include "mold_udp64_framer.hpp"
#include "retransmit_recoverer.hpp"
#include "seqlock.hpp"
#include "sync_ts.hpp"
#include "types.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <ctime>
#include <exception>
#include <fstream>
#include <getopt.h>
#include <memory>
#include <optional>
#include <print>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <variant>

struct Args {
  fs::path config_fpath;
  std::optional<Exchange> exchange;
  const char *exchange_name{nullptr};
  // Exactly one source: a capture file to replay, or a UDP feed (a multicast
  // group, or a local ip for unicast).
  const char *file{nullptr};
  const char *mcast_group{nullptr};
  const char *iface{"0.0.0.0"};
  const char *hwts_iface{nullptr};
  const char *xdp_iface{nullptr};
  std::chrono::seconds warmup{0};
  uint16_t port{0};
  const char *rerequest_ip{"127.0.0.1"};
  uint16_t rerequest_port{0};
  std::optional<fs::path> symbol_sizes_fpath{std::nullopt};
  std::optional<fs::path> write_sizes_fpath{std::nullopt};
};

std::string usage(const char *prog) {
  std::ostringstream ss;

  ss << "Usage:\n"
     << "  " << prog << " -e <exchange> -c <thread-config> -f <capture-file>\n"
     << "  " << prog
     << " -e <exchange> -c <thread-config> -g <group-or-local-ip> -p <port> "
        "-P <rerequest-port> [-i <iface-ip>] [-R <rerequest-ip>] [-t <nic> | "
        "-x "
        "<nic>] [-w <seconds>]\n"
     << "\n"
     << "  -e, --exchange  nasdaq | cme | cboe | nyse | eurex\n"
     << "  -c, --config    thread config (feed and builder cores)\n"
     << "  -f, --file      replay a capture file\n"
     << "  -g, --group     multicast group to join, or a local ip (e.g. "
        "0.0.0.0) for a unicast feed\n"
     << "  -p, --port      feed port\n"
     << "  -i, --iface     local interface ip for the group (default "
        "0.0.0.0)\n"
     << "  -R, --rerequest-ip    MoldUDP64 re-request server ip (default "
        "127.0.0.1)\n"
     << "  -P, --rerequest-port  MoldUDP64 re-request server port\n"
     << "  -t, --hw-timestamps   stamp datagrams with this NIC's clock (e.g. "
        "enp0s31f6, needs root)\n"
     << "  -x, --xdp       receive the feed with AF_XDP on this NIC, queue 0 "
        "(needs root)\n"
     << "  -w, --warmup    seconds before latency is recorded (default 0)\n"
     << "  -s, --symbol-sizes  file containing the mappings to symbols and "
        "sizes\n"
     << "  -S, --write-sizes   write each symbol's peak live orders here at "
        "the end of the day\n"
     << "  -h, --help      print this message\n";

  return ss.str();
}

bool parse_port(std::string_view s, uint16_t &out) {
  const char *end = s.data() + s.size();
  auto [ptr, ec] = std::from_chars(s.data(), end, out);
  return ec == std::errc{} && ptr == end && out != 0;
}

bool parse_args(int argc, char *argv[], Args &args) {
  static option long_opts[] = {
      {"exchange", required_argument, nullptr, 'e'},
      {"config", required_argument, nullptr, 'c'},
      {"file", required_argument, nullptr, 'f'},
      {"group", required_argument, nullptr, 'g'},
      {"port", required_argument, nullptr, 'p'},
      {"iface", required_argument, nullptr, 'i'},
      {"rerequest-ip", required_argument, nullptr, 'R'},
      {"rerequest-port", required_argument, nullptr, 'P'},
      {"hw-timestamps", required_argument, nullptr, 't'},
      {"xdp", required_argument, nullptr, 'x'},
      {"warmup", required_argument, nullptr, 'w'},
      {"symbol-sizes", required_argument, nullptr, 's'},
      {"write-sizes", required_argument, nullptr, 'S'},
      {"help", no_argument, nullptr, 'h'},
      {nullptr, 0, nullptr, 0}};

  int opt;
  while ((opt = getopt_long(argc, argv, ":e:c:f:g:p:i:R:P:t:x:w:s:S:h",
                            long_opts, nullptr)) != -1) {
    switch (opt) {
    case 'e':
      args.exchange = str_to_exchange(optarg);
      args.exchange_name = optarg;
      if (!args.exchange.has_value()) {
        LOG_ERROR("Unknown exchange '{}'", optarg);
        return false;
      }
      break;
    case 'c':
      args.config_fpath = fs::path(optarg);
      break;
    case 'f':
      args.file = optarg;
      break;
    case 'g':
      args.mcast_group = optarg;
      break;
    case 'p':
      if (!parse_port(optarg, args.port)) {
        LOG_ERROR("Invalid port '{}'", optarg);
        return false;
      }
      break;
    case 'i':
      args.iface = optarg;
      break;
    case 'R':
      args.rerequest_ip = optarg;
      break;
    case 'P':
      if (!parse_port(optarg, args.rerequest_port)) {
        LOG_ERROR("Invalid re-request port '{}'", optarg);
        return false;
      }
      break;
    case 't':
      args.hwts_iface = optarg;
      break;
    case 'x':
      args.xdp_iface = optarg;
      break;
    case 'w': {
      std::string_view sv(optarg);
      uint32_t secs = 0;
      auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), secs);
      if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        LOG_ERROR("Invalid warmup '{}'", optarg);
        return false;
      }
      args.warmup = std::chrono::seconds{secs};
      break;
    }
    case 's':
      args.symbol_sizes_fpath = fs::path(optarg);
      break;
    case 'S':
      args.write_sizes_fpath = fs::path(optarg);
      break;
    case 'h':
      return false;
    case ':':
      LOG_ERROR("Option '{}' requires an argument", argv[optind - 1]);
      return false;
    default:
      LOG_ERROR("Unknown option '{}'", argv[optind - 1]);
      return false;
    }
  }

  if (optind < argc) {
    LOG_ERROR("Unexpected argument '{}'", argv[optind]);
    return false;
  }

  if (!args.exchange.has_value() || args.config_fpath.empty()) {
    LOG_ERROR("--exchange and --config are required");
    return false;
  }

  bool live = args.mcast_group != nullptr || args.port != 0;
  if ((args.file != nullptr) == live) {
    LOG_ERROR("Pass either --file, or --group and --port");
    return false;
  }

  if (live && (args.mcast_group == nullptr || args.port == 0)) {
    LOG_ERROR("--group and --port go together");
    return false;
  }

  if (live && args.rerequest_port == 0) {
    LOG_ERROR("--rerequest-port is required with --group");
    return false;
  }

  if (!live && (args.hwts_iface != nullptr || args.xdp_iface != nullptr)) {
    LOG_ERROR("--hw-timestamps and --xdp need a UDP feed (--group and --port)");
    return false;
  }

  if (args.hwts_iface != nullptr && args.xdp_iface != nullptr) {
    LOG_ERROR("--hw-timestamps does not work with --xdp: AF_XDP gets no card "
              "stamp on this path");
    return false;
  }

#ifndef FASTBOOK_AF_XDP
  if (args.xdp_iface != nullptr) {
    LOG_ERROR("--xdp: this build has no AF_XDP (needs libbpf, libxdp, clang "
              "and bpftool)");
    return false;
  }
#endif

  return true;
}

// Different types of FeedHandlers, based on what the system currently supports.
using ItchFile =
    FeedHandler<FileSource, LengthPrefixFramer<true, 4096>, ITCHParser>;
using NasdaqMoldUDP = FeedHandler<McastUDPSource, MoldUDP64Framer, ITCHParser,
                                  MoldRetransmitRecoverer>;
#ifdef FASTBOOK_AF_XDP
using NasdaqMoldXDP = FeedHandler<AfXDPSource, MoldUDP64Framer, ITCHParser,
                                  MoldRetransmitRecoverer>;
using Pipeline =
    std::variant<std::monostate, ItchFile, NasdaqMoldUDP, NasdaqMoldXDP>;
#else
using Pipeline = std::variant<std::monostate, ItchFile, NasdaqMoldUDP>;
#endif

using namespace std::chrono_literals;
inline constexpr std::chrono::microseconds REREQUEST_REPLY_TIMEOUT = 100ms;
inline constexpr std::chrono::microseconds MAX_RECOVERY_TIME = 5s;
inline constexpr uint32_t MAX_REREQUEST_ATTEMPTS = 5;
inline constexpr uint16_t MAX_MESSAGES_PER_REREQUEST = 1000;

template <class... Ts> struct overloaded : Ts... {
  using Ts::operator()...;
};

template <class FH>
int run_until_done(FH &fh, const sigset_t &sigs, std::chrono::seconds warmup) {
  if (!fh.start(warmup)) {
    return 1;
  }

  const timespec poll_interval{.tv_sec = 0, .tv_nsec = 10'000'000};
  int sig = -1;
  while (sig < 0 && !fh.feed_finished()) {
    sig = sigtimedwait(&sigs, nullptr, &poll_interval);
  }

  if (sig > 0) {
    LOG_INFO("Received {}, shutting down",
             sig == SIGINT ? "SIGINT" : "SIGTERM");
  } else {
    LOG_INFO("Feed finished, draining the builders");
  }

  fh.stop_and_wait();
  return 0;
}

static bool
init_symbol_map(const fs::path &symbol_sizes_fpath,
                std::unordered_map<std::string, size_t> &symbol_sizes) {
  std::ifstream in(symbol_sizes_fpath);
  if (!in) {
    LOG_ERROR("Cannot open symbol sizes file '{}'",
              symbol_sizes_fpath.string());
    return false;
  }

  std::string symbol;
  size_t peak{};
  while (in >> symbol >> peak) {
    if (peak > 0) {
      size_t &entries = symbol_sizes[symbol];
      entries = std::max(entries, std::bit_ceil(peak * 2 + 1));
    }
  }

  if (!in.eof()) {
    LOG_ERROR("Bad line in symbol sizes file '{}', at symbol '{}'",
              symbol_sizes_fpath.string(), symbol);
    return false;
  }

  return true;
}

int main(int argc, char *argv[]) {
  Args args;
  if (!parse_args(argc, argv, args)) {
    std::print(stderr, "{}", usage(argv[0]));
    return 1;
  }

  // We only want the main thread to receive the stop signals
  // Block them before threads are created so that they inherit the block mask.
  sigset_t sigs;
  sigemptyset(&sigs);
  sigaddset(&sigs, SIGINT);
  sigaddset(&sigs, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &sigs, nullptr);

  std::jthread log_thread(logger::logger_thread);
  SeqLock<sync_ts::SyncParams> sync;
  std::optional<sync_ts::ClockSync> clock;

  std::unordered_map<std::string, size_t> symbol_sizes;
  if (args.symbol_sizes_fpath.has_value() &&
      !init_symbol_map(*args.symbol_sizes_fpath, symbol_sizes)) {
    return 1;
  }

  auto pipeline = std::make_unique<Pipeline>();

  try {
    switch (*args.exchange) {
    case Exchange::NASDAQ: {
      if (args.file != nullptr) {
        pipeline->emplace<ItchFile>(args.config_fpath, sync, symbol_sizes,
                                    args.write_sizes_fpath, args.file);
        break;
      }

      auto recoverer = [&args] {
        return MoldRetransmitRecoverer(
            args.rerequest_ip, args.rerequest_port, REREQUEST_REPLY_TIMEOUT,
            MAX_RECOVERY_TIME, MAX_REREQUEST_ATTEMPTS,
            MAX_MESSAGES_PER_REREQUEST);
      };

#ifdef FASTBOOK_AF_XDP
      if (args.xdp_iface != nullptr) {
        pipeline->emplace<NasdaqMoldXDP>(args.config_fpath, recoverer(), sync,
                                         symbol_sizes, args.write_sizes_fpath,
                                         args.xdp_iface, 0, args.port);
        break;
      }
#endif

      if (args.hwts_iface != nullptr) {
        clock.emplace("/dev/ptp0", sync);
      }
      pipeline->emplace<NasdaqMoldUDP>(
          args.config_fpath, recoverer(), sync, symbol_sizes,
          args.write_sizes_fpath, args.iface, args.mcast_group, args.port,
          args.hwts_iface);
      break;
    }
    case Exchange::CME:
    case Exchange::CBOE:
    case Exchange::NYSE:
    case Exchange::EUREX:
      LOG_ERROR("Exchange '{}' is not supported yet", args.exchange_name);
      return 1;
    }
  } catch (const std::exception &e) {
    LOG_ERROR("Failed to create the pipeline: {}", e.what());
    return 1;
  }

  return std::visit(overloaded{[](std::monostate) { return 1; },
                               [&sigs, &args](auto &fh) {
                                 return run_until_done(fh, sigs, args.warmup);
                               }},
                    *pipeline);
}
