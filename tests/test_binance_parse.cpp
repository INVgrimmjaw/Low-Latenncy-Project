// Parsing real-shaped Binance Spot payloads.
#include <gtest/gtest.h>

#include "marketdata/binance_parse.hpp"

using namespace trade;

TEST(BinanceParse, DepthDiff) {
  BinanceParser p;
  DepthDiff d;
  BookTickerMsg t;
  TradeMsg tr;
  const char* frame =
      R"({"stream":"btcusdt@depth@100ms","data":{"e":"depthUpdate","E":1700000000123,"s":"BTCUSDT",)"
      R"("U":157,"u":160,"b":[["43000.01000000","0.50000000"],["42999.00000000","0.00000000"]],)"
      R"("a":[["43000.02000000","1.25000000"]]}})";
  ASSERT_EQ(p.parse_frame(frame, d, t, tr), StreamKind::Depth);
  EXPECT_EQ(d.first_id, 157u);
  EXPECT_EQ(d.last_id, 160u);
  EXPECT_EQ(d.exch_ns, 1700000000123LL * 1'000'000);
  ASSERT_EQ(d.bids.size(), 2u);
  EXPECT_EQ(d.bids[0].px, 4'300'001'000'000);
  EXPECT_EQ(d.bids[0].qty, 50'000'000);
  EXPECT_EQ(d.bids[1].qty, 0);
  ASSERT_EQ(d.asks.size(), 1u);
  EXPECT_EQ(d.asks[0].qty, 125'000'000);
}

TEST(BinanceParse, BookTickerAndTrade) {
  BinanceParser p;
  DepthDiff d;
  BookTickerMsg t;
  TradeMsg tr;
  const char* tob =
      R"({"stream":"btcusdt@bookTicker","data":{"u":400900217,"s":"BTCUSDT","b":"25.35190000",)"
      R"("B":"31.21000000","a":"25.36520000","A":"40.66000000"}})";
  ASSERT_EQ(p.parse_frame(tob, d, t, tr), StreamKind::BookTicker);
  EXPECT_EQ(t.update_id, 400900217u);
  EXPECT_EQ(t.tob.bid_px, 2'535'190'000);
  EXPECT_EQ(t.tob.ask_qty, 4'066'000'000);

  const char* trade =
      R"({"stream":"btcusdt@trade","data":{"e":"trade","E":1700000000500,"s":"BTCUSDT","t":12345,)"
      R"("p":"43000.10000000","q":"0.01000000","T":1700000000499,"m":true,"M":true}})";
  ASSERT_EQ(p.parse_frame(trade, d, t, tr), StreamKind::Trade);
  EXPECT_EQ(tr.tick.trade_id, 12345u);
  EXPECT_EQ(tr.tick.px, 4'300'010'000'000);
  EXPECT_EQ(tr.tick.qty, 1'000'000);
  EXPECT_EQ(tr.tick.aggressor, Side::Sell);  // buyer was maker -> seller took
  EXPECT_EQ(tr.trade_ns, 1700000000499LL * 1'000'000);
}

TEST(BinanceParse, SnapshotAndErrors) {
  BinanceParser p;
  DepthSnapshot s;
  ASSERT_TRUE(p.parse_snapshot(
      R"({"lastUpdateId":1027024,"bids":[["4.00000000","431.00000000"]],"asks":[["4.00000200","12.00000000"]]})", s));
  EXPECT_EQ(s.last_update_id, 1027024u);
  EXPECT_EQ(s.bids[0].px, 400'000'000);
  EXPECT_EQ(s.asks[0].px, 400'000'200);

  DepthDiff d;
  BookTickerMsg t;
  TradeMsg tr;
  EXPECT_EQ(p.parse_frame("{not json", d, t, tr), StreamKind::Error);
  EXPECT_EQ(p.parse_frame(R"({"stream":"btcusdt@bookTicker","data":{"u":1,"b":"x"}})", d, t, tr), StreamKind::Error);
  EXPECT_EQ(p.parse_frame(R"({"stream":"btcusdt@kline_1m","data":{}})", d, t, tr), StreamKind::Other);
}
