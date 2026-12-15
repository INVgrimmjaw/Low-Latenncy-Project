#include <gtest/gtest.h>

#include "risk/risk_manager.hpp"

using namespace trade;

namespace {
RiskLimits limits() {
  RiskLimits l;
  l.max_order_qty = 10;
  l.max_position = 20;
  l.max_order_notional = 1000 * kScale;
  l.price_band_bps = 50;
  l.max_open_orders = 2;
  l.max_orders_per_window = 3;
  l.window_ns = 1000;
  l.daily_loss_limit = 5 * kScale;
  return l;
}
constexpr Price kMid = 100 * kScale;
}  // namespace

TEST(Risk, EachCheck) {
  RiskManager r(limits());
  EXPECT_EQ(r.check_new(Side::Buy, kMid, 5, 0, 0, 0, kMid, 0), RiskCheck::Ok);
  EXPECT_EQ(r.check_new(Side::Buy, kMid, 0, 0, 0, 0, kMid, 0), RiskCheck::BadOrder);
  EXPECT_EQ(r.check_new(Side::Buy, kMid, 11, 0, 0, 0, kMid, 0), RiskCheck::OrderQty);
  EXPECT_EQ(r.check_new(Side::Buy, kMid, 5, 10, 6, 0, kMid, 0), RiskCheck::Position);   // 10 + 6 + 5 > 20
  EXPECT_EQ(r.check_new(Side::Sell, kMid, 5, 10, 6, 0, kMid, 0), RiskCheck::Ok);        // reduces
  EXPECT_EQ(r.check_new(Side::Sell, kMid, 5, -10, 6, 0, kMid, 0), RiskCheck::Position);
  EXPECT_EQ(r.check_new(Side::Buy, kMid * 1006 / 1000, 5, 0, 0, 0, kMid, 0), RiskCheck::PriceBand);  // 60 bps
  EXPECT_EQ(r.check_new(Side::Buy, kMid * 1004 / 1000, 5, 0, 0, 0, kMid, 0), RiskCheck::Ok);         // 40 bps
  EXPECT_EQ(r.check_new(Side::Buy, kMid, 5, 0, 0, 2, kMid, 0), RiskCheck::OpenOrders);
  EXPECT_EQ(r.count(RiskCheck::Position), 2u);
}

TEST(Risk, OrderNotional) {
  RiskLimits l = limits();
  l.max_order_qty = 100 * kScale;
  l.max_position = 100 * kScale;
  RiskManager r(l);
  EXPECT_EQ(r.check_new(Side::Buy, kMid, 11 * kScale, 0, 0, 0, kMid, 0), RiskCheck::OrderNotional);  // 1100 > 1000
}

TEST(Risk, SlidingWindowRateLimit) {
  RiskManager r(limits());
  for (Nanos t : {0, 100, 200}) {
    ASSERT_EQ(r.check_new(Side::Buy, kMid, 1, 0, 0, 0, kMid, t), RiskCheck::Ok);
    r.record_order(t);
  }
  EXPECT_EQ(r.check_new(Side::Buy, kMid, 1, 0, 0, 0, kMid, 999), RiskCheck::RateLimit);
  EXPECT_EQ(r.check_new(Side::Buy, kMid, 1, 0, 0, 0, kMid, 1000), RiskCheck::Ok);  // first one left the window
}

TEST(Risk, KillSwitchOnLossAndManual) {
  RiskManager r(limits());
  EXPECT_FALSE(r.on_pnl(-4 * kScale));
  EXPECT_TRUE(r.on_pnl(-6 * kScale));
  EXPECT_TRUE(r.killed());
  EXPECT_EQ(r.check_new(Side::Buy, kMid, 1, 0, 0, 0, kMid, 0), RiskCheck::Killed);

  RiskManager r2(limits());
  r2.kill("operator");
  EXPECT_EQ(r2.kill_reason(), "operator");
  EXPECT_EQ(r2.check_new(Side::Sell, kMid, 1, 0, 0, 0, kMid, 0), RiskCheck::Killed);
}
