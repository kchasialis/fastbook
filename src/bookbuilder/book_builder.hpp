#pragma once

#include "event_queue.hpp"
#include "logger.hpp"
#include "order_book.hpp"
#include "profiling.hpp"
#include "sys.hpp"
#include "threading.hpp"
#include "types.hpp"
#include <atomic>
#include <bit>
#include <cassert>
#include <x86intrin.h>

#include "memory_worker.hpp"

class BookBuilder {
public:
  struct Stats {
    uint64_t msgs{0};
    uint64_t dropped_adds{0};
    uint64_t duplicate_oids{0};
    uint64_t levels_full{0};
    uint64_t map_full{0};
    uint64_t pool_full{0};
    uint64_t unknown_oids{0};
    uint64_t stamp_ahead{0};
  };

private:
  using Book = OrderBook<8, 8192>;
  static constexpr uint32_t MAX_ORDERS = 1 << 12; // 4096
  static constexpr int SHARD_BITS = std::countr_zero(N_SHARDS);

  EventConsumer consumer_;
  std::atomic<bool> stop_;
  Stats stats_;
  uint64_t record_from_;
  profiling::Histogram tick_to_book_;
  std::array<std::unique_ptr<Book>, MAX_BOOKS_PER_SHARD> books_{};
  uint32_t book_count_;
  Book::MarkedBooks marked_books_;
  bufpool::BufferPool &bp_ref_;
  MemoryWorker::RequestProducer req_prod_;
  std::vector<std::pair<void *, size_t>> alloced_;
  const std::array<InstrumentInfo, MAX_INSTRUMENTS> &instruments_;
  const std::unordered_map<std::string, size_t> &symbol_sizes_;

  [[nodiscard]] static size_t book_slot(instrument_t instr) noexcept {
    assert(instr < MAX_INSTRUMENTS);
    return instr >> SHARD_BITS;
  }

  [[nodiscard]] Book *find_book(instrument_t instr) const noexcept {
    return books_[book_slot(instr)].get();
  }

  Book *get_or_init_book(instrument_t instr,
                         size_t ht_entries = MAX_ORDERS) noexcept {
    auto book = find_book(instr);
    if (!book) [[unlikely]] {
      size_t alloc_sz = Book::LinearProbingHt::bytes_needed(ht_entries);
      auto ht_mem_opt = alloc_mmap(alloc_sz);
      assert(ht_mem_opt.has_value());
      alloced_.emplace_back(*ht_mem_opt, alloc_sz);

      auto new_book = std::make_unique<Book>(bp_ref_, req_prod_, *ht_mem_opt,
                                             ht_entries, marked_books_);
      book = new_book.get();

      books_[book_slot(instr)] = std::move(new_book);
      book_count_++;
    }
    return book;
  }

  void add_order_handler(const MboEvent &mbo) noexcept {
    Book *book = get_or_init_book(mbo.instrument);
    auto exp = book->add_order(mbo.oid, mbo.qty, mbo.price, mbo.side);
    if (!exp.has_value()) [[unlikely]] {
      stats_.dropped_adds++;
      switch (exp.error()) {
      case Book::AddOrderError::DuplicateOrderId: {
        if (std::has_single_bit(++stats_.duplicate_oids)) {
          LOG_WARN("add dropped, duplicate oid ({} so far): instrument={} "
                   "oid={}",
                   stats_.duplicate_oids, mbo.instrument, mbo.oid);
        }
        break;
      }
      case Book::AddOrderError::LevelsFull: {
        if (std::has_single_bit(++stats_.levels_full)) {
          LOG_WARN("add dropped, levels full ({} so far): instrument={} oid={}",
                   stats_.levels_full, mbo.instrument, mbo.oid);
        }
        break;
      }
      case Book::AddOrderError::MapFull: {
        if (std::has_single_bit(++stats_.map_full)) {
          LOG_WARN("add dropped, map full ({} so far): instrument={} oid={}",
                   stats_.map_full, mbo.instrument, mbo.oid);
        }
        break;
      }
      case Book::AddOrderError::PoolFull: {
        if (std::has_single_bit(++stats_.pool_full)) {
          LOG_WARN("add dropped, order pool full ({} so far): instrument={} "
                   "oid={}",
                   stats_.pool_full, mbo.instrument, mbo.oid);
        }
        break;
      }
      default:
        std::unreachable();
      }
    }
  }

