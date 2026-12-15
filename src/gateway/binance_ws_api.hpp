#pragma once
// Binance Spot WebSocket API: request building and message parsing.
// Pure functions of their inputs (no I/O), so they are unit-tested directly.
//
// Ids we put in requests encode what they were for, so an error response can
// be mapped back to our orders without a lookup table:
//   n<id>  order.place            c<id>  order.cancel
//   r<new>_<old>  order.cancelReplace     x  openOrders.cancelAll
//   trades  myTrades              acct  account.status   (reconciliation)
// Our client order ids are "t<id>".

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "gateway/signer.hpp"
#include "oms/order_messages.hpp"

namespace trade {

class WsApiRequests {
 public:
  // session_auth: requests rely on a logged-in session (Ed25519) and carry
  // only a timestamp. Otherwise every signed request carries apiKey + HMAC.
  WsApiRequests(std::string symbol, int recv_window_ms, std::string api_key, const Signer* signer);

  void set_session_auth(bool on) noexcept { session_auth_ = on; }
  bool session_auth() const noexcept { return session_auth_; }

  std::string time() const;
  std::string logon(std::int64_t ts_ms) const;
  std::string subscribe_user_data(std::int64_t ts_ms) const;
  std::string place(const OrderRequest& r, std::int64_t ts_ms) const;
  std::string cancel(const OrderRequest& r, std::int64_t ts_ms) const;
  std::string cancel_replace(const OrderRequest& r, std::int64_t ts_ms) const;
  std::string cancel_all(std::int64_t ts_ms) const;
  // Our trades on the symbol: from trade id `from_id` if > 0, else since `start_ms`.
  std::string my_trades(std::int64_t from_id, std::int64_t start_ms, std::int64_t ts_ms) const;
  std::string account_status(std::int64_t ts_ms) const;

  static std::string client_id(OrderId id) { return "t" + std::to_string(id); }

 private:
  using Params = std::vector<std::pair<std::string, std::string>>;
  std::string request(std::string_view id, std::string_view method, Params params, bool needs_auth) const;

  std::string symbol_;
  std::string recv_window_;
  std::string api_key_;
  const Signer* signer_;
  bool session_auth_{false};
};

// One of our trades, from a myTrades response.
struct MyTrade {
  std::int64_t trade_id{0};
  std::uint64_t exch_order_id{0};
  Side side{Side::Buy};
  Price px{0};
  Qty qty{0};
  Notional fee{0};  // in quote currency
  Qty fee_base{0};  // fee paid in the base asset, base units
  std::int64_t time_ms{0};
};

// Parsed incoming message.
struct WsApiMessage {
  enum class Kind { Response, ExecutionReport, OtherEvent, Invalid };
  Kind kind{Kind::Invalid};

  // Response
  std::string id;
  int status{0};
  int error_code{0};
  std::string error_msg;
  std::int64_t server_time_ms{0};  // from a `time` response
  int orders_10s_count{-1};
  int orders_10s_limit{-1};
  std::vector<MyTrade> trades;  // from a myTrades response
  bool has_balance{false};      // account.status listed the base asset
  Qty base_balance{0};          // its free + locked

  // ExecutionReport (already mapped to our engine's report)
  ExecReport report{};
  bool report_valid{false};  // false for reports we do not act on (e.g. other bots' orders)
  std::int64_t trade_id{-1};  // Binance "t": the trade's id for TRADE reports
  std::string exec_type;     // Binance "x"
  std::string event_type;    // OtherEvent: Binance "e"
};

class WsApiParser {
 public:
  // base/quote asset names convert commissions to quote currency.
  WsApiParser(std::string base_asset, std::string quote_asset);
  ~WsApiParser();

  bool parse(std::string_view text, WsApiMessage& out);
  const std::string& last_error() const noexcept { return error_; }

  // "t123" -> 123; anything else -> 0
  static OrderId parse_client_id(std::string_view s) noexcept;

 private:
  struct Impl;  // holds the simdjson parser (kept out of this header)
  std::unique_ptr<Impl> impl_;
  std::string buf_;
  std::string base_, quote_;
  std::string error_;
};

}  // namespace trade
