// Binance WebSocket API: signing, request building, response/event parsing.
#include <gtest/gtest.h>

#include "gateway/binance_ws_api.hpp"
#include "gateway/fill_tracker.hpp"
#include "gateway/signer.hpp"

using namespace trade;

TEST(Signer, HmacMatchesBinanceDocsExample) {
  auto s = Signer::hmac_sha256("NhqPtmdSJYdKjVHjA7PZj4Mge3R5YNiP1e3UZjInClVN65XAbvqqM6A7H5fATj0j");
  EXPECT_EQ(s->sign("symbol=LTCBTC&side=BUY&type=LIMIT&timeInForce=GTC&quantity=1&price=0.1&recvWindow=5000&"
                    "timestamp=1499827319559"),
            "c8db56825ae71d6d79447849e617115f4a920fa2acdcab2b053c4b2838bd6b71");
}

TEST(Signer, Ed25519SignaturesVerify) {
  unsigned char seed[32];
  for (int i = 0; i < 32; ++i) seed[i] = static_cast<unsigned char>(i + 1);
  auto s = Signer::ed25519_from_raw(seed);
  ASSERT_TRUE(s);
  EXPECT_TRUE(s->is_ed25519());
  const std::string sig = s->sign("apiKey=abc&timestamp=1");
  EXPECT_EQ(sig.size(), 88u);  // base64 of 64 bytes
  EXPECT_TRUE(ed25519_verify_with_seed(seed, "apiKey=abc&timestamp=1", sig));
  EXPECT_FALSE(ed25519_verify_with_seed(seed, "apiKey=abc&timestamp=2", sig));
}

TEST(WsApiRequests, SignedPlaceOrderCarriesSortedHmacSignature) {
  auto hmac = Signer::hmac_sha256("secret");
  WsApiRequests req("BTCUSDT", 5000, "KEY", hmac.get());
  OrderRequest r{};
  r.id = 5;
  r.side = Side::Buy;
  r.px = 4'300'001'000'000;  // 43000.01
  r.qty = 10'000;            // 0.0001
  const std::string j = req.place(r, 1700000000000);
  EXPECT_NE(j.find(R"("id":"n5")"), std::string::npos);
  EXPECT_NE(j.find(R"("method":"order.place")"), std::string::npos);
  EXPECT_NE(j.find(R"("type":"LIMIT_MAKER")"), std::string::npos);
  EXPECT_NE(j.find(R"("price":"43000.01")"), std::string::npos);
  EXPECT_NE(j.find(R"("quantity":"0.0001")"), std::string::npos);
  EXPECT_NE(j.find(R"("newClientOrderId":"t5")"), std::string::npos);
  EXPECT_NE(j.find(R"("timestamp":1700000000000)"), std::string::npos);
  const std::string payload =
      "apiKey=KEY&newClientOrderId=t5&newOrderRespType=ACK&price=43000.01&quantity=0.0001&recvWindow=5000&side=BUY&"
      "symbol=BTCUSDT&timestamp=1700000000000&type=LIMIT_MAKER";
  EXPECT_NE(j.find("\"signature\":\"" + hmac->sign(payload) + "\""), std::string::npos);
}

