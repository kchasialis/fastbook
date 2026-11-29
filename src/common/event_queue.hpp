#pragma once

#include "spsc_queue.hpp"
#include "types.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>

#ifndef FASTBOOK_N_SHARDS
#define FASTBOOK_N_SHARDS 4
#endif

inline constexpr uint32_t N_SHARDS = FASTBOOK_N_SHARDS;
static_assert(std::has_single_bit(N_SHARDS),
              "shard mask requires a power of 2");

inline constexpr uint32_t MAX_BOOKS_PER_SHARD = MAX_INSTRUMENTS / N_SHARDS;
static_assert(std::has_single_bit(MAX_BOOKS_PER_SHARD),
              "N_SHARDS must not exceed MAX_INSTRUMENTS");

inline constexpr size_t QUEUE_SIZE = 4096;
static_assert(std::has_single_bit(QUEUE_SIZE),
              "SPSCQueue requires a power of 2");

using EventQueue = SPSCQueue<MboEvent, QUEUE_SIZE>;
using EventProducer = EventQueue::SPSCProducer;
using EventConsumer = EventQueue::SPSCConsumer;
