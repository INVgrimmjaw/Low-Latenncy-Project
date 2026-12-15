#pragma once
// Strategy interface (checked at compile time; no virtual calls).
//
// A strategy is a pure decision function: given the market and our inventory
// it returns the quotes it wants on each side. The engine owns everything
// stateful about orders (placing, replacing, cancelling, waiting for acks)
// and runs risk checks, so strategies stay small and unit-testable.

#include <concepts>

#include "core/types.hpp"
#include "marketdata/md_events.hpp"
#include "marketdata/order_book.hpp"

namespace trade {

// Best prices as the engine currently believes them: from the depth book, or
// from the faster bookTicker stream when that is more recent.
struct MarketView {
  bool valid{false};
  Price bid{0};
  Qty bid_qty{0};
  Price ask{0};
  Qty ask_qty{0};
  Nanos now{0};

  Price mid() const noexcept { return (bid + ask) / 2; }
};

struct QuoteTarget {
  bool active{false};
  Price px{0};
  Qty qty{0};
};

struct Quotes {
  QuoteTarget bid;
  QuoteTarget ask;
};

template <typename S>
concept Strategy = requires(S s, const MarketView& mv, const OrderBook& book, Qty position, const TradeTick& t,
                            Side side, Price px, Qty qty) {
  { s.quotes(mv, book, position) } -> std::same_as<Quotes>;
  s.on_trade(t);
  s.on_fill(side, px, qty);
};

}  // namespace trade
