// Order state machine and position accounting.
#include <gtest/gtest.h>

#include "oms/order_manager.hpp"
#include "oms/position.hpp"

using namespace trade;

TEST(OrderManager, LifecycleAckPartialFillCancel) {
  OrderManager<8> oms;
  Order* o = oms.create(Side::Buy, 100, 10, 0);
  ASSERT_NE(o, nullptr);
  const OrderId id = o->id;
  EXPECT_EQ(o->status, OrdStatus::PendingNew);
  EXPECT_EQ(oms.open_qty(Side::Buy), 10);
  EXPECT_FALSE(oms.request_cancel(*o));  // cannot cancel before the exchange acks

  oms.on_ack(*o, 555);
  EXPECT_EQ(o->status, OrdStatus::New);
  EXPECT_FALSE(oms.on_fill(*o, 4));
  EXPECT_EQ(o->status, OrdStatus::PartiallyFilled);
  EXPECT_EQ(oms.open_qty(Side::Buy), 6);

  ASSERT_TRUE(oms.request_cancel(*o));
  EXPECT_EQ(o->status, OrdStatus::PendingCancel);
  oms.on_fill(*o, 1);  // fill racing the cancel
  EXPECT_EQ(o->status, OrdStatus::PendingCancel);
  oms.on_canceled(*o);
  EXPECT_EQ(oms.find(id), nullptr);
  EXPECT_EQ(oms.open_qty(Side::Buy), 0);
  EXPECT_EQ(oms.live_count(), 0u);
}

TEST(OrderManager, CancelRejectRestoresStateAndFullFillReleases) {
  OrderManager<8> oms;
  Order* o = oms.create(Side::Sell, 100, 5, 0);
  const OrderId id = o->id;
  oms.on_ack(*o, 1);
  oms.request_cancel(*o);
  oms.on_cancel_rejected(*o);
  EXPECT_EQ(o->status, OrdStatus::New);
  EXPECT_TRUE(oms.on_fill(*o, 5));
  EXPECT_EQ(oms.find(id), nullptr);
  EXPECT_EQ(oms.open_qty(Side::Sell), 0);
}

TEST(OrderManager, RejectAndStaleIdsAndCapacity) {
  OrderManager<2> oms;
  Order* a = oms.create(Side::Buy, 1, 1, 0);
  Order* b = oms.create(Side::Buy, 1, 1, 0);
  EXPECT_EQ(oms.create(Side::Buy, 1, 1, 0), nullptr);  // full
  const OrderId old = a->id;
  oms.on_rejected(*a);
  Order* c = oms.create(Side::Buy, 1, 1, 0);  // reuses a's slot with a new id
  ASSERT_NE(c, nullptr);
  EXPECT_NE(c->id, old);
  EXPECT_GT(c->id, b->id);           // ids keep increasing
  EXPECT_EQ(oms.find(old), nullptr);  // the stale id does not find the new order
  EXPECT_EQ(oms.find(c->id), c);
}

TEST(Position, AverageCostRealizedAndFlip) {
  Position p;
  const Price px100 = 100 * kScale, px110 = 110 * kScale, px90 = 90 * kScale;
  const Qty one = kScale, two = 2 * kScale;

  p.on_fill(Side::Buy, px100, two, 0);  // long 2 @ 100
  EXPECT_EQ(p.qty(), two);
  EXPECT_EQ(p.avg_price(), px100);
  EXPECT_EQ(p.unrealized(px110), 20 * kScale);

  p.on_fill(Side::Sell, px110, one, 0);  // close 1 -> +10
  EXPECT_EQ(p.realized(), 10 * kScale);
  EXPECT_EQ(p.qty(), one);
  EXPECT_EQ(p.avg_price(), px100);

  p.on_fill(Side::Sell, px90, two, kScale);  // close 1 (-10), open short 1 @ 90, fee 1
  EXPECT_EQ(p.realized(), 0);
  EXPECT_EQ(p.qty(), -one);
  EXPECT_EQ(p.avg_price(), px90);
  EXPECT_EQ(p.fees(), kScale);
  EXPECT_EQ(p.unrealized(80 * kScale), 10 * kScale);  // short gains when price falls
  EXPECT_EQ(p.total_pnl(80 * kScale), 9 * kScale);

  p.on_fill(Side::Buy, 80 * kScale, one, 0);
  EXPECT_EQ(p.qty(), 0);
  EXPECT_EQ(p.realized(), 10 * kScale);
  EXPECT_EQ(p.unrealized(1), 0);
}
