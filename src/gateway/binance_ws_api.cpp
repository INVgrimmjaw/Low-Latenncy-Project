#include "gateway/binance_ws_api.hpp"

#include <algorithm>
#include <charconv>

#include "core/decimal.hpp"
#include "simdjson.h"

namespace trade {

namespace od = simdjson::ondemand;

// ---- requests -----------------------------------------------------------

WsApiRequests::WsApiRequests(std::string symbol, int recv_window_ms, std::string api_key, const Signer* signer)
    : symbol_(std::move(symbol)),
      recv_window_(std::to_string(recv_window_ms)),
      api_key_(std::move(api_key)),
      signer_(signer) {}

std::string WsApiRequests::request(std::string_view id, std::string_view method, Params params,
                                   bool needs_auth) const {
  if (needs_auth && !session_auth_) {
    params.emplace_back("apiKey", api_key_);
    std::sort(params.begin(), params.end());
    std::string payload;
    for (const auto& [k, v] : params) {
      if (!payload.empty()) payload += '&';
      payload += k + "=" + v;
    }
    params.emplace_back("signature", signer_ != nullptr ? signer_->sign(payload) : std::string());
  }
  std::string out;
  out.reserve(256);
  out += R"({"id":")";
  out += id;
  out += R"(","method":")";
  out += method;
  out += '"';
  if (!params.empty()) {
    out += R"(,"params":{)";
    bool first = true;
    for (const auto& [k, v] : params) {
      if (!first) out += ',';
      first = false;
      out += '"' + k + "\":";
      // integer parameters stay numbers; everything else (prices too) is a string
      const bool numeric = k == "timestamp" || k == "recvWindow" || k == "fromId" || k == "startTime" || k == "limit";
      out += numeric ? v : '"' + v + '"';
    }
    out += '}';
  }
  out += '}';
  return out;
}

std::string WsApiRequests::time() const { return request("time", "time", {}, false); }

std::string WsApiRequests::logon(std::int64_t ts_ms) const {
  // Signed explicitly: logon is what establishes session auth.
  Params p{{"apiKey", api_key_}, {"timestamp", std::to_string(ts_ms)}};
  const std::string payload = "apiKey=" + api_key_ + "&timestamp=" + std::to_string(ts_ms);
  p.emplace_back("signature", signer_ != nullptr ? signer_->sign(payload) : std::string());
  return request("logon", "session.logon", std::move(p), false);
}

std::string WsApiRequests::subscribe_user_data(std::int64_t ts_ms) const {
  if (session_auth_) return request("sub", "userDataStream.subscribe", {}, false);
  return request("sub", "userDataStream.subscribe.signature", {{"timestamp", std::to_string(ts_ms)}}, true);
}

std::string WsApiRequests::place(const OrderRequest& r, std::int64_t ts_ms) const {
  return request("n" + std::to_string(r.id), "order.place",
                 {{"symbol", symbol_},
                  {"side", to_string(r.side)},
                  {"type", "LIMIT_MAKER"},
                  {"price", std::string(FixedStr(r.px).view())},
                  {"quantity", std::string(FixedStr(r.qty).view())},
                  {"newClientOrderId", client_id(r.id)},
                  {"newOrderRespType", "ACK"},
                  {"recvWindow", recv_window_},
                  {"timestamp", std::to_string(ts_ms)}},
                 true);
}

std::string WsApiRequests::cancel(const OrderRequest& r, std::int64_t ts_ms) const {
  return request("c" + std::to_string(r.id), "order.cancel",
                 {{"symbol", symbol_},
                  {"origClientOrderId", client_id(r.id)},
                  {"recvWindow", recv_window_},
                  {"timestamp", std::to_string(ts_ms)}},
                 true);
}

