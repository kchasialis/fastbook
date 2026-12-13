#pragma once

#include <array>
#include <cassert>
#include <cctype>
#include <cstdint>
#include <optional>
#include <string_view>

using instrument_t = uint32_t;
inline constexpr instrument_t MAX_INSTRUMENTS = 1U << 16;
using timestamp_t = uint64_t;
using oid_t = uint64_t;

enum class Side : uint8_t { BID, ASK };

enum class EventType : uint8_t {
  ADDED = 0,
  EXECUTED,
  REPLACED,
  CANCELLED,
  DELETED,
  INSTRUMENT
};

struct MboEvent {
  EventType etype{};
  Side side{};
  bool printable{};
  instrument_t instrument{};
  timestamp_t timestamp{};
  oid_t oid{};
  oid_t orig_oid{};
  uint32_t price{};
  uint32_t qty{};
  uint64_t rx_tsc{};
};

struct InstrumentInfo {
  static constexpr size_t MAX_SYMBOL_LEN = 24;

  instrument_t instrument{};
  std::array<char, MAX_SYMBOL_LEN> symbol{};
  bool is_test{};
};

enum class Exchange : uint8_t { NASDAQ, CME, CBOE, NYSE, EUREX };

inline std::optional<Exchange> str_to_exchange(std::string_view ex_sv) {
  auto iequals = [](std::string_view a, std::string_view b) -> bool {
    if (a.size() != b.size()) {
      return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
      if (std::toupper(a[i]) != std::toupper(b[i])) {
        return false;
      }
    }
    return true;
  };

  if (iequals(ex_sv, "nasdaq")) {
    return Exchange::NASDAQ;
  } else if (iequals(ex_sv, "cme")) {
    return Exchange::CME;
  } else if (iequals(ex_sv, "cboe")) {
    return Exchange::CBOE;
  } else if (iequals(ex_sv, "nyse")) {
    return Exchange::NYSE;
  } else if (iequals(ex_sv, "eurex")) {
    return Exchange::EUREX;
  }

  return std::nullopt;
}

template <typename T, size_t N> class InplaceVector {
private:
  std::array<T, N> data_{};
  size_t count_{0};

public:
  [[nodiscard]] size_t size() const noexcept { return count_; }

  [[nodiscard]] T back() const noexcept { return data_[count_ - 1]; }

  void pop_back() noexcept {
    assert(count_ > 0);
    --count_;
  }

  [[nodiscard]] bool empty() const noexcept { return count_ == 0; }

  void push_back(const T &val) noexcept {
    assert(count_ < N);
    data_[count_++] = val;
  }

  T operator[](size_t i) const noexcept {
    assert(i < N);
    return data_[i];
  }

  void swap_remove(size_t i) {
    std::swap(data_[i], data_[count_ - 1]);
    count_--;
  }
};