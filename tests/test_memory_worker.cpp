// =============================================================================
// AUTHORSHIP
//
// This whole file was written by Claude (an AI assistant, through Claude Code),
// not by the repository owner. It was written on 2026-11-29 at the owner's
// request, to test MemoryWorker, which the owner wrote.
// =============================================================================

#include <gtest/gtest.h>

#include "memory_worker.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <thread>

namespace {

constexpr auto WAIT_LIMIT = std::chrono::seconds(2);

void *wait_for_answer(const std::atomic<void *> &slot) {
  const auto deadline = std::chrono::steady_clock::now() + WAIT_LIMIT;
  while (std::chrono::steady_clock::now() < deadline) {
    if (void *mem = slot.load(std::memory_order_acquire)) {
      return mem;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(50));
  }
  return nullptr;
}

void *wait_for_spare(MemoryWorker &worker, uint32_t builder) {
  const auto deadline = std::chrono::steady_clock::now() + WAIT_LIMIT;
  while (std::chrono::steady_clock::now() < deadline) {
    if (void *mem = worker.get_spare(builder)) {
      return mem;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(50));
  }
  return nullptr;
}

bool all_zero(const void *mem, size_t sz) {
  const auto *bytes = static_cast<const std::byte *>(mem);
  for (size_t i = 0; i < sz; i++) {
    if (bytes[i] != std::byte{0}) {
      return false;
    }
  }
  return true;
}

} // namespace

TEST(MemoryWorker, AnswersARequestWithZeroedWritableMemory) {
  MemoryWorker worker(1);
  std::atomic<void *> slot{nullptr};
  constexpr size_t SZ = 256 * 1024;

  ASSERT_TRUE(worker.get_queue(0).push({SZ, &slot}));
  void *mem = wait_for_answer(slot);

  ASSERT_NE(mem, nullptr);
  ASSERT_NE(mem, MemoryWorker::ALLOC_FAILED);
  EXPECT_TRUE(all_zero(mem, SZ));
  static_cast<std::byte *>(mem)[SZ - 1] = std::byte{1};
  EXPECT_EQ(worker.failed_allocs(), 0U);
}

TEST(MemoryWorker, AnswersEachBuilderThroughItsOwnQueue) {
  MemoryWorker worker(2);
  std::atomic<void *> slot0{nullptr};
  std::atomic<void *> slot1{nullptr};

  ASSERT_TRUE(worker.get_queue(0).push({64 * 1024, &slot0}));
  ASSERT_TRUE(worker.get_queue(1).push({128 * 1024, &slot1}));
  void *mem0 = wait_for_answer(slot0);
  void *mem1 = wait_for_answer(slot1);

  ASSERT_NE(mem0, nullptr);
  ASSERT_NE(mem1, nullptr);
  EXPECT_NE(mem0, MemoryWorker::ALLOC_FAILED);
  EXPECT_NE(mem1, MemoryWorker::ALLOC_FAILED);
  EXPECT_NE(mem0, mem1);
}

TEST(MemoryWorker, ImpossibleRequestIsAnsweredWithAllocFailed) {
  MemoryWorker worker(1);
  std::atomic<void *> slot{nullptr};

  ASSERT_TRUE(worker.get_queue(0).push({size_t{1} << 62, &slot}));

  EXPECT_EQ(wait_for_answer(slot), MemoryWorker::ALLOC_FAILED);
  EXPECT_EQ(worker.failed_allocs(), 1U);
}

TEST(MemoryWorker, SpareUnitIsRefilledAfterItIsTaken) {
  MemoryWorker worker(1);

  void *first = worker.get_spare(0);
  ASSERT_NE(first, nullptr);
  EXPECT_TRUE(all_zero(first, MemoryWorker::UNIT_SIZE));

  void *second = wait_for_spare(worker, 0);
  ASSERT_NE(second, nullptr);
  EXPECT_NE(second, first);
  EXPECT_TRUE(all_zero(second, MemoryWorker::UNIT_SIZE));
}

TEST(MemoryWorker, EachBuilderHasItsOwnSpare) {
  MemoryWorker worker(2);

  void *spare0 = worker.get_spare(0);
  void *spare1 = worker.get_spare(1);

  ASSERT_NE(spare0, nullptr);
  ASSERT_NE(spare1, nullptr);
  EXPECT_NE(spare0, spare1);
}
