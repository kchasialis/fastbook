#pragma once

#include "types.hpp"
#include <concepts>
#include <span>

template <class S>
concept EventSink =
    requires(S s, const MboEvent &e, const InstrumentInfo &info) {
      { s.on_event(e) } -> std::same_as<void>;
      { s.on_instrument(info) } -> std::same_as<void>;
      { s.on_end_of_day() } -> std::same_as<void>;
    };

struct AnyEventSink {
  void on_event(const MboEvent &);
  void on_instrument(const InstrumentInfo &);
  void on_end_of_day();
};
static_assert(EventSink<AnyEventSink>);

template <class P>
concept Parser = requires(std::span<const std::byte> b, AnyEventSink &sink) {
  { P::parse(b, sink) } -> std::same_as<void>;
};
