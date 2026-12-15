#include <gtest/gtest.h>

#include "marketdata/order_book.hpp"

using namespace trade;

namespace {
constexpr Price P(double x) { return static_cast<Price>(x * 100) * 1'000'000; }  // 2-decimal prices
}

TEST(OrderBook, InsertUpdateDeleteKeepsSidesSorted) {
  OrderBook b(1'000'000);
  b.apply(Side::Buy, P(100.00), 5);
  b.apply(Side::Buy, P(99.98), 7);
  b.apply(Side::Buy, P(99.99), 6);
  b.apply(Side::Sell, P(100.02), 3);
  b.apply(Side::Sell, P(100.01), 2);
  b.apply(Side::Sell, P(100.05), 9);

  EXPECT_EQ(b.best_bid(), P(100.00));
  EXPECT_EQ(b.best_ask(), P(100.01));
  EXPECT_EQ(b.level(Side::Buy, 1).px, P(99.99));
  EXPECT_EQ(b.level(Side::Buy, 2).px, P(99.98));
  EXPECT_EQ(b.level(Side::Sell, 1).px, P(100.02));
  EXPECT_EQ(b.level(Side::Sell, 2).px, P(100.05));

  b.apply(Side::Buy, P(99.99), 60);  // update
  EXPECT_EQ(b.qty_at(Side::Buy, P(99.99)), 60);
  b.apply(Side::Buy, P(100.00), 0);  // delete best
  EXPECT_EQ(b.best_bid(), P(99.99));
  EXPECT_EQ(b.best_bid_qty(), 60);
  b.apply(Side::Sell, P(123.00), 0);  // deleting a missing level is a no-op
  EXPECT_EQ(b.depth(Side::Sell), 3u);
  EXPECT_FALSE(b.crossed());
  EXPECT_EQ(b.qty_at(Side::Sell, P(100.03)), 0);
}

TEST(OrderBook, NextBestFoundAcrossSparseLevels) {
  OrderBook b(1);
  b.apply(Side::Buy, 100'000, 1);
  b.apply(Side::Buy, 99'000, 2);    // 1,000 ticks below
  b.apply(Side::Buy, 90'000, 3);    // far below, several bitmap words away
  b.apply(Side::Sell, 100'005, 4);
  b.apply(Side::Sell, 100'700, 5);
  b.apply(Side::Buy, 100'000, 0);
  EXPECT_EQ(b.best_bid(), 99'000);
  b.apply(Side::Buy, 99'000, 0);
  EXPECT_EQ(b.best_bid(), 90'000);
  b.apply(Side::Sell, 100'005, 0);
  EXPECT_EQ(b.best_ask(), 100'700);
  Level top[4];
  EXPECT_EQ(b.top(Side::Buy, top, 4), 1u);
  EXPECT_EQ(top[0].qty, 3);
  b.apply(Side::Buy, 90'000, 0);
  EXPECT_EQ(b.best_bid(), kNoPrice);
  EXPECT_EQ(b.depth(Side::Buy), 0u);
  EXPECT_EQ(b.level(Side::Buy, 0).px, 0);
}

TEST(OrderBook, WrapsAroundTheRingAndIgnoresFarOrMisalignedPrices) {
  OrderBook b(10);
  const Price base = 10 * static_cast<Price>(OrderBook::kTicks) * 3 - 50;  // straddles a ring boundary
  for (int i = 0; i < 20; ++i) b.apply(Side::Buy, base - i * 10, 1 + i);
  for (int i = 0; i < 20; ++i) b.apply(Side::Sell, base + 10 + i * 10, 1 + i);
  EXPECT_EQ(b.best_bid(), base);
  EXPECT_EQ(b.best_ask(), base + 10);
  for (int i = 0; i < 19; ++i) b.apply(Side::Buy, base - i * 10, 0);
  EXPECT_EQ(b.best_bid(), base - 190);
  for (int i = 0; i < 19; ++i) b.apply(Side::Sell, base + 10 + i * 10, 0);
  EXPECT_EQ(b.best_ask(), base + 200);

  b.apply(Side::Buy, base + 3, 7);                                          // not on the tick grid
  b.apply(Side::Buy, base - 10 * static_cast<Price>(OrderBook::kTicks), 7);  // a whole ring away
  EXPECT_EQ(b.ignored(), 2u);
  EXPECT_EQ(b.depth(Side::Buy), 1u);
}

TEST(OrderBook, StaleLevelFromAnotherLapIsReplaced) {
  OrderBook b(1);
  const Price far = 1'000'000;
  b.apply(Side::Buy, far, 5);                                  // stale level left behind
  for (Price p = far; p < far + OrderBook::kHalf - 10; p += 1000) {  // market drifts up, old levels never deleted
    b.apply(Side::Buy, p + 1000, 1);
  }
  const Price alias = far + static_cast<Price>(OrderBook::kTicks);  // same ring slot as `far`
  b.apply(Side::Buy, alias, 9);
  EXPECT_EQ(b.qty_at(Side::Buy, alias), 9);
  EXPECT_EQ(b.qty_at(Side::Buy, far), 0);
}

TEST(OrderBook, LevelChangedWhileOutsideTheWindowKeepsItsUpdates) {
  // Seen live: a bid 307 $ under the best was cancelled while the best was
  // 331 $ away (outside the window). The cancel was dropped, and when the
  // price came back the dead level resurfaced and crossed the book.
  OrderBook b(1);
  const Price best = 1'000'000;
  const Price deep = best - (OrderBook::kHalf - 100);  // inside the window
  b.apply(Side::Buy, best, 1);
  b.apply(Side::Buy, deep, 7);
  b.apply(Side::Buy, best + 200, 1);  // rally: `deep` is now outside the window
  b.apply(Side::Buy, deep, 3);        // changed while far away
  EXPECT_EQ(b.qty_at(Side::Buy, deep), 3);
  b.apply(Side::Buy, deep, 0);  // cancelled while far away
  EXPECT_EQ(b.qty_at(Side::Buy, deep), 0);

  b.apply(Side::Buy, best + 200, 0);  // the price falls back through every level
  b.apply(Side::Buy, best, 0);
  EXPECT_EQ(b.best_bid(), kNoPrice);
  EXPECT_EQ(b.depth(Side::Buy), 0u);

  // a new level that far away is still not stored
  b.apply(Side::Buy, best + 200, 1);
  const auto ignored = b.ignored();
  b.apply(Side::Buy, deep - 50, 4);
  EXPECT_EQ(b.ignored(), ignored + 1);
  EXPECT_EQ(b.qty_at(Side::Buy, deep - 50), 0);
}

TEST(OrderBook, ClearResetsState) {
  OrderBook b(1);
  b.apply(Side::Buy, 10, 1);
  b.set_valid(true);
  b.set_last_update_id(5);
  b.clear();
  EXPECT_EQ(b.best_bid(), kNoPrice);
  EXPECT_FALSE(b.valid());
  EXPECT_EQ(b.last_update_id(), 0u);
}