std::string WsApiRequests::cancel_replace(const OrderRequest& r, std::int64_t ts_ms) const {
  return request("r" + std::to_string(r.id) + "_" + std::to_string(r.cancel_id), "order.cancelReplace",
                 {{"symbol", symbol_},
                  {"cancelReplaceMode", "STOP_ON_FAILURE"},
                  {"cancelOrigClientOrderId", client_id(r.cancel_id)},
                  {"side", to_string(r.side)},
                  {"type", "LIMIT_MAKER"},
                  {"price", std::string(FixedStr(r.px).view())},
                  {"quantity", std::string(FixedStr(r.qty).view())},
                  {"newClientOrderId", client_id(r.id)},
                  {"newOrderRespType", "ACK"},
                  {"recvWindow", recv_window_},
                  {"timestamp", std::to_string(ts_ms)}},
                 true);
}

std::string WsApiRequests::cancel_all(std::int64_t ts_ms) const {
  return request("x", "openOrders.cancelAll",
                 {{"symbol", symbol_}, {"recvWindow", recv_window_}, {"timestamp", std::to_string(ts_ms)}}, true);
}

std::string WsApiRequests::my_trades(std::int64_t from_id, std::int64_t start_ms, std::int64_t ts_ms) const {
  Params p{{"symbol", symbol_}, {"limit", "1000"}, {"recvWindow", recv_window_}, {"timestamp", std::to_string(ts_ms)}};
  if (from_id > 0) p.emplace_back("fromId", std::to_string(from_id));
  else p.emplace_back("startTime", std::to_string(start_ms));
  return request("trades", "myTrades", std::move(p), true);
}

std::string WsApiRequests::account_status(std::int64_t ts_ms) const {
  return request("acct", "account.status", {{"recvWindow", recv_window_}, {"timestamp", std::to_string(ts_ms)}}, true);
}

// ---- parsing ------------------------------------------------------------

struct WsApiParser::Impl {
  od::parser parser;
};

WsApiParser::WsApiParser(std::string base_asset, std::string quote_asset)
    : impl_(std::make_unique<Impl>()), base_(std::move(base_asset)), quote_(std::move(quote_asset)) {}

WsApiParser::~WsApiParser() = default;

OrderId WsApiParser::parse_client_id(std::string_view s) noexcept {
  if (s.size() < 2 || s[0] != 't') return 0;
  OrderId id = 0;
  auto [p, ec] = std::from_chars(s.data() + 1, s.data() + s.size(), id);
  if (ec != std::errc() || p != s.data() + s.size()) return 0;
  return id;
}

namespace {

std::int64_t fixed_or_zero(std::string_view s) {
  std::int64_t v = 0;
  return parse_fixed(s, v) ? v : 0;
}

bool parse_event(od::object& ev, WsApiMessage& out, const std::string& base_, const std::string& quote_);

// Commission in quote currency; a commission in the base asset is valued at
// the fill price and also returned in base units. Other assets (e.g. BNB)
// cannot be converted without another price and count as 0.
Notional fee_in_quote(Notional comm, std::string_view asset, Price px, const std::string& base,
                      const std::string& quote, Qty& fee_base) {
  fee_base = 0;
  if (asset == quote) return comm;
  if (asset == base) {
    fee_base = comm;
    return notional(px, comm);
  }
  return 0;
}

// One element of a myTrades result. Returns false if it is not a trade.
bool parse_my_trade(od::object& o, MyTrade& t, const std::string& base, const std::string& quote) {
  bool is_trade = false;
  std::int64_t comm = 0;
  std::string_view comm_asset;
  for (auto f : o) {
    std::string_view k = f.unescaped_key().value();
    if (k == "id") t.trade_id = f.value().get_int64().value();
    else if (k == "orderId") t.exch_order_id = f.value().get_uint64().value();
    else if (k == "price") t.px = fixed_or_zero(f.value().get_string().value());
    else if (k == "qty") t.qty = fixed_or_zero(f.value().get_string().value());
    else if (k == "commission") comm = fixed_or_zero(f.value().get_string().value());
    else if (k == "commissionAsset") comm_asset = f.value().get_string().value();
    else if (k == "time") t.time_ms = f.value().get_int64().value();
    else if (k == "isBuyer") {
      t.side = f.value().get_bool().value() ? Side::Buy : Side::Sell;
      is_trade = true;
    }
  }
  t.fee = fee_in_quote(comm, comm_asset, t.px, base, quote, t.fee_base);
  return is_trade;
}

}  // namespace

