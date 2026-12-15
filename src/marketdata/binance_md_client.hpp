#pragma once
// Binance Spot market-data client. Runs on the market-data thread:
// WebSocket frames -> simdjson parse -> BookSync -> MdEvents pushed to the
// engine queue and/or the recorder queue. Reconnects with backoff, fetches
// REST snapshots when the book needs (re)syncing, and periodically verifies
// the streamed book against an independent REST snapshot.

#include <atomic>
#include <cstdint>
#include <string>

#include "core/latency_histogram.hpp"
#include "marketdata/binance_parse.hpp"
#include "marketdata/book_sync.hpp"
#include "marketdata/md_events.hpp"

namespace trade {

struct MdConfig {
  std::string symbol{"BTCUSDT"};
  Price tick_size{1'000'000};  // 0.01
  std::string ws_host{"stream.binance.com"};
  std::string ws_port{"9443"};
  std::string rest_host{"api.binance.com"};
  std::string rest_port{"443"};
  int depth_interval_ms{100};
  int snapshot_limit{1000};
  bool verify_book{true};
  int verify_interval_s{60};
  int verify_depth{20};
  bool busy_poll{true};  // spin on the socket instead of sleeping in epoll
  int idle_timeout_s{30};
  int stats_interval_s{10};
};

struct MdCounters {
  std::atomic<std::uint64_t> frames{0};
  std::atomic<std::uint64_t> parse_errors{0};
  std::atomic<std::uint64_t> gaps{0};
  std::atomic<std::uint64_t> snapshots{0};
  std::atomic<std::uint64_t> verify_match{0};
  std::atomic<std::uint64_t> verify_mismatch{0};
  std::atomic<std::uint64_t> verify_abandoned{0};
  std::atomic<std::uint64_t> queue_stalls{0};
  std::atomic<std::uint64_t> reconnects{0};
};

class BinanceMdClient {
 public:
  // Either queue may be null. Queues are single-producer: only this client
  // may push to them.
  BinanceMdClient(MdConfig cfg, MdQueue* engine_q, MdQueue* recorder_q);

  // Blocks until `stop` becomes true. Call on the market-data thread.
  void run(const std::atomic<bool>& stop);

  const MdCounters& counters() const noexcept { return counters_; }
  const LatencyHistogram& parse_latency() const noexcept { return parse_hist_; }

 private:
  void session(const std::atomic<bool>& stop, bool& had_data);
  void on_frame(std::string_view frame, Tsc recv_tsc);
  void fetch_snapshot();
  void run_verification();
  void publish(const MdEvent& ev);
  void publish_reset();
  void log_stats();

  MdConfig cfg_;
  MdQueue* engine_q_;
  MdQueue* recorder_q_;
  const std::atomic<bool>* stop_{nullptr};

  BinanceParser parser_;
  BookSync sync_;
  BookVerifier verifier_;
  DepthDiff diff_;
  DepthSnapshot snap_;
  DepthSnapshot verify_snap_;
  BookTickerMsg tob_;
  TradeMsg trade_;

  bool need_snapshot_{false};
  Nanos next_snapshot_ns_{0};
  Nanos next_verify_ns_{0};
  Nanos next_stats_ns_{0};
  MdCounters counters_;
  LatencyHistogram parse_hist_;  // frame received -> events published, ns
  LatencyHistogram parse_window_;
};

}  // namespace trade
