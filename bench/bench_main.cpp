// Micro-benchmarks for every stage of the hot path, plus a cross-thread
// queue round trip. Run: trade_bench --benchmark_min_time=0.5s
#include <benchmark/benchmark.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#include "core/decimal.hpp"
#include "core/spsc_queue.hpp"
#include "core/thread_utils.hpp"
#include "core/tsc_clock.hpp"
#include "engine/engine.hpp"
#include "gateway/sim_exchange.hpp"
#include "marketdata/binance_parse.hpp"
#include "marketdata/order_book.hpp"
#include "strategy/market_maker.hpp"

using namespace trade;

namespace {

const char* kDepthFrame =
    R"({"stream":"btcusdt@depth@100ms","data":{"e":"depthUpdate","E":1700000000123,"s":"BTCUSDT","U":157,"u":160,)"
    R"("b":[["43000.01000000","0.50000000"],["42999.50000000","1.20000000"],["42998.00000000","0.00000000"],)"
    R"(["42990.10000000","3.00000000"],["42950.00000000","0.75000000"]],)"
    R"("a":[["43000.02000000","1.25000000"],["43001.00000000","0.00000000"],["43005.55000000","2.10000000"]]}})";

const char* kTobFrame =
    R"({"stream":"btcusdt@bookTicker","data":{"u":400900217,"s":"BTCUSDT","b":"43000.01000000",)"
    R"("B":"3.21000000","a":"43000.02000000","A":"0.66000000"}})";

void BM_ParseDecimal(benchmark::State& s) {
  static const std::string inputs[4] = {"43123.45000000", "0.00012000", "43000.01000000", "1.25000000"};
  std::int64_t v = 0;
  std::size_t i = 0;
  for (auto _ : s) {
    std::string_view in = inputs[i++ & 3];
    benchmark::DoNotOptimize(in);
    benchmark::DoNotOptimize(parse_fixed(in, v));
    benchmark::DoNotOptimize(v);
  }
}
BENCHMARK(BM_ParseDecimal);

void BM_ParseBookTicker(benchmark::State& s) {
  BinanceParser p;
  DepthDiff d;
  BookTickerMsg t;
  TradeMsg tr;
  for (auto _ : s) benchmark::DoNotOptimize(p.parse_frame(kTobFrame, d, t, tr));
}
BENCHMARK(BM_ParseBookTicker);

void BM_ParseDepthDiff8Levels(benchmark::State& s) {
  BinanceParser p;
  DepthDiff d;
  BookTickerMsg t;
  TradeMsg tr;
  d.bids.reserve(64);
  d.asks.reserve(64);
  for (auto _ : s) benchmark::DoNotOptimize(p.parse_frame(kDepthFrame, d, t, tr));
}
BENCHMARK(BM_ParseDepthDiff8Levels);

void BM_BookUpdateNearTop(benchmark::State& s) {
  OrderBook b(1'000'000);
  for (int i = 0; i < 1000; ++i) {
    b.apply(Side::Buy, 4'300'000'000'000 - i * 1'000'000, 100'000);
    b.apply(Side::Sell, 4'300'001'000'000 + i * 1'000'000, 100'000);
  }
  std::int64_t q = 1;
  for (auto _ : s) {
    b.apply(Side::Buy, 4'300'000'000'000 - (q % 5) * 1'000'000, 100'000 + q);
    ++q;
    benchmark::DoNotOptimize(b.best_bid());
  }
}
BENCHMARK(BM_BookUpdateNearTop);

void BM_BookInsertDeleteDeep(benchmark::State& s) {
  OrderBook b(1'000'000);
  for (int i = 0; i < 1000; ++i) b.apply(Side::Buy, 4'300'000'000'000 - i * 2'000'000, 100'000);  // every 2nd tick
  const Price deep = 4'300'000'000'000 - 1801 * 1'000'000;  // empty tick between two deep levels
  for (auto _ : s) {
    b.apply(Side::Buy, deep, 1);
    b.apply(Side::Buy, deep, 0);
  }
}
BENCHMARK(BM_BookInsertDeleteDeep);

void BM_SpscPushPopSameThread(benchmark::State& s) {
  auto q = std::make_unique<SpscQueue<MdEvent, 1024>>();
  MdEvent e{};
  e.type = MdType::TopOfBook;
  for (auto _ : s) {
    q->try_push(e);
    benchmark::DoNotOptimize(q->front());
    q->pop();
  }
}
BENCHMARK(BM_SpscPushPopSameThread);

// One message to another core and one back: two cache-line handoffs.
void BM_SpscCrossThreadRoundTrip(benchmark::State& s) {
  auto ping = std::make_unique<SpscQueue<std::uint64_t, 1024>>();
  auto pong = std::make_unique<SpscQueue<std::uint64_t, 1024>>();
  std::atomic<bool> stop{false};
  std::thread echo([&] {
    pin_current_thread(4);
    std::uint64_t v;
    while (!stop.load(std::memory_order_relaxed)) {
      if (ping->try_pop(v))
        while (!pong->try_push(v)) cpu_relax();
    }
  });
  pin_current_thread(3);
  std::uint64_t i = 0, v = 0;
  for (auto _ : s) {
    while (!ping->try_push(i)) cpu_relax();
    while (!pong->try_pop(v)) cpu_relax();
    ++i;
  }
  stop = true;
  echo.join();
  pin_current_thread(-1);
}
BENCHMARK(BM_SpscCrossThreadRoundTrip)->UseRealTime();

void BM_MarketMakerQuotes(benchmark::State& s) {
  MarketMakerParams p;
  MarketMaker mm(p);
  OrderBook b(1'000'000);
  MarketView mv{true, 4'300'001'000'000, 300'000'000, 4'300'002'000'000, 66'000'000, 0};
  std::int64_t i = 0;
  for (auto _ : s) {
    mv.bid = 4'300'001'000'000 + (i & 7) * 1'000'000;
    mv.ask = mv.bid + 1'000'000;
    benchmark::DoNotOptimize(mm.quotes(mv, b, 0));
    ++i;
  }
}
BENCHMARK(BM_MarketMakerQuotes);

// Full in-process tick-to-order: a top-of-book update that moves the market
// by a tick goes through book view -> strategy -> quote manager -> risk ->
// OMS -> gateway hand-off (a replace on each side).
struct NullGateway {
  std::uint64_t sent{0};
  void send(const OrderRequest&, Nanos) noexcept { ++sent; }
  void on_market_data(const MdEvent&, const OrderBook&, Nanos) noexcept {}
};

void BM_TickToOrder(benchmark::State& s) {
  TscClock::calibrate(10);
  MarketMakerParams mp;
  mp.tick_size = 1'000'000;
  mp.min_half_spread_ticks = 1;
  mp.vol_mult = 0;
  RiskLimits lim;
  lim.max_order_qty = kScale;
  lim.max_position = 10 * kScale;
  lim.max_order_notional = 1'000'000 * kScale;
  lim.max_open_orders = 1000;
  lim.max_orders_per_window = 1024;
  lim.window_ns = 1;  // effectively no rate limit for the benchmark
  EngineConfig ec;
  ec.tick_size = 1'000'000;
  ec.requote_ticks = 1;
  ec.min_requote_interval_ns = 0;
  ec.kill_file.clear();
  ec.live = false;
  MarketMaker mm(mp);
  NullGateway gw;
  RiskManager risk(lim);
  Engine<MarketMaker, NullGateway> eng(ec, mm, gw, risk);

  MdEvent snap{};
  snap.type = MdType::BookSnapshot;
  snap.flags = kFirstChunk | kLastChunk;
  snap.n_levels = 2;
  snap.levels[0] = LevelUpdate{4'300'000'000'000, kScale, Side::Buy, {}};
  snap.levels[1] = LevelUpdate{4'300'001'000'000, kScale, Side::Sell, {}};
  eng.on_md(snap, 0);
  // ack both initial orders so the engine can replace them
  auto ack_all = [&] {
    eng.oms().for_each_live([&](Order& o) {
      if (o.status == OrdStatus::PendingNew) {
        ExecReport r{};
        r.type = ExecType::Ack;
        r.id = o.id;
        eng.on_exec(r, 0);
      } else if (o.status == OrdStatus::PendingCancel) {
        ExecReport r{};
        r.type = ExecType::Canceled;
        r.id = o.id;
        eng.on_exec(r, 0);
      }
    });
  };
  ack_all();

  MdEvent tob{};
  tob.type = MdType::TopOfBook;
  tob.flags = kFirstChunk | kLastChunk;
  UpdateId id = 100;
  std::int64_t k = 0;
  Nanos now = 1;
  const std::chrono::microseconds gap(s.range(0));
  for (auto _ : s) {
    tob.last_id = ++id;
    const Price bid = 4'300'000'000'000 + ((k++ & 1) ? 3'000'000 : 0);  // alternate by 3 ticks
    tob.tob = TopOfBook{bid, kScale, bid + 1'000'000, kScale};
    const auto t0 = std::chrono::steady_clock::now();
    eng.on_md(tob, ++now);
    const auto t1 = std::chrono::steady_clock::now();
    s.SetIterationTime(std::chrono::duration<double>(t1 - t0).count());
    ack_all();  // untimed: stands in for the exchange acknowledging the replace
    ack_all();
    // Arg = idle gap in microseconds, spent spinning like the live engine
    // waiting on its queue. Live ticks arrive ~1-2 ms apart; 0 = back to back.
    if (gap.count() > 0) {
      const auto until = std::chrono::steady_clock::now() + gap;
      while (std::chrono::steady_clock::now() < until) cpu_relax();
    }
  }
  s.counters["orders_per_tick"] = static_cast<double>(gw.sent) / static_cast<double>(s.iterations());
  s.counters["engine_p50_ns"] = static_cast<double>(eng.engine_latency().percentile(50));
  s.counters["engine_p99_ns"] = static_cast<double>(eng.engine_latency().percentile(99));
}
BENCHMARK(BM_TickToOrder)->Arg(0)->Arg(1000)->UseManualTime();

}  // namespace

BENCHMARK_MAIN();