bool WsApiParser::parse(std::string_view text, WsApiMessage& out) {
  out = WsApiMessage{};
  buf_.assign(text);
  buf_.append(simdjson::SIMDJSON_PADDING, '\0');
  try {
    od::document doc = impl_->parser.iterate(simdjson::padded_string_view(buf_.data(), text.size(), buf_.size()));
    od::object root = doc.get_object().value();

    // Find the event object: {"subscriptionId":..,"event":{...}} or a bare {"e":...}.
    // A response has "id" and "status".
    bool is_response = false;
    std::string_view event_type;
    for (auto field : root) {
      std::string_view key = field.unescaped_key().value();
      if (key == "id") {
        is_response = true;
        auto v = field.value();
        if (v.type().value() == od::json_type::string) out.id = std::string(v.get_string().value());
        else out.id = std::string(v.raw_json_token().value());
      } else if (key == "status") {
        out.status = static_cast<int>(field.value().get_int64().value());
      } else if (key == "error") {
        od::object err = field.value().get_object().value();
        for (auto ef : err) {
          std::string_view ek = ef.unescaped_key().value();
          if (ek == "code") out.error_code = static_cast<int>(ef.value().get_int64().value());
          else if (ek == "msg") out.error_msg = std::string(ef.value().get_string().value());
        }
      } else if (key == "result") {
        auto v = field.value();
        const od::json_type rt = v.type().value();
        if (rt == od::json_type::object) {
          od::object res = v.get_object().value();  // named: the loop must not range over a temporary
          for (auto rf : res) {
            std::string_view rk = rf.unescaped_key().value();
            if (rk == "serverTime") {
              out.server_time_ms = rf.value().get_int64().value();
            } else if (rk == "balances") {  // account.status
              od::array bals = rf.value().get_array().value();
              for (auto b : bals) {
                od::object bo = b.get_object().value();
                std::string_view asset;
                Qty free = 0, locked = 0;
                for (auto bf : bo) {
                  std::string_view bk = bf.unescaped_key().value();
                  if (bk == "asset") asset = bf.value().get_string().value();
                  else if (bk == "free") free = fixed_or_zero(bf.value().get_string().value());
                  else if (bk == "locked") locked = fixed_or_zero(bf.value().get_string().value());
                }
                if (asset == base_) {
                  out.has_balance = true;
                  out.base_balance = free + locked;
                }
              }
            }
          }
        } else if (rt == od::json_type::array) {  // myTrades (other array results are skipped)
          od::array items = v.get_array().value();
          for (auto item : items) {
            if (item.type().value() != od::json_type::object) continue;
            od::object io = item.get_object().value();
            MyTrade t;
            if (parse_my_trade(io, t, base_, quote_)) out.trades.push_back(t);
          }
        }
      } else if (key == "rateLimits") {
        od::array limits = field.value().get_array().value();
        for (auto lim : limits) {
          std::string_view type, interval;
          std::int64_t num = 0, limit = 0, count = 0;
          od::object lo = lim.get_object().value();
          for (auto lf : lo) {
            std::string_view lk = lf.unescaped_key().value();
            if (lk == "rateLimitType") type = lf.value().get_string().value();
            else if (lk == "interval") interval = lf.value().get_string().value();
            else if (lk == "intervalNum") num = lf.value().get_int64().value();
            else if (lk == "limit") limit = lf.value().get_int64().value();
            else if (lk == "count") count = lf.value().get_int64().value();
          }
          if (type == "ORDERS" && interval == "SECOND" && num == 10) {
            out.orders_10s_limit = static_cast<int>(limit);
            out.orders_10s_count = static_cast<int>(count);
          }
        }
      } else if (key == "event" || key == "e") {
        if (key == "e") {
          // bare event: re-parse the whole document as the event below
          event_type = field.value().get_string().value();
          break;
        }
        od::object ev = field.value().get_object().value();
        return parse_event(ev, out, base_, quote_);
      }
    }
    if (is_response) {
      out.kind = WsApiMessage::Kind::Response;
      return true;
    }
    if (!event_type.empty()) {
      od::document doc2 = impl_->parser.iterate(simdjson::padded_string_view(buf_.data(), text.size(), buf_.size()));
      od::object ev = doc2.get_object().value();
      return parse_event(ev, out, base_, quote_);
    }
    error_ = "unrecognized message";
    return false;
  } catch (const simdjson::simdjson_error& e) {
    error_ = e.what();
    return false;
  }
}