TEST(WsApiRequests, SessionAuthOmitsKeyAndSignature) {
  unsigned char seed[32] = {7};
  auto ed = Signer::ed25519_from_raw(seed);
  WsApiRequests req("BTCUSDT", 5000, "KEY", ed.get());
  const std::string logon = req.logon(1);
  EXPECT_NE(logon.find(R"("method":"session.logon")"), std::string::npos);
  EXPECT_NE(logon.find(R"("apiKey":"KEY")"), std::string::npos);
  EXPECT_NE(logon.find(R"("signature":")"), std::string::npos);

  req.set_session_auth(true);
  OrderRequest r{};
  r.id = 9;
  r.cancel_id = 8;
  r.side = Side::Sell;
  r.px = 100 * kScale;
  r.qty = kScale;
  const std::string j = req.cancel_replace(r, 2);
  EXPECT_NE(j.find(R"("id":"r9_8")"), std::string::npos);
  EXPECT_NE(j.find(R"("cancelOrigClientOrderId":"t8")"), std::string::npos);
  EXPECT_NE(j.find(R"("cancelReplaceMode":"STOP_ON_FAILURE")"), std::string::npos);
  EXPECT_EQ(j.find("apiKey"), std::string::npos);
  EXPECT_EQ(j.find("signature"), std::string::npos);
  EXPECT_NE(req.subscribe_user_data(3).find(R"("method":"userDataStream.subscribe")"), std::string::npos);
}

TEST(WsApiParser, ResponsesErrorsAndRateLimits) {
  WsApiParser p("BTC", "USDT");
  WsApiMessage m;
  ASSERT_TRUE(p.parse(
      R"({"id":"n5","status":400,"error":{"code":-2010,"msg":"Order would immediately match and take."},)"
      R"("rateLimits":[{"rateLimitType":"ORDERS","interval":"SECOND","intervalNum":10,"limit":50,"count":12}]})",
      m));
  EXPECT_EQ(m.kind, WsApiMessage::Kind::Response);
  EXPECT_EQ(m.id, "n5");
  EXPECT_EQ(m.status, 400);
  EXPECT_EQ(m.error_code, -2010);
  EXPECT_EQ(m.error_msg, "Order would immediately match and take.");
  EXPECT_EQ(m.orders_10s_count, 12);
  EXPECT_EQ(m.orders_10s_limit, 50);

  ASSERT_TRUE(p.parse(R"({"id":"time","status":200,"result":{"serverTime":1656400526260},"rateLimits":[]})", m));
  EXPECT_EQ(m.server_time_ms, 1656400526260);
}

TEST(WsApiParser, ExecutionReports) {
  WsApiParser p("BTC", "USDT");
  WsApiMessage m;
  // wrapped (WebSocket API user data stream)
  ASSERT_TRUE(p.parse(
      R"({"subscriptionId":0,"event":{"e":"executionReport","E":1700000000000,"s":"BTCUSDT","c":"t5","S":"BUY",)"
      R"("o":"LIMIT_MAKER","f":"GTC","q":"0.00100000","p":"43000.00000000","C":"","x":"NEW","X":"NEW","r":"NONE",)"
      R"("i":4293153,"l":"0.00000000","z":"0.00000000","L":"0.00000000","n":"0","N":null,"T":1700000000000}})",
      m));
  EXPECT_EQ(m.kind, WsApiMessage::Kind::ExecutionReport);
  ASSERT_TRUE(m.report_valid);
  EXPECT_EQ(m.report.type, ExecType::Ack);
  EXPECT_EQ(m.report.id, 5u);
  EXPECT_EQ(m.report.exch_order_id, 4293153u);
  EXPECT_EQ(m.report.leaves, 100'000);

  // bare event, fill with commission in quote asset
  ASSERT_TRUE(p.parse(
      R"({"e":"executionReport","E":1,"s":"BTCUSDT","c":"t5","S":"BUY","q":"0.00100000","p":"43000.00000000",)"
      R"("C":"","x":"TRADE","X":"PARTIALLY_FILLED","r":"NONE","i":1,"l":"0.00040000","z":"0.00040000",)"
      R"("L":"43000.00000000","n":"0.01720000","N":"USDT","t":77})",
      m));
  EXPECT_EQ(m.report.type, ExecType::Fill);
  EXPECT_EQ(m.trade_id, 77);
  EXPECT_EQ(m.report.fee_base, 0);
  EXPECT_EQ(m.report.qty, 40'000);
  EXPECT_EQ(m.report.px, 4'300'000'000'000);
  EXPECT_EQ(m.report.leaves, 60'000);
  EXPECT_EQ(m.report.fee, 1'720'000);

  // commission charged in the base asset is valued at the fill price
  ASSERT_TRUE(p.parse(
      R"({"e":"executionReport","E":1,"c":"t6","S":"BUY","q":"1.00000000","p":"100.00000000","C":"","x":"TRADE",)"
      R"("r":"NONE","i":2,"l":"1.00000000","z":"1.00000000","L":"100.00000000","n":"0.00100000","N":"BTC"})",
      m));
  EXPECT_EQ(m.report.fee, 10'000'000);  // 0.001 BTC * 100 = 0.1 USDT
  EXPECT_EQ(m.report.fee_base, 100'000);  // and 0.001 BTC less in the balance

  // cancel: our id is in C (origClientOrderId)
  ASSERT_TRUE(p.parse(
      R"({"e":"executionReport","E":1,"c":"web_123","S":"SELL","q":"1","p":"1","C":"t7","x":"CANCELED","r":"NONE",)"
      R"("i":3,"l":"0","z":"0","L":"0","n":"0","N":null})",
      m));
  EXPECT_EQ(m.report.type, ExecType::Canceled);
  EXPECT_EQ(m.report.id, 7u);
  EXPECT_EQ(m.report.side, Side::Sell);

  // another program's order on the same account is ignored
  ASSERT_TRUE(p.parse(
      R"({"e":"executionReport","E":1,"c":"manual_1","S":"SELL","q":"1","p":"1","C":"","x":"NEW","r":"NONE",)"
      R"("i":3,"l":"0","z":"0","L":"0","n":"0","N":null})",
      m));
  EXPECT_FALSE(m.report_valid);

  ASSERT_TRUE(p.parse(R"({"subscriptionId":0,"event":{"e":"outboundAccountPosition","E":1,"B":[]}})", m));
  EXPECT_EQ(m.kind, WsApiMessage::Kind::OtherEvent);
}

TEST(WsApiParser, ClientIds) {
  EXPECT_EQ(WsApiParser::parse_client_id("t123"), 123u);
  EXPECT_EQ(WsApiParser::parse_client_id("t"), 0u);
  EXPECT_EQ(WsApiParser::parse_client_id("x123"), 0u);
  EXPECT_EQ(WsApiParser::parse_client_id("t12a"), 0u);
}

TEST(WsApiRequests, ReconciliationQueries) {
  auto hmac = Signer::hmac_sha256("secret");
  WsApiRequests req("BTCUSDT", 5000, "KEY", hmac.get());
  const std::string t = req.my_trades(101, 0, 5);
  EXPECT_NE(t.find(R"("id":"trades","method":"myTrades")"), std::string::npos);
  EXPECT_NE(t.find(R"("fromId":101)"), std::string::npos);  // integers are sent as numbers
  EXPECT_NE(t.find(R"("limit":1000)"), std::string::npos);
  EXPECT_EQ(t.find("startTime"), std::string::npos);
  const std::string payload = "apiKey=KEY&fromId=101&limit=1000&recvWindow=5000&symbol=BTCUSDT&timestamp=5";
  EXPECT_NE(t.find("\"signature\":\"" + hmac->sign(payload) + "\""), std::string::npos);

  req.set_session_auth(true);
  const std::string s = req.my_trades(0, 1700000000000, 6);
  EXPECT_NE(s.find(R"("startTime":1700000000000)"), std::string::npos);
  EXPECT_EQ(s.find("fromId"), std::string::npos);
  EXPECT_EQ(s.find("signature"), std::string::npos);
  EXPECT_NE(req.account_status(7).find(R"("id":"acct","method":"account.status")"), std::string::npos);
}

TEST(WsApiParser, MyTradesAndAccountStatus) {
  WsApiParser p("BTC", "USDT");
  WsApiMessage m;
  ASSERT_TRUE(p.parse(
      R"({"id":"trades","status":200,"result":[)"
      R"({"symbol":"BTCUSDT","id":502,"orderId":9001,"orderListId":-1,"price":"43000.00000000","qty":"0.00100000",)"
      R"("quoteQty":"43.00000000","commission":"0.00000100","commissionAsset":"BTC","time":1700000000123,)"
      R"("isBuyer":true,"isMaker":true,"isBestMatch":true},)"
      R"({"symbol":"BTCUSDT","id":503,"orderId":9002,"orderListId":-1,"price":"43001.00000000","qty":"0.00050000",)"
      R"("quoteQty":"21.50050000","commission":"0.02150025","commissionAsset":"USDT","time":1700000000456,)"
      R"("isBuyer":false,"isMaker":true,"isBestMatch":true}],)"
      R"("rateLimits":[{"rateLimitType":"REQUEST_WEIGHT","interval":"MINUTE","intervalNum":1,"limit":6000,"count":20}]})",
      m));
  ASSERT_EQ(m.trades.size(), 2u);
  EXPECT_EQ(m.trades[0].trade_id, 502);
  EXPECT_EQ(m.trades[0].exch_order_id, 9001u);
  EXPECT_EQ(m.trades[0].side, Side::Buy);
  EXPECT_EQ(m.trades[0].px, 4'300'000'000'000);
  EXPECT_EQ(m.trades[0].qty, 100'000);
  EXPECT_EQ(m.trades[0].fee_base, 100);
  EXPECT_EQ(m.trades[0].fee, 4'300'000);  // 0.000001 BTC at 43000 = 0.043 USDT
  EXPECT_EQ(m.trades[0].time_ms, 1700000000123);
  EXPECT_EQ(m.trades[1].side, Side::Sell);
  EXPECT_EQ(m.trades[1].fee, 2'150'025);
  EXPECT_EQ(m.trades[1].fee_base, 0);

  ASSERT_TRUE(p.parse(
      R"({"id":"acct","status":200,"result":{"makerCommission":15,"commissionRates":{"maker":"0.00150000"},)"
      R"("canTrade":true,"accountType":"SPOT","balances":[{"asset":"BNB","free":"1.00000000","locked":"0.00000000"},)"
      R"({"asset":"BTC","free":"1.00050000","locked":"0.00100000"}],"permissions":["SPOT"],"uid":1},"rateLimits":[]})",
      m));
  EXPECT_TRUE(m.has_balance);
  EXPECT_EQ(m.base_balance, 100'150'000);  // free + locked

  // a cancelAll result is an array too, but not of trades
  ASSERT_TRUE(p.parse(
      R"({"id":"x","status":200,"result":[{"symbol":"BTCUSDT","origClientOrderId":"t5","orderId":12,)"
      R"("orderListId":-1,"clientOrderId":"abc","price":"1.0","origQty":"1.0","executedQty":"0","status":"CANCELED",)"
      R"("side":"BUY"}]})",
      m));
  EXPECT_TRUE(m.trades.empty());
  EXPECT_FALSE(m.has_balance);
}

TEST(FillTracker, RecoversOnlyUnseenTradesAndMapsOrderIds) {
  FillTracker ft;
  ft.on_order(9001, 5);
  ft.on_order(9002, 6);
  EXPECT_EQ(ft.order_for(9002), 6u);
  EXPECT_EQ(ft.order_for(1234), 0u);
  EXPECT_TRUE(ft.on_trade(500));  // seen live before the disconnect
  EXPECT_FALSE(ft.on_trade(500));

  std::vector<MyTrade> missed(3);
  missed[0].trade_id = 503;  // out of order on purpose
  missed[0].exch_order_id = 9002;
  missed[0].side = Side::Sell;
  missed[0].qty = 50'000;
  missed[1].trade_id = 500;  // already seen
  missed[1].exch_order_id = 9001;
  missed[2].trade_id = 502;
  missed[2].exch_order_id = 7777;  // an order whose ack was lost too
  missed[2].qty = 100'000;
  std::vector<ExecReport> out;
  EXPECT_EQ(ft.recover(missed, [&](const ExecReport& r) { out.push_back(r); }), 2u);
  ASSERT_EQ(out.size(), 2u);
  EXPECT_EQ(out[0].id, 0u);  // 502 first, unknown order
  EXPECT_EQ(out[0].qty, 100'000);
  EXPECT_EQ(out[1].id, 6u);  // 503
  EXPECT_EQ(out[1].side, Side::Sell);
  EXPECT_EQ(out[1].type, ExecType::Fill);
  EXPECT_EQ(out[1].recovered, 1);
  EXPECT_EQ(ft.last_trade_id(), 503);
  EXPECT_FALSE(ft.on_trade(503));  // the live report arriving late is dropped
  EXPECT_TRUE(ft.on_trade(504));
}
