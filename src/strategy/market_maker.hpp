#pragma once
// Inventory-skewed market maker.
//
//   fair        = microprice = (bid * askQty + ask * bidQty) / (bidQty + askQty)
//   reservation = fair - skew_ticks_at_max_inventory * tick * position / max_inventory
//   half spread = max(min_half_spread_ticks * tick, vol_mult * sigma)
//   bid = floor(reservation - half), ask = ceil(reservation + half), on the tick grid
//
// sigma is an EWMA estimate of the standard deviation of mid-price changes.
// Quotes are clamped to stay passive (post-only orders must not cross), and
// the side that would push inventory past max_inventory is not quoted.

#include <algorithm>
#include <cmath>

#include "strategy/strategy.hpp"

namespace trade {

struct MarketMakerParams {
  Price tick_size{1'000'000};  // 0.01
  Qty quote_qty{10'000};       // 0.0001
  int min_half_spread_ticks{1};
  double vol_mult{1.5};
  double ewma_alpha{0.05};
  int skew_ticks_at_max_inventory{5};
  Qty max_inventory{100'000};  // 0.001
};

class MarketMaker {
 public:
  explicit MarketMaker(const MarketMakerParams& p) : p_(p) {}

  Quotes quotes(const MarketView& mv, const OrderBook& /*book*/, Qty position) noexcept {
    Quotes q{};
    if (!mv.valid || mv.bid <= 0 || mv.ask <= 0 || mv.bid >= mv.ask) return q;

    update_vol(mv.mid());

    const Qty depth = mv.bid_qty + mv.ask_qty;
    const Price fair = depth > 0 ? static_cast<Price>((static_cast<i128>(mv.bid) * mv.ask_qty +
                                                       static_cast<i128>(mv.ask) * mv.bid_qty) /
                                                      depth)
                                 : mv.mid();
    const Price tick = p_.tick_size;
    const Price skew =
        p_.max_inventory > 0 ? muldiv(static_cast<std::int64_t>(p_.skew_ticks_at_max_inventory) * tick, position,
                                      p_.max_inventory)
                             : 0;
    const Price reservation = fair - skew;
    const auto vol_half = static_cast<Price>(std::llround(p_.vol_mult * std::sqrt(var_)));
    const Price half = std::max<Price>(static_cast<Price>(p_.min_half_spread_ticks) * tick, vol_half);

    Price bid_px = floor_to(reservation - half, tick);
    Price ask_px = ceil_to(reservation + half, tick);
    bid_px = std::min(bid_px, mv.ask - tick);  // never cross: post-only would be rejected
    ask_px = std::max(ask_px, mv.bid + tick);

    fair_ = fair;
    q.bid = QuoteTarget{position + p_.quote_qty <= p_.max_inventory && bid_px > 0, bid_px, p_.quote_qty};
    q.ask = QuoteTarget{position - p_.quote_qty >= -p_.max_inventory, ask_px, p_.quote_qty};
    return q;
  }

  void on_trade(const TradeTick&) noexcept {}
  void on_fill(Side, Price, Qty) noexcept {}

  double sigma() const noexcept { return std::sqrt(var_); }  // fixed-point price units
  Price fair() const noexcept { return fair_; }
  const MarketMakerParams& params() const noexcept { return p_; }

 private:
  void update_vol(Price mid) noexcept {
    if (last_mid_ != 0 && mid != last_mid_) {
      const double d = static_cast<double>(mid - last_mid_);
      var_ = (1.0 - p_.ewma_alpha) * var_ + p_.ewma_alpha * d * d;
    }
    last_mid_ = mid;
  }

  MarketMakerParams p_;
  Price last_mid_{0};
  double var_{0.0};
  Price fair_{0};
};

static_assert(Strategy<MarketMaker>);

}  // namespace trade
