#pragma once

#include "logger.hpp"
#include "profiling.hpp"
#include "seqlock.hpp"
#include "sys.hpp"
#include <stop_token>

#include <chrono>
#include <thread>

#include <fcntl.h>
#include <linux/ptp_clock.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace sync_ts {
struct SyncParams {
  int64_t ts0{0};
  int64_t tsc0{0};
  double a{0.0};
};

using namespace std::chrono_literals;

class ClockSync {
  FdWrapper fd_;
  SeqLock<SyncParams> &sync_;
  SyncParams last_;
  std::jthread thread_;

  int sample(SyncParams &out) const noexcept {
    struct ptp_sys_offset_precise p{};
    if (ioctl(*fd_, PTP_SYS_OFFSET_PRECISE, &p) < 0) {
      return -1;
    }
    auto sample = profiling::sample_clocks();

    auto device = p.device.sec * 1000000000LL + p.device.nsec;
    auto sys_raw = p.sys_monoraw.sec * 1000000000LL + p.sys_monoraw.nsec;
    auto mono_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       sample.mono.time_since_epoch())
                       .count();

    out.ts0 = device;
    out.tsc0 = static_cast<int64_t>(sample.tsc) -
               static_cast<int64_t>(static_cast<double>(mono_ns - sys_raw) /
                                    profiling::ns_per_tick());
    return 0;
  }

  void publish(SyncParams now) noexcept {
    now.a = static_cast<double>(now.tsc0 - last_.tsc0) /
            static_cast<double>(now.ts0 - last_.ts0);
    sync_.write(now);
    last_ = now;
  }

  void run(const std::stop_token &st) noexcept {
    while (!st.stop_requested()) {
      std::this_thread::sleep_for(1s);

      SyncParams now;
      if (sample(now) < 0) {
        LOG_WARN("PTP_SYS_OFFSET_PRECISE failed, keeping the last params");
        continue;
      }
      publish(now);
    }
  }

public:
  ClockSync(const char *ptp_dev, SeqLock<SyncParams> &sync)
      : fd_(open(ptp_dev, O_RDWR)), sync_(sync) {
    check(*fd_, "open(ptp device)");
    check(sample(last_), "ioctl(PTP_SYS_OFFSET_PRECISE)");

    std::this_thread::sleep_for(1s);
    SyncParams now;
    check(sample(now), "ioctl(PTP_SYS_OFFSET_PRECISE)");
    publish(now);
    LOG_INFO("Card clock synced: a = {} ticks per card ns, card {} ppm fast",
             last_.a, (1.0 / (last_.a * profiling::ns_per_tick()) - 1.0) * 1e6);

    thread_ = std::jthread([this](const std::stop_token &st) { run(st); });
  }

  ClockSync(const ClockSync &) = delete;
  ClockSync &operator=(const ClockSync &) = delete;
};
}; // namespace sync_ts
