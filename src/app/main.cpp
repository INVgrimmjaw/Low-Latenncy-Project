// trade: low-latency market-making engine for Binance Spot.
//
//   trade --mode record   --config config/record.toml [--duration 3600] [--data data/x.bin]
//   trade --mode backtest --config config/backtest.toml --data data/x.bin [--data more.bin | --data dir/] [--out out/run1]
//   trade --mode sim      --config config/sim.toml [--duration 3600] [--record data/x.bin]
//   trade --mode testnet  --config config/testnet.toml [--duration 600]
//
// Stop any mode with Ctrl+C; create the file named by engine.kill_file (KILL)
// to trip the kill switch in sim/testnet.

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/config.hpp"
#include "backtest/recorder.hpp"
#include "core/log.hpp"
#include "core/thread_utils.hpp"
#include "core/tsc_clock.hpp"
#include "engine/engine.hpp"
#include "gateway/binance_ws_gateway.hpp"
#include "gateway/sim_exchange.hpp"
#include "marketdata/binance_md_client.hpp"
#include "strategy/market_maker.hpp"

using namespace trade;

namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop.store(true); }

struct Args {
  std::string mode;
  std::string config;
  std::vector<std::string> data;  // record: output file; backtest: input files or directories, in order
  std::string record;
  std::string out;
  long duration_s{0};
};

void usage() {
  std::fprintf(stderr,
               "usage: trade --mode record|backtest|sim|testnet --config FILE\n"
               "             [--data FILE|DIR ...] [--record FILE] [--out DIR] [--duration SECONDS]\n"
               "  backtest: --data may repeat; a directory means all its .bin files in name (= time) order\n");
}

bool parse_args(int argc, char** argv, Args& a) {
  for (int i = 1; i < argc; ++i) {
    const std::string k = argv[i];
    auto val = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (k == "--mode") a.mode = val();
    else if (k == "--config") a.config = val();
    else if (k == "--data") a.data.push_back(val());
    else if (k == "--record") a.record = val();
    else if (k == "--out") a.out = val();
    else if (k == "--duration") a.duration_s = std::atol(val().c_str());
    else if (k == "-h" || k == "--help") return false;
    else {
      std::fprintf(stderr, "unknown argument: %s\n", k.c_str());
      return false;
    }
  }
  return !a.mode.empty() && !a.config.empty();
}

std::string timestamp() {
  std::time_t t = std::time(nullptr);
  char b[32];
  std::strftime(b, sizeof b, "%Y%m%d_%H%M%S", std::localtime(&t));
  return b;
}

void pin(const char* name, int core) {
  name_current_thread(name);
  if (!pin_current_thread(core)) TLOG_WARN("{}: could not pin to core {}", name, core);
  else if (core >= 0) TLOG_INFO("{}: pinned to core {}", name, core);
  prepare_thread_logging();
}

bool time_up(Nanos end_mono) { return end_mono != 0 && mono_ns() >= end_mono; }

// FNV-1a over the fills, to check that two backtests are identical.
template <typename Engine>
std::uint64_t fills_digest(const Engine& eng) {
  std::uint64_t h = 1469598103934665603ULL;
  for (const auto& f : eng.fills()) {
    const unsigned char* p = reinterpret_cast<const unsigned char*>(&f);
    for (std::size_t i = 0; i < sizeof f; ++i) h = (h ^ p[i]) * 1099511628211ULL;
  }
  return h;
}

template <typename Engine>
void print_results(const Engine& eng, const std::string& out_dir) {
  eng.write_reports(out_dir);
  TLOG_INFO("result: {}", eng.summary());
  TLOG_INFO("markouts: {}", eng.markout_summary());
  TLOG_INFO("latency tick-to-order: {}", eng.tick_to_order().summary());
  TLOG_INFO("latency engine only:   {}", eng.engine_latency().summary());
  if (eng.md_hop().count() > 0) TLOG_INFO("latency md->engine hop: {}", eng.md_hop().summary());
  char digest[32];
  std::snprintf(digest, sizeof digest, "%016llx", static_cast<unsigned long long>(fills_digest(eng)));
  TLOG_INFO("fills digest: {} | reports written to {}/fills.csv and {}/pnl.csv", std::string(digest), out_dir, out_dir);
}

