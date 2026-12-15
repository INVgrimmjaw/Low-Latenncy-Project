#include <gtest/gtest.h>

#include "strategy/market_maker.hpp"

using namespace trade;

namespace {
constexpr Price kTick = 1'000'000;  // 0.01
constexpr Price px(double v) { return static_cast<Price>(v * 100 + 0.5) * kTick; }

MarketMakerParams params() {
  MarketMakerParams p;
  p.tick_size = kTick;
  p.quote_qty = 10;
  p.min_half_spread_ticks = 1;
  p.vol_mult = 0.0;  // isolate the spread/skew math
  p.skew_ticks_at_max_inventory = 4;
  p.max_inventory = 100;
  return p;
}

MarketView mv(double bid, double ask, Qty bq = 5, Qty aq = 5) {
  MarketView m;
  m.valid = true;
  m.bid = px(bid);
  m.ask = px(ask);
  m.bid_qty = bq;
  m.ask_qty = aq;
  return m;
}
}  // namespace

TEST(MarketMaker, SymmetricQuotesAroundMicroprice) {
  MarketMaker mm(params());
  OrderBook book(kTick);
  // mid 100.005, half spread 0.01 -> bid floor(99.995)=99.99, ask ceil(100.015)=100.02
  const Quotes q = mm.quotes(mv(100.00, 100.01), book, 0);
  ASSERT_TRUE(q.bid.active);
  ASSERT_TRUE(q.ask.active);
  EXPECT_EQ(q.bid.px, px(99.99));
  EXPECT_EQ(q.ask.px, px(100.02));
  EXPECT_EQ(q.bid.qty, 10);
}

TEST(MarketMaker, MicropriceLeansTowardThinSide) {
  MarketMaker mm(params());
  OrderBook book(kTick);
  // heavy bid (95) vs light ask (5): fair close to the ask -> quotes shift up
  const Quotes q = mm.quotes(mv(100.00, 100.10, 95, 5), book, 0);
  EXPECT_GT(mm.fair(), px(100.05));
  EXPECT_EQ(q.ask.px, px(100.11));
}

TEST(MarketMaker, InventorySkewsQuotesDown) {
  MarketMaker mm(params());
  OrderBook book(kTick);
  // long half the max -> reservation 2 ticks lower
  const Quotes q = mm.quotes(mv(100.00, 100.10), book, 50);
  const Quotes q0 = MarketMaker(params()).quotes(mv(100.00, 100.10), book, 0);
  EXPECT_EQ(q.bid.px, q0.bid.px - 2 * kTick);
  EXPECT_EQ(q.ask.px, q0.ask.px - 2 * kTick);
}

TEST(MarketMaker, StaysPassiveAndRespectsInventoryLimit) {
  MarketMakerParams p = params();
  p.skew_ticks_at_max_inventory = 50;  // big skew pushes the ask through the bid
  MarketMaker mm(p);
  OrderBook book(kTick);
  const Quotes q = mm.quotes(mv(100.00, 100.01), book, 95);
  EXPECT_FALSE(q.bid.active);                    // 95 + 10 > max 100
  EXPECT_TRUE(q.ask.active);
  EXPECT_GE(q.ask.px, px(100.01));               // never at or below the best bid
  EXPECT_LT(q.bid.px, px(100.01));               // never at or above the best ask

  const Quotes none = mm.quotes(MarketView{}, book, 0);
  EXPECT_FALSE(none.bid.active);
  EXPECT_FALSE(none.ask.active);
}

TEST(MarketMaker, VolatilityWidensSpread) {
  MarketMakerParams p = params();
  p.vol_mult = 3.0;
  p.ewma_alpha = 0.5;
  MarketMaker mm(p);
  OrderBook book(kTick);
  for (int i = 0; i < 20; ++i) mm.quotes(mv(i % 2 ? 100.10 : 100.00, i % 2 ? 100.11 : 100.01), book, 0);
  const Quotes q = mm.quotes(mv(100.00, 100.01), book, 0);
  EXPECT_GT(mm.sigma(), 0.0);
  EXPECT_LT(q.bid.px, px(99.99));  // wider than the 1-tick minimum
}
