#pragma once
// Binance Spot order gateway over the WebSocket API. Runs on its own thread:
// pops OrderRequests from the engine's queue, signs/serializes them, writes
// them to one persistent TLS WebSocket, and turns responses and
// executionReport events back into ExecReports for the engine.
//
// Connection sequence: connect -> time sync -> session.logon (Ed25519) ->
// userDataStream.subscribe -> openOrders.cancelAll (start clean) ->
// [after a reconnect: myTrades, to recover fills missed while down] ->
// account.status (base-asset balance, which the engine checks its position
// against) -> ready.
// If the connection drops, the engine is told (GatewayDown) and trips its
// kill switch; on reconnect the gateway cancels all open orders again, replays
// the fills it missed, and reports the balance so the engine can confirm its
// position matches the exchange.

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>

#include "core/latency_histogram.hpp"
#include "core/thread_utils.hpp"
#include "gateway/binance_ws_api.hpp"
#include "gateway/fill_tracker.hpp"
#include "gateway/signer.hpp"
#include "marketdata/md_events.hpp"
#include "marketdata/order_book.hpp"
#include "oms/order_messages.hpp"

namespace trade {

struct BinanceGatewayConfig {
  std::string symbol{"BTCUSDT"};
  std::string base_asset{"BTC"};
  std::string quote_asset{"USDT"};
  std::string host{"ws-api.testnet.binance.vision"};
  std::string port{"443"};
  std::string target{"/ws-api/v3"};
  int recv_window_ms{5000};
  std::string api_key;
  std::string ed25519_key_path;  // preferred
  std::string hmac_secret;       // fallback
  bool busy_poll{true};
  int time_sync_interval_s{300};
  int idle_timeout_s{60};
  std::string drop_file{"DROP_GATEWAY"};  // test hook: if this file appears, drop the connection once
                                          // (the app watches it and calls request_drop)
};

class BinanceWsGateway {
 public:
  BinanceWsGateway(BinanceGatewayConfig cfg, OrderQueue& requests, ExecQueue& reports);
  ~BinanceWsGateway();

  // Loads credentials. Returns false (with a message) if they are missing or unreadable.
  bool init(std::string* error);

  // Blocks until `stop`. Call on the gateway thread.
  void run(const std::atomic<bool>& stop);

  bool ready() const noexcept { return ready_.load(std::memory_order_acquire); }
  // Test hook, callable from any thread: drop the connection abruptly, once.
  void request_drop() noexcept { drop_requested_.store(true, std::memory_order_release); }
  bool fatal() const noexcept { return fatal_.load(std::memory_order_acquire); }
  const LatencyHistogram& send_latency() const noexcept { return send_hist_; }  // engine decision -> write issued
  const LatencyHistogram& ack_rtt() const noexcept { return rtt_hist_; }       // write -> response, ns

 private:
  struct Conn;

  void session(const std::atomic<bool>& stop, bool& connected);
  void on_message(std::string_view text, Tsc recv_tsc);
  void handle_request(const OrderRequest& r);
  void send(std::string msg);
  void emit(const ExecReport& r);
  void emit_simple(ExecType type, OrderId id, std::string_view reason);
  std::int64_t now_ms() const noexcept;
  void after_cancel_all();
  void request_balance();
  void go_live();

  BinanceGatewayConfig cfg_;
  OrderQueue& requests_;
  ExecQueue& reports_;
  std::unique_ptr<Signer> signer_;
  std::unique_ptr<WsApiRequests> req_;
  WsApiParser parser_;
  WsApiMessage msg_;
  Conn* conn_{nullptr};

  std::atomic<bool> ready_{false};
  std::atomic<bool> fatal_{false};
  std::atomic<bool> drop_requested_{false};
  const std::atomic<bool>* stop_{nullptr};
  bool cancel_all_pending_{false};

  // start-up / reconnect sequence
  enum class Phase { Connecting, Cancelling, Trades, Balance, Live };
  Phase phase_{Phase::Connecting};
  bool had_session_{false};     // a session has been live before: this is a reconnect
  bool baseline_sent_{false};   // the engine got a starting balance to compare against
  std::int64_t first_live_ms_{0};
  FillTracker fills_;
  std::int64_t time_offset_ms_{0};
  Nanos time_req_sent_ns_{0};
  std::unordered_map<std::string, Tsc> inflight_;  // request id -> write tsc
  LatencyHistogram send_hist_;
  LatencyHistogram rtt_hist_;
};

// Engine-side handle: satisfies the engine's Gateway concept by forwarding
// requests to the gateway thread and draining its reports.
class GatewayHandle {
 public:
  GatewayHandle(OrderQueue& requests, ExecQueue& reports) : requests_(requests), reports_(reports) {}

  void send(const OrderRequest& r, Nanos) noexcept {
    while (!requests_.try_push(r)) cpu_relax();  // queue is sized far above any burst we send
  }
  void on_market_data(const MdEvent&, const OrderBook&, Nanos) noexcept {}

  template <typename F>
  void poll(Nanos, const OrderBook&, F&& f) {
    while (const ExecReport* r = reports_.front()) {
      f(*r);
      reports_.pop();
    }
  }

 private:
  OrderQueue& requests_;
  ExecQueue& reports_;
};

}  // namespace trade