// Drains the recorder queue on the calling thread until `done` and the queue is empty.
void recorder_loop(MdQueue& q, MdRecorder& rec, const std::atomic<bool>& done) {
  Nanos next_flush = mono_ns() + 1'000'000'000;
  for (;;) {
    bool idle = true;
    while (const MdEvent* e = q.front()) {
      rec.write(*e);
      q.pop();
      idle = false;
    }
    if (mono_ns() >= next_flush) {
      rec.flush();
      next_flush = mono_ns() + 1'000'000'000;
    }
    if (idle) {
      if (done.load(std::memory_order_acquire)) break;
      // recording is not latency critical: 5 ms is ~25 events at a busy
      // market's pace (the queue holds 8,192), and waking every 1 ms cost
      // about 4% of a core, a third of a small cloud VM's steady CPU budget
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
  rec.flush();
}

// ---------------------------------------------------------------- record
int run_record(const AppConfig& cfg, const Args& a) {
  const std::string path = !a.data.empty() ? a.data.front() : cfg.data_dir + "/" + cfg.symbol + "_" + timestamp() + ".bin";
  MdRecorder rec;
  if (!rec.open(path, cfg.symbol)) {
    TLOG_ERROR("cannot open {} for writing", path);
    return 1;
  }
  auto rec_q = std::make_unique<MdQueue>();
  BinanceMdClient md(cfg.md, nullptr, rec_q.get());
  std::atomic<bool> md_done{false};
  std::thread md_thread([&] {
    pin("md", cfg.threads.md_core);
    md.run(g_stop);
    md_done.store(true, std::memory_order_release);
  });

  TLOG_INFO("recording {} to {}{}", cfg.symbol, path,
            a.duration_s > 0 ? " for " + std::to_string(a.duration_s) + "s" : std::string(" until Ctrl+C"));
  const Nanos end = a.duration_s > 0 ? mono_ns() + a.duration_s * 1'000'000'000LL : 0;
  std::thread stopper([&] {
    while (!g_stop.load() && !time_up(end)) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    g_stop.store(true);
  });
  std::thread status([&] {
    while (!g_stop.load()) {
      for (int i = 0; i < 100 && !g_stop.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
      TLOG_INFO("recorder: {} events, {:.1f} MB", rec.events(), static_cast<double>(rec.bytes()) / 1e6);
    }
  });
  recorder_loop(*rec_q, rec, md_done);
  md_thread.join();
  stopper.join();
  status.join();
  rec.close();
  const auto& c = md.counters();
  TLOG_INFO("recorded {} events ({:.1f} MB) to {} | frames {}, gaps {}, verify ok/bad/skip {}/{}/{}", rec.events(),
            static_cast<double>(rec.bytes()) / 1e6, path, c.frames.load(), c.gaps.load(), c.verify_match.load(),
            c.verify_mismatch.load(), c.verify_abandoned.load());
  TLOG_INFO("md parse+publish latency: {}", md.parse_latency().summary());
  return c.verify_mismatch.load() == 0 ? 0 : 3;
}

// -------------------------------------------------------------- backtest
// Expands directories to their .bin files, ordered by the time each recording
// started (from its header), so file names do not matter. Files given one by
// one keep the order given.
std::vector<std::string> expand_data(const std::vector<std::string>& in) {
  std::vector<std::string> out;
  for (const auto& p : in) {
    std::error_code ec;
    if (!std::filesystem::is_directory(p, ec)) {
      out.push_back(p);
      continue;
    }
    std::vector<std::pair<std::int64_t, std::string>> files;
    for (const auto& e : std::filesystem::directory_iterator(p, ec)) {
      if (e.path().extension() != ".bin") continue;
      std::string path = e.path().string();
      MdReplayer rep;
      // a file that cannot be opened sorts last and fails with its error when replayed
      const std::int64_t t = rep.open(path) ? rep.created_ns() : std::numeric_limits<std::int64_t>::max();
      files.emplace_back(t, std::move(path));
    }
    std::sort(files.begin(), files.end());
    for (auto& f : files) out.push_back(std::move(f.second));
  }
  return out;
}

int run_backtest(const AppConfig& cfg, const Args& a) {
  const std::vector<std::string> files = expand_data(a.data);
  if (files.empty()) {
    TLOG_ERROR("backtest needs --data FILE (repeatable) or a directory of recordings");
    return 2;
  }
  EngineConfig ec = cfg.engine;
  ec.live = false;
  ec.kill_file.clear();
  MarketMaker mm(cfg.mm);
  SimExchange sim(cfg.sim);
  RiskManager risk(cfg.risk);
  Engine<MarketMaker, SimExchange> eng(ec, mm, sim, risk);
  TLOG_INFO("backtest of {} file(s) | {}", files.size(), describe(cfg));

  MdEvent ev{};
  std::uint64_t n = 0;
  Nanos first = 0, last = 0;
  double mb = 0;
  const Nanos t0 = mono_ns();
  for (std::size_t f = 0; f < files.size() && !g_stop.load(std::memory_order_relaxed); ++f) {
    MdReplayer rep;
    std::string err;
    if (!rep.open(files[f], &err)) {
      TLOG_ERROR("{}", err);
      return 1;
    }
    mb += static_cast<double>(rep.size_bytes()) / 1e6;
    std::uint64_t in_file = 0;
    while (!g_stop.load(std::memory_order_relaxed) && rep.next(ev)) {
      const Nanos now = ev.local_ns;
      if (in_file == 0 && f > 0) {
        if (now < last) TLOG_WARN("{} starts before the previous file ends: are the files in time order?", files[f]);
        // nothing was recorded between two files: like a reconnect, the
        // book is unknown until this file's snapshot
        MdEvent reset{};
        reset.type = MdType::BookReset;
        reset.flags = kFirstChunk | kLastChunk;
        reset.local_ns = now;
        sim.poll(now, eng.book(), [&](const ExecReport& r) { eng.on_exec(r, now); });
        eng.on_md(reset, now);
      }
      if (first == 0) first = now;
      last = now;
      sim.poll(now, eng.book(), [&](const ExecReport& r) { eng.on_exec(r, now); });
      eng.on_md(ev, now);
      eng.on_timer(now);
      ++n;
      ++in_file;
    }
    if (files.size() > 1) TLOG_INFO("  {}: {} events", files[f], in_file);
  }
  // let in-flight reports land
  const Nanos tail = last + 10 * cfg.sim.latency_ns;
  sim.poll(tail, eng.book(), [&](const ExecReport& r) { eng.on_exec(r, tail); });
  const double wall_s = static_cast<double>(mono_ns() - t0) / 1e9;
  TLOG_INFO("replayed {} events ({:.1f} MB) covering {:.1f} min of market time in {:.2f}s ({:.2f}M events/s)", n, mb,
            static_cast<double>(last - first) / 60e9, wall_s, static_cast<double>(n) / wall_s / 1e6);
  print_results(eng, !a.out.empty() ? a.out : cfg.out_dir + "/backtest");
  return 0;
}

// Watches the control files on its own sleeping thread, so the trading threads
// never touch the file system (a stat on /mnt/d takes 0.5-11 ms under WSL):
//   kill file -> raises `kill_flag`, which the engine polls
//   drop file -> deleted, then `on_drop()` (testnet: drop the gateway connection)
std::thread start_watcher(std::string kill_file, std::atomic<bool>& kill_flag, std::string drop_file,
                          std::function<void()> on_drop) {
  return std::thread([kill_file = std::move(kill_file), &kill_flag, drop_file = std::move(drop_file),
                      on_drop = std::move(on_drop)] {
    name_current_thread("watcher");
    std::error_code ec;
    while (!g_stop.load(std::memory_order_relaxed)) {
      if (!kill_file.empty() && !kill_flag.load() && std::filesystem::exists(kill_file, ec)) kill_flag.store(true);
      if (on_drop && !drop_file.empty() && std::filesystem::remove(drop_file, ec)) on_drop();
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
  });
}

// ------------------------------------------------- live loop (sim, testnet)
template <typename Eng, typename Gw>
void engine_loop(Eng& eng, Gw& gw, MdQueue& mdq, Nanos end) {
  std::uint32_t iter = 0;
  while (!g_stop.load(std::memory_order_relaxed)) {
    const Nanos now = wall_ns();
    while (const MdEvent* e = mdq.front()) {
      eng.on_md(*e, now);
      mdq.pop();
    }
    gw.poll(now, eng.book(), [&](const ExecReport& r) { eng.on_exec(r, now); });
    if ((++iter & 1023) == 0) {
      eng.on_timer(now);
      if (time_up(end)) break;
    }
  }
}

// ------------------------------------------------------------------- sim
int run_sim(const AppConfig& cfg, const Args& a) {
  auto md_q = std::make_unique<MdQueue>();
  std::unique_ptr<MdQueue> rec_q;
  MdRecorder rec;
  if (!a.record.empty()) {
    if (!rec.open(a.record, cfg.symbol)) {
      TLOG_ERROR("cannot open {} for writing", a.record);
      return 1;
    }
    rec_q = std::make_unique<MdQueue>();
  }
  BinanceMdClient md(cfg.md, md_q.get(), rec_q.get());
  std::atomic<bool> md_done{false};
  std::thread md_thread([&] {
    pin("md", cfg.threads.md_core);
    md.run(g_stop);
    md_done.store(true, std::memory_order_release);
  });
  std::thread rec_thread;
  if (rec_q) rec_thread = std::thread([&] {
      name_current_thread("recorder");
      recorder_loop(*rec_q, rec, md_done);
    });

  MarketMaker mm(cfg.mm);
  SimExchange sim(cfg.sim);
  RiskManager risk(cfg.risk);
  Engine<MarketMaker, SimExchange> eng(cfg.engine, mm, sim, risk);
  std::atomic<bool> kill_flag{false};
  eng.watch_kill_flag(&kill_flag);
  std::thread watcher = start_watcher(cfg.engine.kill_file, kill_flag, "", nullptr);
  pin("engine", cfg.threads.engine_core);
  TLOG_INFO("paper trading {} on live data, simulated fills | {}", cfg.symbol, describe(cfg));
  const Nanos end = a.duration_s > 0 ? mono_ns() + a.duration_s * 1'000'000'000LL : 0;
  engine_loop(eng, sim, *md_q, end);

  g_stop.store(true);
  watcher.join();
  md_thread.join();
  if (rec_thread.joinable()) rec_thread.join();
  if (rec_q) {
    rec.close();
    TLOG_INFO("recorded {} events to {}", rec.events(), a.record);
  }
  const auto& c = md.counters();
  TLOG_INFO("md: frames {}, gaps {}, verify ok/bad/skip {}/{}/{}, parse+publish {}", c.frames.load(), c.gaps.load(),
            c.verify_match.load(), c.verify_mismatch.load(), c.verify_abandoned.load(), md.parse_latency().summary());
  print_results(eng, !a.out.empty() ? a.out : cfg.out_dir + "/sim");
  return 0;
}

// --------------------------------------------------------------- testnet
int run_testnet(const AppConfig& cfg_in, const Args& a) {
  AppConfig cfg = cfg_in;
  const std::string src = load_credentials(cfg.gateway);
  auto req_q = std::make_unique<OrderQueue>();
  auto exec_q = std::make_unique<ExecQueue>();
  BinanceWsGateway gw(cfg.gateway, *req_q, *exec_q);
  std::string err;
  if (!gw.init(&err)) {
    TLOG_ERROR("testnet credentials: {} (looked in env and ~/.trade/keys.env)", err);
    return 2;
  }
  TLOG_INFO("credentials loaded from {}", src);

  auto md_q = std::make_unique<MdQueue>();
  BinanceMdClient md(cfg.md, md_q.get(), nullptr);
  std::atomic<bool> gw_stop{false};
  std::thread md_thread([&] {
    pin("md", cfg.threads.md_core);
    md.run(g_stop);
  });
  std::thread gw_thread([&] {
    pin("gateway", cfg.threads.gateway_core);
    gw.run(gw_stop);
  });
  std::atomic<bool> kill_flag{false};
  std::thread watcher = start_watcher(cfg.engine.kill_file, kill_flag, cfg.gateway.drop_file, [&gw] {
    TLOG_WARN("drop file found: dropping the gateway connection (test)");
    gw.request_drop();
  });

  // wait for the gateway to log in before quoting
  const Nanos login_deadline = mono_ns() + 30'000'000'000LL;
  while (!gw.ready() && !gw.fatal() && !g_stop.load() && mono_ns() < login_deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  int rc = 0;
  if (!gw.ready()) {
    TLOG_ERROR("gateway did not become ready; not trading");
    rc = 1;
  } else {
    MarketMaker mm(cfg.mm);
    RiskManager risk(cfg.risk);
    GatewayHandle handle(*req_q, *exec_q);
    Engine<MarketMaker, GatewayHandle> eng(cfg.engine, mm, handle, risk);
    eng.watch_kill_flag(&kill_flag);
    pin("engine", cfg.threads.engine_core);
    TLOG_INFO("trading {} on Binance Spot TESTNET | {}", cfg.symbol, describe(cfg));
    const Nanos end = a.duration_s > 0 ? mono_ns() + a.duration_s * 1'000'000'000LL : 0;
    engine_loop(eng, handle, *md_q, end);

    // shutdown: cancel everything and give the exchange a moment to confirm
    eng.kill("shutdown", wall_ns());
    const Nanos until = mono_ns() + 3'000'000'000LL;
    while (mono_ns() < until) {
      handle.poll(wall_ns(), eng.book(), [&](const ExecReport& r) { eng.on_exec(r, wall_ns()); });
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    TLOG_INFO("gateway latency: engine->wire {} | request round trip {}", gw.send_latency().summary(),
              gw.ack_rtt().summary());
    print_results(eng, !a.out.empty() ? a.out : cfg.out_dir + "/testnet");
  }
  g_stop.store(true);
  gw_stop.store(true);
  watcher.join();
  md_thread.join();
  gw_thread.join();
  return rc;
}

}  // namespace

int main(int argc, char** argv) {
  Args a;
  if (!parse_args(argc, argv, a)) {
    usage();
    return 2;
  }
  AppConfig cfg;
  try {
    cfg = load_config(a.config);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 2;
  }
  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);

  init_logging(cfg.log_dir + "/trade_" + a.mode + ".log", cfg.threads.log_core, cfg.threads.log_sleep_ms);
  prepare_thread_logging();
  TscClock::calibrate();
  TLOG_INFO("trade {} | TSC {:.4f} ns/tick", a.mode, TscClock::ns_per_tick());

  int rc = 2;
  if (a.mode == "record") rc = run_record(cfg, a);
  else if (a.mode == "backtest") rc = run_backtest(cfg, a);
  else if (a.mode == "sim") rc = run_sim(cfg, a);
  else if (a.mode == "testnet") rc = run_testnet(cfg, a);
  else {
    usage();
    TLOG_ERROR("unknown mode {}", a.mode);
  }
  flush_logging();
  return rc;
}
