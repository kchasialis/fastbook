#pragma once

#include "buffer_pool.hpp"
#include "event_queue.hpp"
#include "framer.hpp"
#include "logger.hpp"
#include "parser.hpp"
#include "profiling.hpp"
#include "recovery.hpp"
#include "sync_ts.hpp"
#include "threading.hpp"
#include "transport.hpp"
#include "types.hpp"
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <pthread.h>
#include <span>
#include <sys/types.h>
#include <vector>
#include <x86intrin.h>

template <Transport Src, Framer F, Parser P, Recoverer<F> R> class VenueFeed {
private:
  Src &src_;
  std::vector<EventProducer> producers_;
  F framer_;
  R &recoverer_;
  std::atomic<bool> stop_requested_;
  std::atomic<bool> finished_;
  uint64_t queue_full_{0};
  uint64_t malformed_{0};
  uint64_t no_stamp_{0};
  uint64_t stamp_ahead_{0};
  uint64_t rx_tsc_{0};
  uint64_t record_from_{0};
  bufpool::BufferPool &bp_ref_;
  profiling::Histogram card_to_feed_;
  SeqLock<sync_ts::SyncParams> &sync_;
  std::array<InstrumentInfo, MAX_INSTRUMENTS> &instruments_;
  bool day_complete_{false};

  static constexpr uint32_t MAX_RECOVERIES = 3;

  void on_framer_error(std::span<const std::byte>, StreamError) noexcept {
    LOG_ERROR("Malformed stream, message boundaries are lost, stopping");
    stop();
  }

  void on_framer_error(std::span<const std::byte> buf,
                       SequencedError e) noexcept {
    for (uint32_t i = 0; i < MAX_RECOVERIES; i++) {
      switch (e) {
      case SequencedError::Gap: {
        auto rec = recoverer_.recover(framer_, *this);
        if (!rec) {
          LOG_ERROR("Recovery failed with error {}, stopping",
                    static_cast<unsigned>(rec.error()));
          stop();
          return;
        }
        auto ret = framer_.feed(buf, *this);
        if (ret) {
          return;
        }
        e = ret.error();
        break;
      }
      case SequencedError::Malformed: {
        malformed_++;
        LOG_WARN("Malformed datagram dropped");
        return;
      }
      case SequencedError::SessionChanged: {
        LOG_ERROR("Session changed, stopping");
        stop();
        return;
      }
      case SequencedError::EndOfSession: {
        stop();
        return;
      }
      default:
        assert(false);
        __builtin_unreachable();
      }
    }

    LOG_ERROR("Gap still open after {} recoveries, stopping", MAX_RECOVERIES);
    stop();
  }

  uint64_t get_tstamp(std::optional<int64_t> ts) noexcept {
    const uint64_t now = __rdtsc();
    if (!ts.has_value()) {
      if (now >= record_from_) {
        ++no_stamp_;
      }
      return now;
    }

    const sync_ts::SyncParams params = sync_.read();
    const auto tsc = static_cast<uint64_t>(
        params.tsc0 +
        static_cast<int64_t>(params.a * static_cast<double>(*ts - params.ts0)));
    if (now < record_from_) {
      return tsc;
    }
    if (tsc > now) [[unlikely]] {
      ++stamp_ahead_;
    } else {
      card_to_feed_.record(now - tsc);
    }
    return tsc;
  }

public:
  VenueFeed(Src &src, R &recoverer, std::array<EventQueue, N_SHARDS> &queues,
            bufpool::BufferPool &bp_ref, SeqLock<sync_ts::SyncParams> &sync,
            std::array<InstrumentInfo, MAX_INSTRUMENTS> &instruments)
      : src_(src), recoverer_(recoverer), stop_requested_(false),
        finished_(false), bp_ref_(bp_ref), sync_(sync),
        instruments_(instruments) {
    static_assert(MessageSink<VenueFeed>);
    static_assert(EventSink<VenueFeed>);

    producers_.reserve(queues.size());
    for (auto &queue : queues) {
      producers_.emplace_back(queue.producer());
    }
  }

  void on_event(const MboEvent &e) noexcept {
    static_assert(std::has_single_bit(N_SHARDS));
    MboEvent stamped = e;
    stamped.rx_tsc = rx_tsc_;
    EventProducer &producer = producers_[stamped.instrument & (N_SHARDS - 1)];
    if (producer.push(stamped)) [[likely]] {
      return;
    }

    if (stamped.rx_tsc >= record_from_) {
      queue_full_++;
    }
    while (!producer.push(stamped)) {
      if (stop_requested_.load(std::memory_order_relaxed)) {
        return;
      }
    }
  }

  void on_message(std::span<const std::byte> b) noexcept { P::parse(b, *this); }

  void on_instrument(const InstrumentInfo &info) noexcept {
    instruments_[info.instrument] = info;
  }

  void on_end_of_day() { day_complete_ = true; }

  void run(uint32_t core, SchedPolicy sched, StartGate &gate) noexcept {
    std::string tname = "feed_" + std::to_string(core);
    if (!pin_and_prioritize(pthread_self(), core, sched)) {
      LOG_ERROR("Failed to pin thread to core: {}", core);
      goto failed;
    }

    if (pthread_setname_np(pthread_self(), tname.c_str()) != 0) {
      LOG_ERROR("Failed to set thread name {} for core: {}", tname.c_str(),
                core);
      goto failed;
    }

    bufpool::thread_init();
    logger::thread_init();

    gate.ready.count_down();
    gate.go.wait();

    while (!stop_requested_.load(std::memory_order_relaxed)) {
      auto buf = src_.next();
      if (!buf.has_value()) {
        auto err = buf.error();
        switch (err) {
        case TransportStatus::WouldBlock:
          break;
        case TransportStatus::Eof:
        case TransportStatus::Error:
          stop();
          break;
        default:
          __builtin_unreachable();
          break;
        }
        continue;
      }
      rx_tsc_ = get_tstamp(buf->timestamp());
      auto ret = framer_.feed(buf->bytes(), *this);
      if (!ret.has_value()) [[unlikely]] {
        on_framer_error(buf->bytes(), ret.error());
      }
    }

    finished_.store(true, std::memory_order_relaxed);
    return;

  failed:
    gate.failed.fetch_add(1, std::memory_order_relaxed);
    gate.ready.count_down();
  }

  void stop() noexcept {
    stop_requested_.store(true, std::memory_order_relaxed);
  }

  void set_record_from(uint64_t tsc) noexcept { record_from_ = tsc; }

  [[nodiscard]] bool finished() const noexcept {
    return finished_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] uint64_t queue_full_count() const noexcept {
    return queue_full_;
  }

  [[nodiscard]] uint64_t malformed_count() const noexcept { return malformed_; }

  [[nodiscard]] uint64_t no_stamp_count() const noexcept { return no_stamp_; }

  [[nodiscard]] uint64_t stamp_ahead_count() const noexcept {
    return stamp_ahead_;
  }

  [[nodiscard]] const profiling::Histogram &card_to_feed() const noexcept {
    return card_to_feed_;
  }

  [[nodiscard]] bool day_complete() const noexcept { return day_complete_; }
};