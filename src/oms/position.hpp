#pragma once
// Inventory and PnL with average-cost accounting, in exact fixed-point.
//
// `cost_` is the signed quote notional of the open position (positive when
// long). Reducing fills realize PnL against the average cost; a fill that
// crosses zero closes the old position and opens the remainder on the other
// side.

#include <cstdint>
#include <cstdlib>

#include "core/types.hpp"

namespace trade {

class Position {
 public:
  void on_fill(Side side, Price px, Qty qty, Notional fee) noexcept {
    const Qty q = side == Side::Buy ? qty : -qty;
    fees_ += fee;
    volume_ += qty;
    turnover_ += notional(px, qty);
    ++fills_;

    if (pos_ == 0 || (pos_ > 0) == (q > 0)) {  // opening or adding
      pos_ += q;
      cost_ += notional(px, q);
      return;
    }
    // reducing: close up to |pos_|
    const Qty close_abs = std::llabs(q) < std::llabs(pos_) ? std::llabs(q) : std::llabs(pos_);
    const Qty close = q > 0 ? close_abs : -close_abs;
    const Notional closed_cost = muldiv(cost_, close_abs, std::llabs(pos_));
    realized_ += -notional(px, close) - closed_cost;
    cost_ -= closed_cost;
    pos_ += close;
    const Qty rest = q - close;
    if (rest != 0) {  // flipped through zero
      pos_ += rest;
      cost_ += notional(px, rest);
    }
    if (pos_ == 0) cost_ = 0;
  }

  Qty qty() const noexcept { return pos_; }
  Notional realized() const noexcept { return realized_; }
  Notional fees() const noexcept { return fees_; }
  Notional unrealized(Price mark) const noexcept { return pos_ == 0 ? 0 : notional(mark, pos_) - cost_; }
  Notional total_pnl(Price mark) const noexcept { return realized_ + unrealized(mark) - fees_; }
  Price avg_price() const noexcept { return pos_ == 0 ? 0 : muldiv(cost_, kScale, pos_); }
  Qty volume() const noexcept { return volume_; }
  Notional turnover() const noexcept { return turnover_; }
  std::uint64_t fills() const noexcept { return fills_; }

 private:
  Qty pos_{0};
  Notional cost_{0};
  Notional realized_{0};
  Notional fees_{0};
  Qty volume_{0};
  Notional turnover_{0};
  std::uint64_t fills_{0};
};

}  // namespace trade
