#pragma once
// Pre-trade risk checks and the kill switch. Runs inline on the engine
// thread before every order leaves the process; a check is a handful of
// integer comparisons.

#include <array>
#include <cstdint>
#include <cstdlib>
#include <string>

#include "core/types.hpp"

namespace trade {

struct RiskLimits {
  Qty max_order_qty{0};
  Qty max_position{0};             // absolute inventory, counting open orders that could fill
  Notional max_order_notional{0};
  int price_band_bps{50};          // max distance of an order price from mid
  int max_open_orders{4};
  int max_orders_per_window{40};   // new orders (incl. replaces) per window
  Nanos window_ns{10'000'000'000};
  Notional daily_loss_limit{0};    // kill switch when total PnL falls below -limit
};

enum class RiskCheck : std::uint8_t {
  Ok,
  Killed,
  BadOrder,
  OrderQty,
  OrderNotional,
  Position,
  PriceBand,
  OpenOrders,
  RateLimit,
  kCount
};

constexpr const char* to_string(RiskCheck r) noexcept {
  switch (r) {
    case RiskCheck::Ok: return "ok";
    case RiskCheck::Killed: return "kill switch active";
    case RiskCheck::BadOrder: return "bad price or qty";
    case RiskCheck::OrderQty: return "order qty limit";
    case RiskCheck::OrderNotional: return "order notional limit";
    case RiskCheck::Position: return "position limit";
    case RiskCheck::PriceBand: return "price band";
    case RiskCheck::OpenOrders: return "open orders limit";
    case RiskCheck::RateLimit: return "order rate limit";
    case RiskCheck::kCount: break;
  }
  return "?";
}

class RiskManager {
  static constexpr std::size_t kMaxRate = 1024;

 public:
  explicit RiskManager(const RiskLimits& l) : lim_(l) {
    if (lim_.max_orders_per_window > static_cast<int>(kMaxRate)) lim_.max_orders_per_window = static_cast<int>(kMaxRate);
  }

  // open_same_side: open qty already working on this side (could still fill).
  // open_orders: live orders, not counting one being replaced.
  RiskCheck check_new(Side side, Price px, Qty qty, Qty position, Qty open_same_side, int open_orders, Price mid,
                      Nanos now) noexcept {
    RiskCheck r = evaluate(side, px, qty, position, open_same_side, open_orders, mid, now);
    ++counts_[static_cast<std::size_t>(r)];
    return r;
  }

  // Call when an order (new or replace) is actually sent.
  void record_order(Nanos now) noexcept {
    sent_[sent_head_ % kMaxRate] = now;
    ++sent_head_;
  }

  // Trips the kill switch if PnL breaches the daily loss limit. Returns true if it tripped now.
  bool on_pnl(Notional total_pnl) {
    if (!killed_ && lim_.daily_loss_limit > 0 && total_pnl < -lim_.daily_loss_limit) {
      kill("daily loss limit breached");
      return true;
    }
    return false;
  }

  void kill(const std::string& reason) {
    if (killed_) return;
    killed_ = true;
    kill_reason_ = reason;
  }

  bool killed() const noexcept { return killed_; }
  const std::string& kill_reason() const noexcept { return kill_reason_; }
  std::uint64_t count(RiskCheck r) const noexcept { return counts_[static_cast<std::size_t>(r)]; }
  const RiskLimits& limits() const noexcept { return lim_; }

 private:
  RiskCheck evaluate(Side side, Price px, Qty qty, Qty position, Qty open_same_side, int open_orders, Price mid,
                     Nanos now) const noexcept {
    if (killed_) return RiskCheck::Killed;
    if (px <= 0 || qty <= 0) return RiskCheck::BadOrder;
    if (qty > lim_.max_order_qty) return RiskCheck::OrderQty;
    if (notional(px, qty) > lim_.max_order_notional) return RiskCheck::OrderNotional;
    // worst case: every open order on this side fills, then this one too
    const Qty worst = side == Side::Buy ? position + open_same_side + qty : position - open_same_side - qty;
    if (std::llabs(worst) > lim_.max_position) return RiskCheck::Position;
    if (mid > 0) {
      const i128 dist = static_cast<i128>(std::llabs(px - mid)) * 10'000;
      if (dist > static_cast<i128>(lim_.price_band_bps) * mid) return RiskCheck::PriceBand;
    }
    if (open_orders >= lim_.max_open_orders) return RiskCheck::OpenOrders;
    const auto n = static_cast<std::uint64_t>(lim_.max_orders_per_window);
    if (sent_head_ >= n) {
      const Nanos oldest = sent_[(sent_head_ - n) % kMaxRate];
      if (now - oldest < lim_.window_ns) return RiskCheck::RateLimit;
    }
    return RiskCheck::Ok;
  }

  RiskLimits lim_;
  std::array<Nanos, kMaxRate> sent_{};
  std::uint64_t sent_head_{0};
  bool killed_{false};
  std::string kill_reason_;
  std::array<std::uint64_t, static_cast<std::size_t>(RiskCheck::kCount)> counts_{};
};

}  // namespace trade
