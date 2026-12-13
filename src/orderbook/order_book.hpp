#pragma once

#include "buffer_pool.hpp"
#include "linear_probing_table.hpp"
#include "logger.hpp"
#include "memory_worker.hpp"
#include "object_pool.hpp"
#include "sys.hpp"
#include "two_tier_levels.hpp"
#include "types.hpp"
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <new>
#include <sys/mman.h>
#include <utility>
#include <vector>

struct Order {
  uint64_t order_num;
  uint32_t shares;
  uint32_t price;
  Side side;
  Order *next;
  Order *prev;

  struct Reset {
    static void operator()(Order &o) noexcept { std::memset(&o, 0, sizeof(o)); }
  };
};

template <size_t K, size_t ColdCap> class OrderBook {
public:
  enum class AddOrderError { DuplicateOrderId, LevelsFull, MapFull, PoolFull };

  struct MapGrowth {
    enum class Stage : uint8_t { Steady, Asked, Marked };

    Stage stage{Stage::Steady};
    bool pending{false};
    bool failing{false};
    size_t asked_entries{0};
  };

  using LinearProbingHt = LinearProbingTable<oid_t, Order *>;
  using Book = OrderBook<K, ColdCap>;
  using MarkedBooks = InplaceVector<Book *, MAX_BOOKS_PER_SHARD>;

private:
  static constexpr size_t ASK_PCT = 50;
  static constexpr size_t MARK_PCT = 70;
  static constexpr size_t LIMIT_PCT = 100;
  static constexpr size_t RETRY_PCT = 10;

  TwoTierLevels<Side::BID, K, ColdCap> bids_;
  TwoTierLevels<Side::ASK, K, ColdCap> asks_;
  size_t max_orders_{};
  ObjectPool<Order> orders_op_;
  LinearProbingHt orders_;
  size_t next_trigger_;
  size_t peak_orders_;
  bufpool::BufferPool &allocator_;
  MemoryWorker::RequestProducer req_prod_;
  MapGrowth growth_;
  bool valid_{true};
  std::vector<std::pair<void *, size_t>> fallback_maps_;
  MarkedBooks &marked_books_;
  bool added_to_marked_;
  bool pool_failing_{false};
  size_t pool_retry_in_{0};

  alignas(
      std::hardware_destructive_interference_size) std::atomic<void *> ht_slot_;

  [[nodiscard]] size_t threshold(size_t pct) const noexcept {
    return orders_.capacity() * pct / 100;
  }

  void on_rehashed() noexcept {
    if (growth_.failing) {
      LOG_INFO("OrderBook: order map grows again, capacity {}",
               orders_.capacity());
      growth_.failing = false;
    }
    growth_.stage = MapGrowth::Stage::Steady;
    next_trigger_ = threshold(ASK_PCT);
  }

  bool collect_answer() noexcept {
    if (!growth_.pending) {
      return false;
    }
    void *mem = ht_slot_.exchange(nullptr, std::memory_order_acquire);
    if (mem == nullptr) {
      return false;
    }
    growth_.pending = false;
    if (mem == MemoryWorker::ALLOC_FAILED ||
        growth_.asked_entries != orders_.capacity() * 2) {
      return false;
    }
    orders_.rehash(mem, growth_.asked_entries);
    on_rehashed();
    return true;
  }

  void request_table() noexcept {
    growth_.asked_entries = orders_.capacity() * 2;
    growth_.pending = true;
    MemoryWorker::Request req{
        LinearProbingHt::bytes_needed(growth_.asked_entries), &ht_slot_};
    [[maybe_unused]] bool pushed = req_prod_.push(req);
    assert(pushed);
  }

  void rehash_in_place() noexcept {
    size_t entries = orders_.capacity() * 2;
    size_t sz = LinearProbingHt::bytes_needed(entries);
    auto mem = alloc_mmap(sz);
    if (!mem.has_value()) {
      if (!growth_.failing) {
        LOG_ERROR("OrderBook: mmap() of {} bytes failed, order map holds {} "
                  "of {} entries",
                  sz, orders_.size(), orders_.capacity());
        growth_.failing = true;
      }
      next_trigger_ = orders_.size() + threshold(RETRY_PCT);
      return;
    }
    fallback_maps_.emplace_back(*mem, sz);
    orders_.rehash(*mem, entries);
    on_rehashed();
  }

  void handle_map_growth() noexcept {
    if (collect_answer()) {
      return;
    }

    switch (growth_.stage) {
    case MapGrowth::Stage::Steady:
      if (!growth_.pending) {
        request_table();
      }
      growth_.stage = MapGrowth::Stage::Asked;
      next_trigger_ = threshold(MARK_PCT);
      break;
    case MapGrowth::Stage::Asked:
      if (!growth_.pending) {
        request_table();
      }
      growth_.stage = MapGrowth::Stage::Marked;
      next_trigger_ = threshold(LIMIT_PCT);
      if (!added_to_marked_) {
        marked_books_.push_back(this);
        added_to_marked_ = true;
      }
      break;
    case MapGrowth::Stage::Marked:
      rehash_in_place();
      break;
    default:
      std::unreachable();
    }
  }

  bool grow_order_pool() noexcept {
    size_t n = max_orders_;
    size_t alloc_bytes = n * sizeof(Order);
    void *mem = allocator_.alloc(alloc_bytes);
    if (!mem) {
      return false;
    }

    if (!orders_op_.add_chunk(
            std::span<std::byte>(reinterpret_cast<std::byte *>(mem),
                                 alloc_bytes),
            n)) {
      return false;
    }

    return true;
  }

  Order *grow_and_get_order() noexcept {
    if (pool_retry_in_ > 0) {
      --pool_retry_in_;
      return nullptr;
    }
    if (!grow_order_pool()) {
      if (!pool_failing_) {
        LOG_ERROR("OrderBook: order pool cannot grow, adds are dropped");
        pool_failing_ = true;
      }
      pool_retry_in_ = threshold(RETRY_PCT);
      return nullptr;
    }
    if (pool_failing_) {
      LOG_INFO("OrderBook: order pool grows again");
      pool_failing_ = false;
    }
    return orders_op_.get();
  }

  LevelData *find_level(Side side, uint32_t price) noexcept {
    return side == Side::BID ? bids_.find(price) : asks_.find(price);
  }

  LevelData *find_or_insert_level(Side side, uint32_t price) noexcept {
    return side == Side::BID ? bids_.find_or_insert(price)
                             : asks_.find_or_insert(price);
  }

  void erase_level(Side side, uint32_t price) noexcept {
    if (side == Side::BID) {
      bids_.erase(price);
    } else {
      asks_.erase(price);
    }
  }

  bool add_to_price_queue(Order *order) noexcept {
    LevelData *level = find_or_insert_level(order->side, order->price);
    if (level == nullptr) [[unlikely]] {
      return false;
    }

    if (level->head == nullptr) {
      level->head = order;
    } else {
      level->tail->next = order;
      order->prev = level->tail;
    }
    level->tail = order;
    level->total_qty += order->shares;

    return true;
  }

  bool remove_from_price_queue(Order *order) noexcept {
    LevelData *level = find_level(order->side, order->price);
    if (level == nullptr) [[unlikely]] {
      return false;
    }

    if (order->prev != nullptr) {
      order->prev->next = order->next;
    } else {
      level->head = order->next;
    }
    if (order->next != nullptr) {
      order->next->prev = order->prev;
    } else {
      level->tail = order->prev;
    }
    level->total_qty -= order->shares;

    if (level->head == nullptr) {
      erase_level(order->side, order->price);
    }
    return true;
  }

public:
  OrderBook(bufpool::BufferPool &allocator,
            MemoryWorker::RequestProducer req_prod, void *ht_mem,
            size_t ht_entries, MarkedBooks &marked_books)
      : max_orders_(ht_entries), orders_op_(max_orders_),
        orders_(ht_mem, max_orders_), next_trigger_(threshold(ASK_PCT)),
        peak_orders_(0), allocator_(allocator), req_prod_(req_prod),
        marked_books_(marked_books), added_to_marked_(false),
        ht_slot_(nullptr) {}

  ~OrderBook() {
    for (const auto &[addr, sz] : fallback_maps_) {
      [[maybe_unused]] int rc = munmap(addr, sz);
      assert(rc == 0);
    }
  }

  OrderBook(const OrderBook &) = delete;
  OrderBook(OrderBook &&) = delete;
  OrderBook &operator=(const OrderBook &) = delete;
  OrderBook &operator=(OrderBook &&) = delete;

  [[nodiscard]] std::expected<void, AddOrderError>
  add_order(oid_t oid, uint32_t shares, uint32_t price, Side side) noexcept {
    if (orders_.find(oid) != nullptr) [[unlikely]] {
      return std::unexpected(AddOrderError::DuplicateOrderId);
    }

    Order *new_order = orders_op_.get();
    if (new_order == nullptr) [[unlikely]] {
      new_order = grow_and_get_order();
      if (new_order == nullptr) {
        valid_ = false;
        return std::unexpected(AddOrderError::PoolFull);
      }
    }

    new_order->order_num = oid;
    new_order->price = price;
    new_order->shares = shares;
    new_order->side = side;
    new_order->next = nullptr;
    new_order->prev = nullptr;

    if (!orders_.insert(oid, new_order)) [[unlikely]] {
      orders_op_.restore(new_order);
      valid_ = false;
      return std::unexpected(AddOrderError::MapFull);
    }

    if (!add_to_price_queue(new_order)) [[unlikely]] {
      [[maybe_unused]] bool erased = orders_.erase(oid);
      assert(erased);
      orders_op_.restore(new_order);
      valid_ = false;
      return std::unexpected(AddOrderError::LevelsFull);
    }

    if (orders_.size() >= next_trigger_) [[unlikely]] {
      handle_map_growth();
    }

    peak_orders_ = std::max(peak_orders_, orders_.size());

    return {};
  }

  bool cancel_order(oid_t oid) noexcept {
    Order *order = orders_.find(oid);
    if (order == nullptr) [[unlikely]] {
      return false;
    }

    if (!remove_from_price_queue(order)) {
      return false;
    }

    [[maybe_unused]] bool erased = orders_.erase(oid);
    assert(erased);

    orders_op_.restore(order);
    return true;
  }

  bool execute_order(oid_t oid, uint32_t executed_shares) noexcept {
    Order *order = orders_.find(oid);
    if (order == nullptr) [[unlikely]] {
      return false;
    }

    assert(executed_shares <= order->shares);

    if (executed_shares >= order->shares) {
      return cancel_order(oid);
    }

    LevelData *level = find_level(order->side, order->price);
    assert(level != nullptr);

    order->shares -= executed_shares;
    level->total_qty -= executed_shares;

    return true;
  }

  bool reduce_order(oid_t oid, uint32_t cancelled_shares) noexcept {
    return execute_order(oid, cancelled_shares);
  }

  Order *get_order_by_oid(oid_t oid) {
    Order *order = orders_.find(oid);
    if (orders_.find(oid) == nullptr) [[unlikely]] {
      return nullptr;
    }

    return order;
  }

  [[nodiscard]] Order *get_first_order(Side side, uint32_t price) noexcept {
    LevelData *level = find_level(side, price);
    return level != nullptr ? level->head : nullptr;
  }

  [[nodiscard]] uint32_t best_price(Side side) const noexcept {
    return side == Side::BID ? bids_.best_price() : asks_.best_price();
  }

  [[nodiscard]] bool valid() const noexcept { return valid_; }

  [[nodiscard]] bool idle_rehash() noexcept {
    if (growth_.stage != MapGrowth::Stage::Marked) {
      added_to_marked_ = false;
      return true;
    }

    if (growth_.pending &&
        ht_slot_.load(std::memory_order_relaxed) == nullptr) {
      return false;
    }

    collect_answer();
    added_to_marked_ = false;

    return true;
  }

  [[nodiscard]] size_t peak_orders() const noexcept { return peak_orders_; }
};