// =============================================================================
// AUTHORSHIP
//
// This whole file was written by Claude (an AI assistant, through Claude Code),
// not by the repository owner. It was written on 2026-11-29 at the owner's
// request, to test the order map growth in OrderBook (ask at 50%, mark at 70%,
// rehash at 100%, the idle rehash, and the fallback when no table arrives).
// Claude also wrote parts of the growth code under test, on the owner's
// request ("apply the fixes"), on 2026-11-15.
//
// The test plays the MemoryWorker itself: it pops the book's requests and
// writes the answers into the book's slot, so every case runs in a fixed
// order with no thread timing involved.
// =============================================================================

#include <gtest/gtest.h>

#include "order_book.hpp"
#include "sys.hpp"

#include <atomic>
#include <cstddef>
#include <optional>
#include <vector>

namespace {

bufpool::BufferPool &pool() {
  static bufpool::BufferPool p;
  return p;
}

using Book = OrderBook<4, 16>;
using Table = Book::LinearProbingHt;
using Request = MemoryWorker::Request;

constexpr size_t ENTRIES = 64;
constexpr size_t ASK_AT = ENTRIES * 50 / 100;
constexpr size_t MARK_AT = ENTRIES * 70 / 100;
constexpr size_t LIMIT_AT = ENTRIES;
constexpr size_t GROWN_MARK_AT = 2 * ENTRIES * 70 / 100;
constexpr uint32_t PRICE = 1000;

bool written(const void *mem, size_t sz) {
  const auto *bytes = static_cast<const std::byte *>(mem);
  for (size_t i = 0; i < sz; i++) {
    if (bytes[i] != std::byte{0}) {
      return true;
    }
  }
  return false;
}

} // namespace

class OrderBookGrowthTest : public ::testing::Test {
protected:
  std::vector<PrefaultedArray<std::byte>> answers_;
  MemoryWorker::RequestQueue requests_;
  Book::MarkedBooks marked_;
  PrefaultedArray<std::byte> first_table_ =
      make_prefaulted_array<std::byte>(Table::bytes_needed(ENTRIES));
  Book book_{pool(), requests_.producer(), first_table_.get(), ENTRIES,
             marked_};
  oid_t next_oid_ = 1;

  void add_until(size_t live) {
    while (next_oid_ <= live) {
      ASSERT_TRUE(book_.add_order(next_oid_, 100, PRICE, Side::BID).has_value())
          << "oid " << next_oid_;
      next_oid_++;
    }
  }

  std::optional<Request> pop_request() { return requests_.consumer().pop(); }

  void *answer(const Request &req) {
    answers_.push_back(make_prefaulted_array<std::byte>(req.sz));
    void *mem = answers_.back().get();
    req.ht_addr->store(mem, std::memory_order_release);
    return mem;
  }

  static void fail(const Request &req) {
    req.ht_addr->store(MemoryWorker::ALLOC_FAILED, std::memory_order_release);
  }

  void expect_all_findable() {
    for (oid_t oid = 1; oid < next_oid_; oid++) {
      EXPECT_NE(book_.get_order_by_oid(oid), nullptr) << "oid " << oid;
    }
  }
};

TEST_F(OrderBookGrowthTest, AsksForTwiceTheEntriesAtHalfFull) {
  add_until(ASK_AT - 1);
  EXPECT_FALSE(pop_request().has_value());

  add_until(ASK_AT);
  auto req = pop_request();
  ASSERT_TRUE(req.has_value());
  EXPECT_EQ(req->sz, Table::bytes_needed(2 * ENTRIES));
  EXPECT_NE(req->ht_addr, nullptr);
  EXPECT_FALSE(pop_request().has_value());
}

TEST_F(OrderBookGrowthTest, AnswerBeforeTheMarkIsUsedAtTheNextTrigger) {
  add_until(ASK_AT);
  auto req = pop_request();
  ASSERT_TRUE(req.has_value());
  void *table = answer(*req);

  add_until(MARK_AT - 1);
  EXPECT_FALSE(written(table, req->sz));

  add_until(MARK_AT);
  EXPECT_TRUE(written(table, req->sz));
  EXPECT_EQ(marked_.size(), 0U);
  expect_all_findable();

  add_until(ENTRIES);
  auto next = pop_request();
  ASSERT_TRUE(next.has_value());
  EXPECT_EQ(next->sz, Table::bytes_needed(4 * ENTRIES));
}

TEST_F(OrderBookGrowthTest, LateAnswerIsPickedUpByTheIdleRehash) {
  add_until(ASK_AT);
  auto req = pop_request();
  ASSERT_TRUE(req.has_value());

  add_until(MARK_AT);
  ASSERT_EQ(marked_.size(), 1U);
  EXPECT_EQ(marked_[0], &book_);
  EXPECT_FALSE(book_.idle_rehash());

  void *table = answer(*req);
  EXPECT_TRUE(book_.idle_rehash());
  EXPECT_TRUE(written(table, req->sz));
  expect_all_findable();
}

TEST_F(OrderBookGrowthTest, AllocFailedIsAskedAgainThenFallsBackAtTheLimit) {
  add_until(ASK_AT);
  auto first = pop_request();
  ASSERT_TRUE(first.has_value());
  fail(*first);

  add_until(MARK_AT);
  auto second = pop_request();
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second->sz, first->sz);
  fail(*second);

  add_until(LIMIT_AT);
  EXPECT_FALSE(pop_request().has_value());

  add_until(LIMIT_AT + 1);
  auto third = pop_request();
  ASSERT_TRUE(third.has_value());
  EXPECT_EQ(third->sz, Table::bytes_needed(4 * ENTRIES));
  EXPECT_TRUE(book_.valid());
  expect_all_findable();
}

TEST_F(OrderBookGrowthTest, LateAnswerAfterTheFallbackIsDropped) {
  add_until(ASK_AT);
  auto old_req = pop_request();
  ASSERT_TRUE(old_req.has_value());

  add_until(LIMIT_AT + 1);
  EXPECT_FALSE(pop_request().has_value());

  void *late = answer(*old_req);
  add_until(GROWN_MARK_AT);
  EXPECT_FALSE(written(late, old_req->sz));

  auto next = pop_request();
  ASSERT_TRUE(next.has_value());
  EXPECT_EQ(next->sz, Table::bytes_needed(4 * ENTRIES));
  expect_all_findable();
}

TEST_F(OrderBookGrowthTest, StaleListEntryIsRemovedAndTheBookCanBeMarkedAgain) {
  add_until(ASK_AT);
  ASSERT_TRUE(pop_request().has_value());

  add_until(MARK_AT);
  ASSERT_EQ(marked_.size(), 1U);

  add_until(LIMIT_AT);
  EXPECT_TRUE(book_.idle_rehash());
  marked_.swap_remove(0);
  EXPECT_EQ(marked_.size(), 0U);

  add_until(GROWN_MARK_AT);
  ASSERT_EQ(marked_.size(), 1U);
  EXPECT_EQ(marked_[0], &book_);
  expect_all_findable();
}

TEST_F(OrderBookGrowthTest, MarkedBookWithNothingPendingLeavesTheList) {
  add_until(ASK_AT);
  auto first = pop_request();
  ASSERT_TRUE(first.has_value());

  add_until(MARK_AT);
  ASSERT_EQ(marked_.size(), 1U);
  fail(*first);

  EXPECT_TRUE(book_.idle_rehash());
  EXPECT_TRUE(book_.valid());
}
