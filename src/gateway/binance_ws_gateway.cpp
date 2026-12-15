#include "gateway/binance_ws_gateway.hpp"

#include <functional>
#include <stdexcept>
#include <thread>

#include "core/decimal.hpp"
#include "core/log.hpp"
#include "core/tsc_clock.hpp"
#include "net/tls_ws.hpp"

namespace trade {

namespace {
constexpr Nanos kSec = 1'000'000'000;

struct FatalError : std::runtime_error {
  using std::runtime_error::runtime_error;
};
}  // namespace

struct BinanceWsGateway::Conn {
  net::WsStream& ws;
  std::deque<std::string> outq;
  bool writing{false};
  boost::system::error_code error;
};

BinanceWsGateway::BinanceWsGateway(BinanceGatewayConfig cfg, OrderQueue& requests, ExecQueue& reports)
    : cfg_(std::move(cfg)), requests_(requests), reports_(reports), parser_(cfg_.base_asset, cfg_.quote_asset) {}

BinanceWsGateway::~BinanceWsGateway() = default;

bool BinanceWsGateway::init(std::string* error) {
  if (cfg_.api_key.empty()) {
    *error = "BINANCE_API_KEY is not set";
    return false;
  }
  if (!cfg_.ed25519_key_path.empty()) {
    signer_ = Signer::ed25519_from_pem(cfg_.ed25519_key_path, error);
    if (!signer_) return false;
  } else if (!cfg_.hmac_secret.empty()) {
    signer_ = Signer::hmac_sha256(cfg_.hmac_secret);
  } else {
    *error = "set BINANCE_ED25519_KEY (path to private key PEM) or BINANCE_API_SECRET";
    return false;
  }
  req_ = std::make_unique<WsApiRequests>(cfg_.symbol, cfg_.recv_window_ms, cfg_.api_key, signer_.get());
  return true;
}

std::int64_t BinanceWsGateway::now_ms() const noexcept { return wall_ns() / 1'000'000 + time_offset_ms_; }

void BinanceWsGateway::emit(const ExecReport& r) {
  while (!reports_.try_push(r)) {
    if (stop_ != nullptr && stop_->load(std::memory_order_relaxed)) return;
    cpu_relax();
  }
}

void BinanceWsGateway::emit_simple(ExecType type, OrderId id, std::string_view reason) {
  ExecReport r{};
  r.type = type;
  r.id = id;
  r.recv_tsc = rdtsc();
  r.set_reason(reason);
  emit(r);
}

void BinanceWsGateway::send(std::string msg) {
  if (conn_ == nullptr) return;
  conn_->outq.push_back(std::move(msg));
  if (conn_->writing) return;
  // Start the async write chain: one outstanding write at a time.
  struct Writer {
    BinanceWsGateway* self;
    void operator()() const {
      Conn* c = self->conn_;
      if (c == nullptr || c->writing || c->outq.empty()) return;
      c->writing = true;
      c->ws.async_write(net::asio::buffer(c->outq.front()), [s = self](boost::system::error_code ec, std::size_t) {
        Conn* cc = s->conn_;
        if (cc == nullptr) return;
        cc->writing = false;
        if (ec) {
          cc->error = ec;
          return;
        }
        cc->outq.pop_front();
        Writer{s}();
      });
    }
  };
  Writer{this}();
}

void BinanceWsGateway::run(const std::atomic<bool>& stop) {
  stop_ = &stop;
  int backoff_s = 1;
  while (!stop.load(std::memory_order_relaxed)) {
    bool connected = false;
    std::string why = "disconnected";
    try {
      session(stop, connected);
    } catch (const FatalError& e) {
      TLOG_ERROR("gateway: {} (not retrying)", e.what());
      fatal_.store(true, std::memory_order_release);
      why = e.what();
    } catch (const std::exception& e) {
      TLOG_ERROR("gateway: connection error: {}", e.what());
      why = e.what();
    }
    const bool was_ready = ready_.exchange(false, std::memory_order_acq_rel);
    conn_ = nullptr;
    if (was_ready || fatal()) emit_simple(ExecType::GatewayDown, 0, why);
    if (stop.load(std::memory_order_relaxed) || fatal()) break;

    // keep answering the engine while disconnected
    if (connected) backoff_s = 1;
    TLOG_WARN("gateway: reconnecting in {}s", backoff_s);
    const Nanos until = mono_ns() + backoff_s * kSec;
    while (mono_ns() < until && !stop.load(std::memory_order_relaxed)) {
      OrderRequest r;
      while (requests_.try_pop(r)) handle_request(r);
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    backoff_s = std::min(backoff_s * 2, 30);
  }
  // drain anything left so the engine is not left waiting
  OrderRequest r;
  while (requests_.try_pop(r)) handle_request(r);
}

void BinanceWsGateway::session(const std::atomic<bool>& stop, bool& connected) {
  net::asio::io_context ioc;
  net::ssl::context tls = net::make_client_tls();
  net::WsStream ws(ioc, tls);
  TLOG_INFO("gateway: connecting wss://{}:{}{}", cfg_.host, cfg_.port, cfg_.target);
  net::ws_connect(ws, cfg_.host, cfg_.port, cfg_.target, std::chrono::seconds(cfg_.idle_timeout_s));
  ws.text(true);
  connected = true;
  TLOG_INFO("gateway: connected");

  Conn conn{ws, {}, false, {}};
  conn_ = &conn;
  req_->set_session_auth(false);
  phase_ = Phase::Connecting;

  net::beast::flat_buffer buf;
  boost::system::error_code read_error;
  auto guard = net::asio::make_work_guard(ioc);
  std::function<void()> start_read = [&] {
    ws.async_read(buf, [&](boost::system::error_code ec, std::size_t) {
      const Tsc recv_tsc = rdtsc();
      if (ec) {
        read_error = ec;
        return;
      }
      const auto data = buf.cdata();
      on_message(std::string_view(static_cast<const char*>(data.data()), data.size()), recv_tsc);
      buf.consume(buf.size());
      start_read();
    });
  };
  start_read();

  // handshake: time sync first, then authenticate
  time_req_sent_ns_ = wall_ns();
  send(req_->time());
  if (signer_->is_ed25519()) {
    send(req_->logon(now_ms()));
  } else {
    send(req_->subscribe_user_data(now_ms()));
  }

  Nanos next_time_sync = mono_ns() + cfg_.time_sync_interval_s * kSec;
  while (!stop.load(std::memory_order_relaxed)) {
    if (cfg_.busy_poll) ioc.poll();
    else ioc.run_one_for(std::chrono::milliseconds(1));
    if (read_error) throw boost::system::system_error(read_error, "gateway read");
    if (conn.error) throw boost::system::system_error(conn.error, "gateway write");
    if (fatal()) throw FatalError("authentication failed");

    OrderRequest r;
    while (requests_.try_pop(r)) handle_request(r);

    const Nanos t = mono_ns();
    if (drop_requested_.load(std::memory_order_relaxed) && drop_requested_.exchange(false)) {
      // abrupt, like a real network failure: no close frame, nothing cancelled
      throw std::runtime_error("connection dropped on purpose ('" + cfg_.drop_file + "' file found)");
    }
    if (t >= next_time_sync) {
      next_time_sync = t + cfg_.time_sync_interval_s * kSec;
      time_req_sent_ns_ = wall_ns();
      send(req_->time());
    }
  }
  if (ready()) {  // leave nothing working on the exchange
    send(req_->cancel_all(now_ms()));
    const Nanos until = mono_ns() + 2 * kSec;
    while (mono_ns() < until && !conn.outq.empty() && !conn.error) ioc.poll();
  }
  conn_ = nullptr;
}

// After the start-up cancelAll: on a reconnect, fetch the trades missed while
// down; otherwise go straight to the balance.
void BinanceWsGateway::after_cancel_all() {
  if (!had_session_) {
    request_balance();
    return;
  }
  const std::int64_t last = fills_.last_trade_id();
  TLOG_INFO("gateway: reconnected; fetching trades {}", last > 0 ? "after trade id " + std::to_string(last)
                                                                    : std::string("since the first session"));
  send(req_->my_trades(last > 0 ? last + 1 : 0, first_live_ms_, now_ms()));
  phase_ = Phase::Trades;
}

void BinanceWsGateway::request_balance() {
  if (had_session_ && !baseline_sent_) {
    // without a starting balance a later one proves nothing
    TLOG_WARN("gateway: no starting balance was recorded, so the position cannot be checked");
    go_live();
    return;
  }
  send(req_->account_status(now_ms()));
  phase_ = Phase::Balance;
}

void BinanceWsGateway::go_live() {
  phase_ = Phase::Live;
  cancel_all_pending_ = false;
  if (!had_session_) first_live_ms_ = now_ms();
  had_session_ = true;
  ready_.store(true, std::memory_order_release);
  TLOG_INFO("gateway: ready");
}

void BinanceWsGateway::handle_request(const OrderRequest& r) {
  if (!ready()) {
    switch (r.type) {
      case ReqType::New: emit_simple(ExecType::Rejected, r.id, "gateway not connected"); break;
      case ReqType::Replace:
        emit_simple(ExecType::Rejected, r.id, "gateway not connected");
        emit_simple(ExecType::CancelRejected, r.cancel_id, "gateway not connected");
        break;
      case ReqType::Cancel: emit_simple(ExecType::CancelRejected, r.id, "gateway not connected"); break;
      case ReqType::CancelAll: cancel_all_pending_ = true; break;
    }
    return;
  }
  const std::int64_t ts = now_ms();
  std::string msg;
  std::string id;
  switch (r.type) {
    case ReqType::New:
      msg = req_->place(r, ts);
      id = "n" + std::to_string(r.id);
      break;
    case ReqType::Cancel:
      msg = req_->cancel(r, ts);
      id = "c" + std::to_string(r.id);
      break;
    case ReqType::Replace:
      msg = req_->cancel_replace(r, ts);
      id = "r" + std::to_string(r.id) + "_" + std::to_string(r.cancel_id);
      break;
    case ReqType::CancelAll:
      msg = req_->cancel_all(ts);
      id = "x";
      break;
  }
  send(std::move(msg));
  const Tsc now = rdtsc();
  inflight_[id] = now;
  if (r.decided_tsc != 0) send_hist_.record(static_cast<std::uint64_t>(TscClock::to_ns(now - r.decided_tsc)));
}

void BinanceWsGateway::on_message(std::string_view text, Tsc recv_tsc) {
  if (!parser_.parse(text, msg_)) {
    TLOG_WARN("gateway: unparsed message ({}): {}", parser_.last_error(), text.substr(0, 300));
    return;
  }
  switch (msg_.kind) {
    case WsApiMessage::Kind::ExecutionReport:
      if (msg_.exec_type == "NEW" && msg_.report_valid) fills_.on_order(msg_.report.exch_order_id, msg_.report.id);
      // every trade on the account moves the "seen up to" mark, ours or not
      if (msg_.exec_type == "TRADE" && !fills_.on_trade(msg_.trade_id)) return;  // already recovered
      if (msg_.report_valid) {
        msg_.report.recv_tsc = recv_tsc;
        emit(msg_.report);
      }
      return;
    case WsApiMessage::Kind::OtherEvent: return;  // balance/account updates: not used
    case WsApiMessage::Kind::Invalid: return;
    case WsApiMessage::Kind::Response: break;
  }

  const std::string& id = msg_.id;
  if (auto it = inflight_.find(id); it != inflight_.end()) {
    rtt_hist_.record(static_cast<std::uint64_t>(TscClock::to_ns(recv_tsc - it->second)));
    inflight_.erase(it);
  }
  if (msg_.orders_10s_limit > 0 && msg_.orders_10s_count * 10 >= msg_.orders_10s_limit * 8) {
    TLOG_WARN("gateway: order rate {}/{} per 10s (Binance limit)", msg_.orders_10s_count, msg_.orders_10s_limit);
  }
  const bool ok = msg_.status == 200;

  if (id == "time") {
    if (ok && msg_.server_time_ms > 0) {
      const Nanos now = wall_ns();
      const std::int64_t mid_local_ms = (time_req_sent_ns_ + (now - time_req_sent_ns_) / 2) / 1'000'000;
      time_offset_ms_ = msg_.server_time_ms - mid_local_ms;
      TLOG_INFO("gateway: clock offset to Binance {} ms (round trip {} ms)", time_offset_ms_,
                (now - time_req_sent_ns_) / 1'000'000);
    }
    return;
  }
  if (id == "logon") {
    if (!ok) {
      TLOG_ERROR("gateway: session.logon failed: {} {}", msg_.error_code, msg_.error_msg);
      fatal_.store(true, std::memory_order_release);
      return;
    }
    req_->set_session_auth(true);
    TLOG_INFO("gateway: logged in (Ed25519 session)");
    send(req_->subscribe_user_data(now_ms()));
    return;
  }
  if (id == "sub") {
    if (!ok) {
      TLOG_ERROR("gateway: user data subscription failed: {} {}", msg_.error_code, msg_.error_msg);
      fatal_.store(true, std::memory_order_release);
      return;
    }
    TLOG_INFO("gateway: subscribed to execution reports; cancelling any open orders before going live");
    send(req_->cancel_all(now_ms()));
    phase_ = Phase::Cancelling;
    return;
  }
  if (id == "x") {
    // -2011 "Unknown order sent" just means there was nothing to cancel
    if (!ok && msg_.error_code != -2011) TLOG_WARN("gateway: cancelAll failed: {} {}", msg_.error_code, msg_.error_msg);
    if (phase_ == Phase::Cancelling) after_cancel_all();
    return;
  }
  if (id == "trades") {
    if (ok) {
      const std::size_t n = fills_.recover(msg_.trades, [&](const ExecReport& r) {
        TLOG_WARN("gateway: recovered fill missed while disconnected: {} {} @ {} (exchange order {})", to_string(r.side),
                  FixedStr(r.qty).view(), FixedStr(r.px).view(), r.exch_order_id);
        emit(r);
      });
      TLOG_INFO("gateway: {} fill(s) missed while disconnected", n);
      if (msg_.trades.size() >= 1000) TLOG_ERROR("gateway: 1000 trades returned, there may be more: position check will tell");
    } else {
      TLOG_ERROR("gateway: could not fetch missed trades: {} {}", msg_.error_code, msg_.error_msg);
    }
    request_balance();
    return;
  }
  if (id == "acct") {
    if (ok) {
      ExecReport r{};
      r.type = ExecType::Balance;
      r.qty = msg_.base_balance;  // an asset missing from the list has a zero balance
      r.recv_tsc = recv_tsc;
      emit(r);
      baseline_sent_ = true;
      TLOG_INFO("gateway: exchange balance {} {}", FixedStr(msg_.base_balance).view(), cfg_.base_asset);
    } else {
      TLOG_ERROR("gateway: could not read the account balance: {} {}", msg_.error_code, msg_.error_msg);
    }
    go_live();
    return;
  }
  if (ok || id.size() < 2) return;  // successes are confirmed by execution reports

  const std::string reason = std::to_string(msg_.error_code) + " " + msg_.error_msg;
  const char kind = id[0];
  if (kind == 'n') {
    emit_simple(ExecType::Rejected, std::stoull(id.substr(1)), reason);
  } else if (kind == 'c') {
    emit_simple(ExecType::CancelRejected, std::stoull(id.substr(1)), reason);
  } else if (kind == 'r') {
    const auto us = id.find('_');
    if (us != std::string::npos) {
      emit_simple(ExecType::Rejected, std::stoull(id.substr(1, us - 1)), reason);
      emit_simple(ExecType::CancelRejected, std::stoull(id.substr(us + 1)), reason);
    }
  }
}

}  // namespace trade
