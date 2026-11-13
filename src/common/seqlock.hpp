#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <type_traits>

template <typename T>
  requires std::is_trivially_copyable_v<T>
class SeqLock {
private:
  T data;
  std::atomic<uint64_t> version;

public:
  SeqLock() : version(0) {}

  [[nodiscard]] T read() const noexcept {
    uint64_t v1, v2;
    T val;
    do {
      v1 = version.load(std::memory_order_acquire);

      std::memcpy(&val, &data, sizeof(T));

      std::atomic_thread_fence(std::memory_order_acquire);
      v2 = version.load(std::memory_order_relaxed);
    } while ((v1 & 1) == 1 || v1 != v2);

    return val;
  }

  void write(const T &val) noexcept {
    version.fetch_add(1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);

    std::memcpy(&data, &val, sizeof(T));

    version.fetch_add(1, std::memory_order_release);
  }
};