  void cancel_order_handler(const MboEvent &mbo) noexcept {
    Book *book = find_book(mbo.instrument);
    if (book == nullptr || !book->reduce_order(mbo.oid, mbo.qty)) [[unlikely]] {
      stats_.unknown_oids++;
      LOG_DEBUG("cancel dropped, unknown oid: instrument={} oid={}",
                mbo.instrument, mbo.oid);
    }
  }

  void execute_order_handler(const MboEvent &mbo) noexcept {
    Book *book = find_book(mbo.instrument);
    if (book == nullptr || !book->execute_order(mbo.oid, mbo.qty))
        [[unlikely]] {
      stats_.unknown_oids++;
      LOG_DEBUG("execute dropped, unknown oid: instrument={} oid={}",
                mbo.instrument, mbo.oid);
    }
  }

  void delete_order_handler(const MboEvent &mbo) noexcept {
    Book *book = find_book(mbo.instrument);
    if (book == nullptr || !book->cancel_order(mbo.oid)) [[unlikely]] {
      stats_.unknown_oids++;
      LOG_DEBUG("delete dropped, unknown oid: instrument={} oid={}",
                mbo.instrument, mbo.oid);
    }
  }

  void replace_order_handler(const MboEvent &mbo) noexcept {
    Book *book = find_book(mbo.instrument);
    if (book == nullptr || !book->cancel_order(mbo.orig_oid)) [[unlikely]] {
      stats_.unknown_oids++;
      LOG_DEBUG("replace, unknown orig oid: instrument={} oid={}",
                mbo.instrument, mbo.orig_oid);
    }
    add_order_handler(mbo);
  }

  void instrument_handler(const MboEvent &mbo) noexcept {
    const auto &instr_info = instruments_[mbo.instrument];
    auto it = symbol_sizes_.find(instr_info.symbol.data());
    (void)(it != symbol_sizes_.end()
               ? get_or_init_book(mbo.instrument, it->second)
               : get_or_init_book(mbo.instrument));
  }

  void handle_event(const MboEvent &mbo) noexcept {
    apply_event(mbo);
    unsigned aux;
    const uint64_t now = __rdtscp(&aux);
    if (mbo.rx_tsc < record_from_ || mbo.etype == EventType::INSTRUMENT) {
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
    case EventType::INSTRUMENT:
      instrument_handler(mbo);
      break;
    default:
      break;
    }
  }

  void handle_marked_books() {
    for (size_t i = marked_books_.size(); i-- > 0;) {
      auto *book = marked_books_[i];
      if (book->idle_rehash()) {
        marked_books_.swap_remove(i);
      }
    }
  }

public:
  BookBuilder(EventConsumer consumer, bufpool::BufferPool &bp_ref,
              MemoryWorker::RequestProducer req_prod,
              const std::unordered_map<std::string, size_t> &symbol_sizes,
              const std::array<InstrumentInfo, MAX_INSTRUMENTS> &instruments,
              uint64_t record_from = 0)
      : consumer_(consumer), stop_(false), record_from_(record_from),
        book_count_(0), bp_ref_(bp_ref), req_prod_(req_prod),
        instruments_(instruments), symbol_sizes_(symbol_sizes) {}

  BookBuilder(const BookBuilder &) = delete;
  BookBuilder(BookBuilder &&) = delete;
  BookBuilder &operator=(const BookBuilder &) = delete;
  BookBuilder &operator=(BookBuilder &&) = delete;

  ~BookBuilder() {
    for (const auto &alloced : alloced_) {
      [[maybe_unused]] int rc = munmap(alloced.first, alloced.second);
      assert(rc == 0);
    }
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
      } else {
        handle_marked_books();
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

  [[nodiscard]] size_t book_count() const noexcept { return book_count_; }

  [[nodiscard]] size_t invalid_books() const noexcept {
    return static_cast<size_t>(std::ranges::count_if(
        books_, [](const auto &book) { return book && !book->valid(); }));
  }

  [[nodiscard]] size_t peak_orders(instrument_t instr) const noexcept {
    auto *book = find_book(instr);
    if (!book) [[unlikely]] {
      return 0;
    }
    return book->peak_orders();
  }
};