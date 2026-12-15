#pragma once
// The trading engine: one thread, no locks, no allocation on the hot path.
//
//   market data -> order book -> strategy -> quote management -> risk -> gateway
//   exec reports -> OMS -> position/PnL -> risk (kill switch) -> requote
//
// Templated on the strategy and the gateway so every call is resolved at
// compile time. The same engine runs backtests (SimExchange, event-time
// clock), live paper trading (SimExchange, wall clock) and testnet trading
// (Binance gateway thread behind SPSC queues).

#include <algorithm>
#include <cstdio>
#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

#include "core/decimal.hpp"
#include "core/latency_histogram.hpp"
#include "core/log.hpp"
#include "core/tsc_clock.hpp"
#include "marketdata/md_events.hpp"
#include "marketdata/order_book.hpp"
#include "oms/order_manager.hpp"
#include "oms/order_messages.hpp"
#include "oms/position.hpp"
#include "risk/risk_manager.hpp"
#include "strategy/strategy.hpp"

namespace trade {

template <typename G>
concept Gateway = requires(G g, const OrderRequest& r, const MdEvent& e, const OrderBook& b, Nanos now) {
  g.send(r, now);
  g.on_market_data(e, b, now);
};

struct EngineConfig {
  Price tick_size{1'000'000};
  int requote_ticks{1};                       // move a quote only if the target moved this far
  Nanos min_requote_interval_ns{100'000'000};  // per side
  std::string kill_file{"KILL"};             // creating this file trips the kill switch ("" = off); the
                                             // app watches it on another thread (see watch_kill_flag)
  Nanos stats_interval_ns{10'000'000'000};
  Nanos pnl_sample_interval_ns{1'000'000'000};
  bool live{true};  // false in backtests: socket timestamps are not meaningful
};

// Markout horizons: how the mid moved after each fill. A maker fill's
// result splits into the spread earned at the fill (fill price vs mid) and
// the drift afterwards; consistently negative drift is adverse selection.
inline constexpr int kMarkouts = 3;
inline constexpr Nanos kMarkoutNs[kMarkouts] = {1'000'000'000, 5'000'000'000, 30'000'000'000};
inline constexpr const char* kMarkoutNames[kMarkouts] = {"1s", "5s", "30s"};

struct FillRecord {
  Nanos ts;
  OrderId id;
  Side side;
  Price px;
  Qty qty;
  Notional fee;
  Qty position_after;
  Notional pnl_after;
  Price mid{0};                    // mid when the fill was processed
  Price mid_after[kMarkouts]{};    // mid 1 s, 5 s and 30 s later (0: the run ended first)
};

struct PnlSample {
  Nanos ts;
  Price mid;
  Qty position;
  Notional realized;
  Notional unrealized;
  Notional fees;
  Notional total;
};

struct EngineStats {
  std::uint64_t md_events{0};
  std::uint64_t orders_sent{0};
  std::uint64_t replaces_sent{0};
  std::uint64_t cancels_sent{0};
  std::uint64_t fills{0};
  std::uint64_t rejects{0};
  std::uint64_t cancel_rejects{0};
  std::uint64_t risk_blocks{0};
  std::uint64_t book_resets{0};
  std::uint64_t recovered_fills{0};   // fills fetched after a reconnect
  std::uint64_t unknown_fills{0};     // fills for orders the OMS no longer knows
  std::uint64_t balance_checks{0};    // exchange balance matched the position
  std::uint64_t balance_mismatches{0};
};

template <Strategy S, Gateway G>
class Engine {
 public:
  Engine(const EngineConfig& cfg, S& strategy, G& gateway, RiskManager& risk)
      : cfg_(cfg), strat_(strategy), gw_(gateway), risk_(risk), book_(cfg.tick_size) {
    fills_.reserve(100'000);
    pnl_.reserve(200'000);
  }

  // ---- market data ------------------------------------------------------
  void on_md(const MdEvent& e, Nanos now) {
    const Tsc t0 = rdtsc();
    if (cfg_.live) md_hop_.record(static_cast<std::uint64_t>(TscClock::to_ns(t0 - e.publish_tsc)));
    trigger_tsc_ = cfg_.live ? e.recv_tsc : t0;
    entry_tsc_ = t0;
    ++stats_.md_events;

    bool requote_now = false;
    switch (e.type) {
      case MdType::BookSnapshot:
        if (e.flags & kFirstChunk) book_.clear();
        [[fallthrough]];
      case MdType::BookDelta:
        for (std::uint16_t i = 0; i < e.n_levels; ++i) book_.apply(e.levels[i]);
        if (e.flags & kLastChunk) {
          book_.set_last_update_id(e.last_id);
          if (e.type == MdType::BookSnapshot) {
            book_.set_valid(true);
            TLOG_INFO("engine: book valid at update id {} (bid {} / ask {})", e.last_id,
                      FixedStr(book_.best_bid()).view(), FixedStr(book_.best_ask()).view());
          }
          requote_now = true;
        }
        break;
      case MdType::BookReset:
        if (book_.valid()) {
          ++stats_.book_resets;
          TLOG_WARN("engine: book reset, pulling quotes until resynced");
        }
        book_.set_valid(false);
        tob_valid_ = false;
        requote_now = true;  // with an invalid book this cancels our quotes
        break;
      case MdType::TopOfBook:
        tob_ = e.tob;
        tob_id_ = e.last_id;
        tob_valid_ = true;
        requote_now = true;
        break;
      case MdType::Trade:
        strat_.on_trade(e.trade);
        break;
      case MdType::None: break;
    }
    gw_.on_market_data(e, book_, now);
    if (requote_now) requote(now);
    update_markouts(now);  // after the order went out: not on the tick-to-order path
  }

  // ---- execution reports ------------------------------------------------
  void on_exec(const ExecReport& r, Nanos now) {
    const Tsc t0 = rdtsc();
    trigger_tsc_ = cfg_.live && r.recv_tsc != 0 ? r.recv_tsc : t0;
    entry_tsc_ = t0;

    if (r.type == ExecType::GatewayDown) {
      kill(std::string("order gateway down: ") + r.reason, now);
      return;
    }
    if (r.type == ExecType::Balance) {
      check_balance(r.qty, now);
      return;
    }
    Order* o = oms_.find(r.id);
    if (o == nullptr) {
      // A fill must never be lost, even for an order the OMS has finished with
      // or never heard back about (e.g. one recovered after a reconnect).
      if (r.type == ExecType::Fill) {
        ++stats_.unknown_fills;
        TLOG_WARN("fill for unknown order {} (exchange order {}): applying it to the position", r.id, r.exch_order_id);
        apply_fill(r.side, r.id, r, now);
      }
      return;
    }
    const Side side = o->side;
    const OrderId id = o->id;

    switch (r.type) {
      case ExecType::Ack: oms_.on_ack(*o, r.exch_order_id); break;
      case ExecType::Fill:
        oms_.on_fill(*o, r.qty);
        apply_fill(side, id, r, now);
        break;
      case ExecType::Canceled: oms_.on_canceled(*o); break;
      case ExecType::Rejected:
        ++stats_.rejects;
        TLOG_WARN("order {} rejected: {}", id, std::string_view(r.reason));
        oms_.on_rejected(*o);
        break;
      case ExecType::CancelRejected:
        ++stats_.cancel_rejects;
        oms_.on_cancel_rejected(*o);
        break;
      case ExecType::GatewayDown:
      case ExecType::Balance: break;
    }
    if (oms_.find(id) == nullptr && working_[idx(side)] == id) working_[idx(side)] = 0;
    requote(now);
  }

  // ---- timers -----------------------------------------------------------
  // Call regularly (every loop iteration is fine; it is cheap when idle).
  void on_timer(Nanos now) {
    // No file system calls here: under WSL a stat on /mnt/d takes 0.5-11 ms.
    // Another thread watches the kill file and raises this flag.
    if (kill_flag_ != nullptr && !kill_sent_ && kill_flag_->load(std::memory_order_relaxed)) {
      kill("kill file '" + cfg_.kill_file + "' found", now);
    }
    if (now >= next_pnl_ns_) {
      if (next_pnl_ns_ != 0) sample_pnl(now);
      next_pnl_ns_ = now + cfg_.pnl_sample_interval_ns;
    }
    if (now >= next_stats_ns_) {
      if (next_stats_ns_ != 0) log_stats();
      next_stats_ns_ = now + cfg_.stats_interval_ns;
    }
  }

  // Compares the exchange's base-asset balance with what the fills imply.
  // The first report sets the baseline (balance before this run's fills);
  // after that, balance must equal baseline + position - fees paid in base.
  void check_balance(Qty balance, Nanos now) {
    if (!have_baseline_) {
      baseline_ = balance - pos_.qty() + base_fees_;
      have_baseline_ = true;
      TLOG_INFO("engine: exchange balance {} at start; position will be checked against it", FixedStr(balance).view());
      return;
    }
    const Qty expected = baseline_ + pos_.qty() - base_fees_;
    if (balance == expected) {
      ++stats_.balance_checks;
      TLOG_INFO("engine: position confirmed by the exchange balance ({} = start {} + position {} - base fees {})",
                FixedStr(balance).view(), FixedStr(baseline_).view(), FixedStr(pos_.qty()).view(),
                FixedStr(base_fees_).view());
      return;
    }
    ++stats_.balance_mismatches;
    TLOG_ERROR("engine: POSITION MISMATCH: exchange balance {} but fills imply {} (difference {})",
               FixedStr(balance).view(), FixedStr(expected).view(), FixedStr(balance - expected).view());
    kill("position does not match the exchange balance", now);
  }

  // Trips the kill switch: no new orders, cancel everything on the exchange.
  void kill(const std::string& reason, Nanos now) {
    if (!risk_.killed()) risk_.kill(reason);
    if (kill_sent_) return;
    kill_sent_ = true;
    TLOG_ERROR("KILL SWITCH: {} -> cancelling all orders, no new orders", reason);
    OrderRequest req{};
    req.type = ReqType::CancelAll;
    req.decided_tsc = rdtsc();
    req.sent_ns = now;
    gw_.send(req, now);
    oms_.for_each_live([&](Order& o) { oms_.request_cancel(o); });
  }

  bool have_baseline() const noexcept { return have_baseline_; }

  // A flag set by another thread when the kill file appears.
  void watch_kill_flag(const std::atomic<bool>* flag) noexcept { kill_flag_ = flag; }

  // ---- reporting --------------------------------------------------------
  Price mark() const noexcept {
    const MarketView mv = view(0);
    return mv.valid ? mv.mid() : last_mark_;
  }

  std::string summary() const {
    const Price m = mark();
    char b[512];
    std::snprintf(b, sizeof b,
                  "position %s | realized %s | unrealized %s | fees %s | total PnL %s | fills %llu, volume %s, "
                  "orders %llu (+%llu replaces, %llu cancels), rejects %llu, risk blocks %llu, book resets %llu",
                  std::string(FixedStr(pos_.qty()).view()).c_str(), std::string(FixedStr(pos_.realized()).view()).c_str(),
                  std::string(FixedStr(pos_.unrealized(m)).view()).c_str(), std::string(FixedStr(pos_.fees()).view()).c_str(),
                  std::string(FixedStr(pos_.total_pnl(m)).view()).c_str(), static_cast<unsigned long long>(stats_.fills),
                  std::string(FixedStr(pos_.volume()).view()).c_str(), static_cast<unsigned long long>(stats_.orders_sent),
                  static_cast<unsigned long long>(stats_.replaces_sent), static_cast<unsigned long long>(stats_.cancels_sent),
                  static_cast<unsigned long long>(stats_.rejects), static_cast<unsigned long long>(stats_.risk_blocks),
                  static_cast<unsigned long long>(stats_.book_resets));
    return b;
  }

  // Average edge per fill in basis points of the fill price, volume weighted:
  // spread earned at the fill, then mid drift after 1 s / 5 s / 30 s
  // (negative = the market moved against the fill), and the fee.
  std::string markout_summary() const {
    if (fills_.empty()) return "no fills";
    double w = 0, spread = 0, fee = 0, drift[kMarkouts]{}, wd[kMarkouts]{};
    for (const auto& x : fills_) {
      if (x.mid == 0 || x.px == 0) continue;
      const double s = x.side == Side::Buy ? 1.0 : -1.0, q = static_cast<double>(x.qty);
      const double px = static_cast<double>(x.px), mid = static_cast<double>(x.mid);
      w += q;
      spread += q * s * (mid - px) / px * 1e4;
      fee += static_cast<double>(x.fee) / (px * q / static_cast<double>(kScale)) * 1e4 * q;
      for (int h = 0; h < kMarkouts; ++h) {
        if (x.mid_after[h] == 0) continue;
        drift[h] += q * s * (static_cast<double>(x.mid_after[h]) - mid) / px * 1e4;
        wd[h] += q;
      }
    }
    if (w == 0) return "no fills with a mid";
    char b[256];
    int n = std::snprintf(b, sizeof b, "bps per fill: spread %+.2f | drift", spread / w);
    for (int h = 0; h < kMarkouts; ++h)
      n += std::snprintf(b + n, sizeof b - static_cast<std::size_t>(n), " %s %+.2f", kMarkoutNames[h],
                         wd[h] > 0 ? drift[h] / wd[h] : 0.0);
    std::snprintf(b + n, sizeof b - static_cast<std::size_t>(n), " | fee %.2f", fee / w);
    return b;
  }

  // Writes fills.csv and pnl.csv into `dir`.
  void write_reports(const std::string& dir) const {
    std::filesystem::create_directories(dir);
    if (FILE* f = std::fopen((dir + "/fills.csv").c_str(), "w")) {
      std::fprintf(f, "ts_ns,order_id,side,price,qty,fee,position_after,pnl_after,mid,mid_1s,mid_5s,mid_30s\n");
      for (const auto& x : fills_) {
        std::fprintf(f, "%lld,%llu,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n", static_cast<long long>(x.ts),
                     static_cast<unsigned long long>(x.id), to_string(x.side), fx(x.px).c_str(), fx(x.qty).c_str(),
                     fx(x.fee).c_str(), fx(x.position_after).c_str(), fx(x.pnl_after).c_str(), fx(x.mid).c_str(),
                     fx(x.mid_after[0]).c_str(), fx(x.mid_after[1]).c_str(), fx(x.mid_after[2]).c_str());
      }
      std::fclose(f);
    }
    if (FILE* f = std::fopen((dir + "/pnl.csv").c_str(), "w")) {
      std::fprintf(f, "ts_ns,mid,position,realized,unrealized,fees,total\n");
      for (const auto& x : pnl_) {
        std::fprintf(f, "%lld,%s,%s,%s,%s,%s,%s\n", static_cast<long long>(x.ts), fx(x.mid).c_str(),
                     fx(x.position).c_str(), fx(x.realized).c_str(), fx(x.unrealized).c_str(), fx(x.fees).c_str(),
                     fx(x.total).c_str());
      }
      std::fclose(f);
    }
  }

  const OrderBook& book() const noexcept { return book_; }
  const Position& position() const noexcept { return pos_; }
  const EngineStats& stats() const noexcept { return stats_; }
  OrderManager<>& oms() noexcept { return oms_; }
  const std::vector<FillRecord>& fills() const noexcept { return fills_; }
  const LatencyHistogram& tick_to_order() const noexcept { return tick_to_order_; }
  const LatencyHistogram& engine_latency() const noexcept { return engine_; }
  const LatencyHistogram& md_hop() const noexcept { return md_hop_; }

 private:
  static constexpr std::size_t idx(Side s) noexcept { return s == Side::Buy ? 0 : 1; }
  static std::string fx(std::int64_t v) { return std::string(FixedStr(v).view()); }

  MarketView view(Nanos now) const noexcept {
    MarketView mv{};
    mv.now = now;
    if (!book_.valid()) return mv;
    // bookTicker shares the depth stream's update-id sequence, so the newer one wins
    if (tob_valid_ && tob_id_ > book_.last_update_id() && tob_.bid_px < tob_.ask_px) {
      mv.bid = tob_.bid_px;
      mv.bid_qty = tob_.bid_qty;
      mv.ask = tob_.ask_px;
      mv.ask_qty = tob_.ask_qty;
    } else {
      mv.bid = book_.best_bid();
      mv.bid_qty = book_.best_bid_qty();
      mv.ask = book_.best_ask();
      mv.ask_qty = book_.best_ask_qty();
    }
    mv.valid = mv.bid > 0 && mv.ask > 0 && mv.bid < mv.ask;
    return mv;
  }

  void requote(Nanos now) {
    const MarketView mv = view(now);
    if (mv.valid) last_mark_ = mv.mid();
    Quotes q{};
    if (mv.valid && !risk_.killed()) q = strat_.quotes(mv, book_, pos_.qty());
    manage_side(Side::Buy, q.bid, mv, now);
    manage_side(Side::Sell, q.ask, mv, now);
  }

  void manage_side(Side side, const QuoteTarget& target, const MarketView& mv, Nanos now) {
    OrderId& slot = working_[idx(side)];
    Order* o = oms_.find(slot);
    if (o == nullptr) slot = 0;

    if (o != nullptr) {
      // wait for the exchange to answer before touching this side again
      if (o->status == OrdStatus::PendingNew || o->status == OrdStatus::PendingCancel) return;
      if (!target.active) {
        send_cancel(*o, now);
        return;
      }
      const Price diff = o->px > target.px ? o->px - target.px : target.px - o->px;
      if (diff < static_cast<Price>(cfg_.requote_ticks) * cfg_.tick_size) return;  // keep queue position
      if (now - last_change_[idx(side)] < cfg_.min_requote_interval_ns) return;
      send_replace(*o, target, mv, now);
      return;
    }
    if (!target.active || risk_.killed()) return;
    if (now - last_change_[idx(side)] < cfg_.min_requote_interval_ns) return;
    send_new(side, target, mv, now);
  }

  void send_new(Side side, const QuoteTarget& t, const MarketView& mv, Nanos now) {
    const RiskCheck rc = risk_.check_new(side, t.px, t.qty, pos_.qty(), oms_.open_qty(side),
                                         static_cast<int>(oms_.live_count()), mv.mid(), now);
    last_change_[idx(side)] = now;
    if (rc != RiskCheck::Ok) return blocked(rc, side);
    Order* o = oms_.create(side, t.px, t.qty, now);
    if (o == nullptr) return blocked(RiskCheck::OpenOrders, side);
    OrderRequest req{};
    req.type = ReqType::New;
    req.side = side;
    req.id = o->id;
    req.px = t.px;
    req.qty = t.qty;
    dispatch(req, now);
    working_[idx(side)] = o->id;
    ++stats_.orders_sent;
  }

  void send_replace(Order& old, const QuoteTarget& t, const MarketView& mv, Nanos now) {
    const Side side = old.side;
    // the old order goes away, so do not count it against the new one
    const RiskCheck rc = risk_.check_new(side, t.px, t.qty, pos_.qty(), oms_.open_qty(side) - old.leaves(),
                                         static_cast<int>(oms_.live_count()) - 1, mv.mid(), now);
    last_change_[idx(side)] = now;
    if (rc != RiskCheck::Ok) {
      blocked(rc, side);
      if (rc != RiskCheck::RateLimit) send_cancel(old, now);  // stale quote is worse than none
      return;
    }
    const OrderId old_id = old.id;
    if (!oms_.request_cancel(old)) return;
    Order* o = oms_.create(side, t.px, t.qty, now);
    if (o == nullptr) return blocked(RiskCheck::OpenOrders, side);
    OrderRequest req{};
    req.type = ReqType::Replace;
    req.side = side;
    req.id = o->id;
    req.cancel_id = old_id;
    req.px = t.px;
    req.qty = t.qty;
    dispatch(req, now);
    working_[idx(side)] = o->id;
    ++stats_.replaces_sent;
  }

  void send_cancel(Order& o, Nanos now) {
    if (!oms_.request_cancel(o)) return;
    OrderRequest req{};
    req.type = ReqType::Cancel;
    req.side = o.side;
    req.id = o.id;
    req.px = o.px;
    dispatch(req, now);
    last_change_[idx(o.side)] = now;
    ++stats_.cancels_sent;
  }

  void dispatch(OrderRequest& req, Nanos now) {
    req.decided_tsc = rdtsc();
    req.sent_ns = now;
    if (req.type != ReqType::Cancel) risk_.record_order(now);
    gw_.send(req, now);
    const Tsc t1 = rdtsc();
    tick_to_order_.record(static_cast<std::uint64_t>(TscClock::to_ns(t1 - trigger_tsc_)));
    engine_.record(static_cast<std::uint64_t>(TscClock::to_ns(t1 - entry_tsc_)));
  }

  void blocked(RiskCheck rc, Side side) {
    ++stats_.risk_blocks;
    if (rc != last_block_[idx(side)]) {  // log changes only, not every repeat
      TLOG_WARN("risk: {} order blocked: {}", to_string(side), to_string(rc));
      last_block_[idx(side)] = rc;
    }
  }

  void sample_pnl(Nanos now) {
    const Price m = mark();
    if (m == 0) return;
    pnl_.push_back(PnlSample{now, m, pos_.qty(), pos_.realized(), pos_.unrealized(m), pos_.fees(), pos_.total_pnl(m)});
    if (risk_.on_pnl(pos_.total_pnl(m))) kill(risk_.kill_reason(), now);
  }

  void log_stats() {
    TLOG_INFO("engine: {}", summary());
    if (tick_to_order_window_count_ != tick_to_order_.count()) {
      TLOG_INFO("engine latency: tick-to-order {} | engine {}{}", tick_to_order_.summary(), engine_.summary(),
                cfg_.live ? " | md->engine hop " + md_hop_.summary() : std::string());
      tick_to_order_window_count_ = tick_to_order_.count();
    }
  }

  // Resolves markouts whose horizon has passed. Fills are in time order, so
  // each horizon keeps a cursor to its first unresolved fill: O(1) per event.
  void update_markouts(Nanos now) noexcept {
    for (int h = 0; h < kMarkouts; ++h) {
      std::size_t& i = markout_next_[h];
      if (i >= fills_.size() || fills_[i].ts + kMarkoutNs[h] > now) continue;
      const Price m = mark();
      while (i < fills_.size() && fills_[i].ts + kMarkoutNs[h] <= now) fills_[i++].mid_after[h] = m;
    }
  }

  void apply_fill(Side side, OrderId id, const ExecReport& r, Nanos now) {
    pos_.on_fill(side, r.px, r.qty, r.fee);
    base_fees_ += r.fee_base;
    strat_.on_fill(side, r.px, r.qty);
    ++stats_.fills;
    if (r.recovered) ++stats_.recovered_fills;
    const Notional pnl = pos_.total_pnl(mark());
    fills_.push_back(FillRecord{now, id, side, r.px, r.qty, r.fee, pos_.qty(), pnl, mark(), {}});
    TLOG_INFO("fill{}: {} {} @ {} fee {} | pos {} pnl {}", r.recovered ? " (recovered)" : "", to_string(side),
              FixedStr(r.qty).view(), FixedStr(r.px).view(), FixedStr(r.fee).view(), FixedStr(pos_.qty()).view(),
              FixedStr(pnl).view());
    if (risk_.on_pnl(pnl)) kill(risk_.kill_reason(), now);
  }

  EngineConfig cfg_;
  S& strat_;
  G& gw_;
  RiskManager& risk_;

  OrderBook book_;
  TopOfBook tob_{};
  UpdateId tob_id_{0};
  bool tob_valid_{false};
  OrderManager<> oms_;
  Position pos_;
  OrderId working_[2]{0, 0};
  Nanos last_change_[2]{INT64_MIN / 2, INT64_MIN / 2};
  RiskCheck last_block_[2]{RiskCheck::Ok, RiskCheck::Ok};
  Price last_mark_{0};
  std::size_t markout_next_[kMarkouts]{};
  bool kill_sent_{false};
  bool have_baseline_{false};
  const std::atomic<bool>* kill_flag_{nullptr};
  Qty baseline_{0};   // exchange base-asset balance before this run's fills
  Qty base_fees_{0};  // fees paid in the base asset so far

  Nanos next_pnl_ns_{0};
  Nanos next_stats_ns_{0};
  Tsc trigger_tsc_{0};
  Tsc entry_tsc_{0};

  EngineStats stats_;
  std::vector<FillRecord> fills_;
  std::vector<PnlSample> pnl_;
  LatencyHistogram tick_to_order_;  // socket read (live) or event start (backtest) -> order handed to gateway
  LatencyHistogram engine_;         // engine entry -> order handed to gateway
  LatencyHistogram md_hop_;         // md thread publish -> engine dequeue
  std::uint64_t tick_to_order_window_count_{0};
};

}  // namespace trade
