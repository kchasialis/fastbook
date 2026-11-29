#pragma once

#include "event_queue.hpp"
#include "logger.hpp"
#include "spsc_queue.hpp"
#include "sys.hpp"
#include <atomic>
#include <bit>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <sys/mman.h>
#include <thread>
#include <vector>

/*
 * A cold thread that asks kernel for memory while the system is running.
 * This is to avoid having the builders do expensive calls like mmap()
 * and trigger page-faults when their data structures run out of memory.
 * With correct sizing, this should happen very rarely, or never.
 */

class MemoryWorker {
public:
  static constexpr uint32_t QUEUE_SIZE = MAX_BOOKS_PER_SHARD;
  static constexpr size_t UNIT_SIZE = 64ULL * 1024ULL;
  static constexpr size_t CHUNK_SIZE = 2ULL * 1024ULL * 1024ULL;
  static_assert(std::has_single_bit(QUEUE_SIZE),
                "SPSCQueue requires a power of 2");

  static inline void *const ALLOC_FAILED = MAP_FAILED;

  struct Request {
    size_t sz;
    std::atomic<void *> *ht_addr;
  };
  using RequestQueue = SPSCQueue<Request, QUEUE_SIZE>;
  using RequestProducer = RequestQueue::SPSCProducer;

private:
  static constexpr std::chrono::microseconds POLL_PERIOD{100};
  static constexpr std::chrono::microseconds RETRY_PERIOD{10'000};

  std::jthread thread_;
  std::vector<RequestQueue> bb_requests_;
  std::vector<std::atomic<void *>> spare_;
  std::vector<std::pair<void *, size_t>> alloced_;
  std::vector<void *> ready_units_;
  std::atomic<uint32_t> failed_allocs_{0};
  bool failing_{false};

  [[nodiscard]] std::optional<void *> alloc(size_t sz) noexcept {
    auto opt_addr = alloc_mmap(sz);
    if (!opt_addr.has_value()) {
      failed_allocs_.fetch_add(1, std::memory_order_relaxed);
      if (!failing_) {
        LOG_ERROR("MemoryWorker: mmap() of {} bytes failed: errno {}", sz,
                  errno);
        failing_ = true;
      }

      return opt_addr;
    }

    if (failing_) {
      LOG_INFO("MemoryWorker: mmap() works again after {} failed allocations",
               failed_allocs_.load(std::memory_order_relaxed));
      failing_ = false;
    }

    alloced_.emplace_back(opt_addr.value(), sz);

    return opt_addr;
  }

  bool alloc_spare_chunks() {
    uint32_t n_units = CHUNK_SIZE / UNIT_SIZE;
    assert(n_units >= spare_.size());

    auto base = alloc(CHUNK_SIZE);
    if (!base.has_value()) {
      return false;
    }

    char *curr = static_cast<char *>(*base);
    const char *end = curr + CHUNK_SIZE;
    ready_units_.reserve(n_units);
    while (curr < end) {
      ready_units_.push_back(curr);
      curr += UNIT_SIZE;
    }

    return true;
  }

  std::optional<void *> spare_from_ready() {
    if (ready_units_.empty()) {
      if (!alloc_spare_chunks()) {
        return std::nullopt;
      }
    }

    auto *ret = ready_units_.back();
    ready_units_.pop_back();
    return ret;
  }

  void handle_req(const Request &req) {
    auto val = alloc(req.sz);
    req.ht_addr->store(val.value_or(ALLOC_FAILED), std::memory_order_release);
  }

public:
  MemoryWorker(size_t n_builders)
      : bb_requests_(n_builders), spare_(n_builders), failed_allocs_(0) {
    for (auto &spare : spare_) {
      auto val = spare_from_ready();
      if (!val.has_value()) {
        throw std::runtime_error("MemoryWorker:: allocation failed, aborting");
      }
      spare.store(*val, std::memory_order_release);
    }

    thread_ = std::jthread([this](const std::stop_token &st) { run(st); });
  }

  MemoryWorker(const MemoryWorker &) = delete;
  MemoryWorker(MemoryWorker &&) = delete;

  MemoryWorker &operator=(const MemoryWorker &) = delete;
  MemoryWorker &operator=(MemoryWorker &&) = delete;

  ~MemoryWorker() {
    thread_.request_stop();
    thread_.join();
    for (const auto &alloced : alloced_) {
      [[maybe_unused]] int rc = munmap(alloced.first, alloced.second);
      assert(rc == 0);
    }
  }

  [[nodiscard]] uint32_t failed_allocs() const noexcept {
    return failed_allocs_.load(std::memory_order_relaxed);
  }

  RequestProducer get_queue(size_t i) noexcept {
    return bb_requests_[i].producer();
  }

  [[nodiscard]] void *get_spare(uint32_t b_idx) noexcept {
    return spare_[b_idx].exchange(nullptr, std::memory_order_acquire);
  }

  void run(const std::stop_token &st) {
    while (!st.stop_requested()) {
      for (auto &spare : spare_) {
        if (spare.load(std::memory_order_relaxed) == nullptr) {
          auto val = spare_from_ready();
          if (!val.has_value()) {
            continue;
          }
          spare.store(*val, std::memory_order_release);
        }
      }

      for (auto &bb_request : bb_requests_) {
        auto req = bb_request.consumer().pop();
        if (req.has_value()) {
          handle_req(*req);
        }
      }

      std::this_thread::sleep_for(failing_ ? RETRY_PERIOD : POLL_PERIOD);
    }
  }
};