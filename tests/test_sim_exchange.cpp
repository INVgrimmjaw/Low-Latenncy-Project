// Simulated exchange: latency, post-only rejects, queue position, fills.
#include <gtest/gtest.h>

#include <vector>

#include "gateway/sim_exchange.hpp"

using namespace trade;

namespace {

constexpr Nanos kLat = 10;

struct Harness {
  SimExchange ex{SimConfig{kLat, 1000}};
  OrderBook book{1};
  std::vector<ExecReport> reports;

  Harness() {
    book.apply(Side::Buy, 100, 50);  // best bid 100 x 50
    book.apply(Side::Sell, 102, 40);
    book.set_valid(true);
  }
  void poll(Nanos now) {
    ex.poll(now, book, [&](const ExecReport& r) { reports.push_back(r); });
  }
  void send(ReqType t, OrderId id, Side s, Price p, Qty q, Nanos now, OrderId cancel_id = 0) {
    OrderRequest r{};
    r.type = t;
    r.id = id;
    r.cancel_id = cancel_id;
    r.side = s;
    r.px = p;
    r.qty = q;
    ex.send(r, now);
  }
  void trade(Side aggressor, Price p, Qty q, Nanos now) {
    MdEvent e{};
    e.type = MdType::Trade;
    e.trade.aggressor = aggressor;
    e.trade.px = p;
    e.trade.qty = q;
    ex.on_market_data(e, book, now);
  }
};

}  // namespace

TEST(SimExchange, AckArrivesAfterRoundTrip) {
  Harness h;
  h.send(ReqType::New, 1, Side::Buy, 100, 5, 0);
  h.poll(kLat);  // reached the exchange, report still on its way back
  EXPECT_TRUE(h.reports.empty());
  h.poll(2 * kLat);
  ASSERT_EQ(h.reports.size(), 1u);
  EXPECT_EQ(h.reports[0].type, ExecType::Ack);
}

TEST(SimExchange, PostOnlyCrossingIsRejected) {
  Harness h;
  h.send(ReqType::New, 1, Side::Buy, 102, 5, 0);
  h.poll(100);
  ASSERT_EQ(h.reports.size(), 1u);
  EXPECT_EQ(h.reports[0].type, ExecType::Rejected);
}

TEST(SimExchange, QueuePositionThenFill) {
  Harness h;
  h.send(ReqType::New, 1, Side::Buy, 100, 5, 0);  // joins behind 50
  h.poll(kLat);
  h.trade(Side::Sell, 100, 30, 20);  // eats 30 of the 50 ahead
  h.trade(Side::Buy, 100, 100, 21);  // buy aggressor cannot fill a bid
  h.trade(Side::Sell, 100, 23, 22);  // 20 left ahead, 3 fill us
  h.poll(100);
  ASSERT_EQ(h.reports.size(), 2u);
  EXPECT_EQ(h.reports[1].type, ExecType::Fill);
  EXPECT_EQ(h.reports[1].qty, 3);
  EXPECT_EQ(h.reports[1].leaves, 2);
  EXPECT_EQ(h.reports[1].px, 100);
  EXPECT_GT(h.reports[1].fee, -1);
  h.trade(Side::Sell, 99, 1, 30);  // trades through our price: rest fills
  h.poll(200);
  ASSERT_EQ(h.reports.size(), 3u);
  EXPECT_EQ(h.reports[2].qty, 2);
  EXPECT_EQ(h.reports[2].leaves, 0);
  EXPECT_EQ(h.ex.resting(), 0u);
}

TEST(SimExchange, FeeIsChargedOnNotional) {
  Harness h;
  h.book.apply(Side::Buy, 100 * kScale, 0);
  h.send(ReqType::New, 1, Side::Sell, 200 * kScale, kScale, 0);  // sell 1 @ 200, fee 10 bps
  h.poll(kLat);
  h.trade(Side::Buy, 201 * kScale, kScale, 15);
  h.poll(100);
  ASSERT_EQ(h.reports.back().type, ExecType::Fill);
  EXPECT_EQ(h.reports.back().fee, 20'000'000);  // 0.2 USDT
}

TEST(SimExchange, CancelReplaceAndCancelAll) {
  Harness h;
  h.send(ReqType::New, 1, Side::Buy, 100, 5, 0);
  h.send(ReqType::New, 2, Side::Sell, 102, 5, 0);
  h.send(ReqType::Replace, 3, Side::Buy, 99, 5, 1, 1);
  h.send(ReqType::Cancel, 42, Side::Buy, 0, 0, 1);  // unknown
  h.poll(100);
  // acks 1,2 ; canceled 1 ; ack 3 ; cancel rejected 42
  ASSERT_EQ(h.reports.size(), 5u);
  EXPECT_EQ(h.reports[2].type, ExecType::Canceled);
  EXPECT_EQ(h.reports[2].id, 1u);
  EXPECT_EQ(h.reports[3].type, ExecType::Ack);
  EXPECT_EQ(h.reports[3].id, 3u);
  EXPECT_EQ(h.reports[4].type, ExecType::CancelRejected);

  h.send(ReqType::CancelAll, 0, Side::Buy, 0, 0, 200);
  h.poll(300);
  EXPECT_EQ(h.ex.resting(), 0u);
  EXPECT_EQ(h.reports.back().type, ExecType::Canceled);
}
