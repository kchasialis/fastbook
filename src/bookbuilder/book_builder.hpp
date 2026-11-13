#pragma once

#include "event_queue.hpp"
#include "linear_probing_table.hpp"
#include "logger.hpp"
#include "order_book.hpp"
#include "profiling.hpp"
#include "threading.hpp"
#include "types.hpp"
#include <atomic>
#include <cassert>
#include <memory>
#include <vector>
#include <x86intrin.h>

class BookBuilder {
public:
  struct Stats {
    uint64_t msgs{0};
    uint64_t dropped_adds{0};
    uint64_t unknown_oids{0};
    uint64_t stamp_ahead{0};
  };

private:
  using Book = OrderBook<8, 8192>;

  Consumer consumer_;
  std::atomic<bool> stop_;
  Stats stats_;
  uint64_t record_from_;
  profiling::Histogram tick_to_book_;
  LinearProbingTable<instrument_t, Book *> instrument_map_;
  bufpool::BufferPool &bp_ref_;
  std::vector<std::unique_ptr<Book>> owned_books_; // RAII

  Book *get_or_init_book(instrument_t instr) noexcept {
    Book *book = instrument_map_.find(instr);
    if (book == nullptr) [[unlikely]] {
      auto owned = std::make_unique<Book>(bp_ref_);
      book = owned.get();
      owned_books_.push_back(std::move(owned));
      [[maybe_unused]] bool inserted = instrument_map_.insert(instr, book);
      assert(inserted);
    }
    return book;
  }

  void add_order_handler(const MboEvent &mbo) noexcept {
    Book *book = get_or_init_book(mbo.instrument);
    auto exp = book->add_order(mbo.oid, mbo.qty, mbo.price, mbo.side);
    if (!exp.has_value()) [[unlikely]] {
      stats_.dropped_adds++;
      if (exp.error() == Book::AddOrderError::DuplicateOrderId) {
        LOG_WARN("add dropped, duplicate oid: instrument={} oid={}",
                 mbo.instrument, mbo.oid);
      } else {
        LOG_DEBUG("add dropped, levels full: instrument={} oid={} price={}",
                  mbo.instrument, mbo.oid, mbo.price);
      }
    }
  }

  void cancel_order_handler(const MboEvent &mbo) noexcept {
    Book *book = instrument_map_.find(mbo.instrument);
    if (book == nullptr || !book->reduce_order(mbo.oid, mbo.qty)) [[unlikely]] {
      stats_.unknown_oids++;
      LOG_DEBUG("cancel dropped, unknown oid: instrument={} oid={}",
                mbo.instrument, mbo.oid);
    }
  }

  void execute_order_handler(const MboEvent &mbo) noexcept {
    Book *book = instrument_map_.find(mbo.instrument);
    if (book == nullptr || !book->execute_order(mbo.oid, mbo.qty))
        [[unlikely]] {
      stats_.unknown_oids++;
      LOG_DEBUG("execute dropped, unknown oid: instrument={} oid={}",
                mbo.instrument, mbo.oid);
    }
  }

  void delete_order_handler(const MboEvent &mbo) noexcept {
    Book *book = instrument_map_.find(mbo.instrument);
    if (book == nullptr || !book->cancel_order(mbo.oid)) [[unlikely]] {
      stats_.unknown_oids++;
      LOG_DEBUG("delete dropped, unknown oid: instrument={} oid={}",
                mbo.instrument, mbo.oid);
    }
  }

  void replace_order_handler(const MboEvent &mbo) noexcept {
    Book *book = instrument_map_.find(mbo.instrument);
    if (book == nullptr || !book->cancel_order(mbo.orig_oid)) [[unlikely]] {
      stats_.unknown_oids++;
      LOG_DEBUG("replace, unknown orig oid: instrument={} oid={}",
                mbo.instrument, mbo.orig_oid);
    }
    add_order_handler(mbo);
  }

  void handle_event(const MboEvent &mbo) noexcept {
    apply_event(mbo);
    unsigned aux;
    const uint64_t now = __rdtscp(&aux);
    if (mbo.rx_tsc < record_from_) {
      return;
    }
    if (mbo.rx_tsc > now) [[unlikely]] {
      stats_.stamp_ahead++;
      return;
    }
    tick_to_book_.record(now - mbo.rx_tsc);
  }

  void apply_event(const MboEvent &mbo) noexcept {
    stats_.msgs++;
    switch (mbo.etype) {
    case EventType::ADDED:
      add_order_handler(mbo);
      break;
    case EventType::EXECUTED:
      execute_order_handler(mbo);
      break;
    case EventType::REPLACED:
      replace_order_handler(mbo);
      break;
    case EventType::CANCELLED:
      cancel_order_handler(mbo);
      break;
    case EventType::DELETED:
      delete_order_handler(mbo);
      break;
    default:
      break;
    }
  }

public:
  BookBuilder(Consumer consumer, bufpool::BufferPool &bp_ref,
              uint64_t record_from = 0)
      : consumer_(consumer), stop_(false), record_from_(record_from),
        instrument_map_(1 << 13), bp_ref_(bp_ref) {
    owned_books_.reserve(8192);
  }

  void run(uint32_t core, SchedPolicy sched, StartGate &gate) {
    std::string tname = "bbuilder_" + std::to_string(core);
    if (!pin_and_prioritize(pthread_self(), core, sched)) {
      LOG_ERROR("Failed to pin thread at core: {}", core);
      goto failed;
    }

    if (pthread_setname_np(pthread_self(), tname.c_str()) != 0) {
      LOG_ERROR("Failed to set thread name {} for thread: {}", tname, core);
      goto failed;
    }

    bufpool::thread_init();
    logger::thread_init();

    gate.ready.count_down();
    gate.go.wait();

    while (!stop_.load(std::memory_order_acquire)) {
      if (std::optional<MboEvent> mbo = consumer_.pop()) {
        handle_event(*mbo);
      }
    }

    // drain whatever is left in the queue.
    while (std::optional<MboEvent> mbo = consumer_.pop()) {
      handle_event(*mbo);
    }

    return;

  failed:
    gate.failed.fetch_add(1, std::memory_order_relaxed);
    gate.ready.count_down();
  }

  void stop() { stop_.store(true, std::memory_order_release); }

  [[nodiscard]] const Stats &stats() const noexcept { return stats_; }

  [[nodiscard]] const profiling::Histogram &tick_to_book() const noexcept {
    return tick_to_book_;
  }

  [[nodiscard]] size_t book_count() const noexcept {
    return owned_books_.size();
  }
};