namespace {

bool parse_event(od::object& ev, WsApiMessage& out, const std::string& base_, const std::string& quote_) {
  std::string_view e, c, side, x, reason, orig, comm_asset;
  std::int64_t exch_ms = 0;
  std::uint64_t exch_id = 0;
  Qty order_qty = 0, last_qty = 0, cum_qty = 0;
  Price px = 0, last_px = 0;
  Notional comm = 0;
  for (auto f : ev) {
    std::string_view k = f.unescaped_key().value();
    if (k.size() != 1) continue;
    switch (k[0]) {
      case 'e': e = f.value().get_string().value(); break;
      case 'E': exch_ms = f.value().get_int64().value(); break;
      case 'c': c = f.value().get_string().value(); break;
      case 'S': side = f.value().get_string().value(); break;
      case 'q': order_qty = fixed_or_zero(f.value().get_string().value()); break;
      case 'p': px = fixed_or_zero(f.value().get_string().value()); break;
      case 'C': orig = f.value().get_string().value(); break;
      case 'x': x = f.value().get_string().value(); break;
      case 'r': reason = f.value().get_string().value(); break;
      case 'i': exch_id = f.value().get_uint64().value(); break;
      case 't': out.trade_id = f.value().get_int64().value(); break;
      case 'l': last_qty = fixed_or_zero(f.value().get_string().value()); break;
      case 'z': cum_qty = fixed_or_zero(f.value().get_string().value()); break;
      case 'L': last_px = fixed_or_zero(f.value().get_string().value()); break;
      case 'n': comm = fixed_or_zero(f.value().get_string().value()); break;
      case 'N': {
        auto v = f.value();
        if (v.type().value() == od::json_type::string) comm_asset = v.get_string().value();
        break;
      }
      default: break;
    }
  }
  out.event_type = std::string(e);
  if (e != "executionReport") {
    out.kind = WsApiMessage::Kind::OtherEvent;
    return true;
  }
  out.kind = WsApiMessage::Kind::ExecutionReport;
  out.exec_type = std::string(x);

  ExecReport& r = out.report;
  r.side = side == "SELL" ? Side::Sell : Side::Buy;
  r.exch_order_id = exch_id;
  r.exch_ns = exch_ms * 1'000'000;
  r.px = px;
  r.leaves = order_qty - cum_qty;
  r.set_reason(reason);

  if (x == "NEW") {
    r.type = ExecType::Ack;
    r.id = WsApiParser::parse_client_id(c);
  } else if (x == "TRADE") {
    r.type = ExecType::Fill;
    r.id = WsApiParser::parse_client_id(c);
    r.px = last_px;
    r.qty = last_qty;
    r.fee = fee_in_quote(comm, comm_asset, last_px, base_, quote_, r.fee_base);
  } else if (x == "CANCELED" || x == "EXPIRED" || x == "TRADE_PREVENTION") {
    r.type = ExecType::Canceled;
    r.id = WsApiParser::parse_client_id(orig.empty() ? c : orig);
    if (r.id == 0) r.id = WsApiParser::parse_client_id(c);
  } else if (x == "REJECTED") {
    r.type = ExecType::Rejected;
    r.id = WsApiParser::parse_client_id(c);
  } else {
    return true;  // REPLACED (amend) and others: nothing to do
  }
  out.report_valid = r.id != 0;
  return true;
}

}  // namespace

}  // namespace trade
