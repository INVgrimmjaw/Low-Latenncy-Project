// Engine + strategy + risk + simulated exchange, end to end on synthetic events.
#include <gtest/gtest.h>

#include "engine/engine.hpp"
#include "gateway/sim_exchange.hpp"
#include "strategy/market_maker.hpp"

using namespace trade;

namespace {

constexpr Price kTick = 1'000'000;  // 0.01
constexpr Nanos kLat = 1'000'000;   // 1 ms one way
constexpr Price px(double v) { return static_cast<Price>(v * 100 + 0.5) * kTick; }

struct Rig {
  MarketMakerParams mmp = [] {
    MarketMakerParams p;
    p.tick_size = kTick;
    p.quote_qty = 100'000;  // 0.001
    p.min_half_spread_ticks = 1;
    p.vol_mult = 0;
    p.max_inventory = 1'000'000;
    return p;
  }();
  RiskLimits lim = [] {
    RiskLimits l;
    l.max_order_qty = 1'000'000;
    l.max_position = 2'000'000;
    l.max_order_notional = 100'000 * kScale;
    l.max_open_orders = 4;
    l.max_orders_per_window = 100;
    l.daily_loss_limit = 1000 * kScale;
    return l;
  }();
  EngineConfig ec = [] {
    EngineConfig c;
    c.tick_size = kTick;
    c.requote_ticks = 1;
    c.min_requote_interval_ns = 0;
    c.kill_file.clear();
    c.live = false;
    return c;
  }();
  MarketMaker mm{mmp};
  SimExchange sim{SimConfig{kLat, 1000}};
  RiskManager risk{lim};
  Engine<MarketMaker, SimExchange> eng{ec, mm, sim, risk};

  void md(const MdEvent& e, Nanos t) {
    sim.poll(t, eng.book(), [&](const ExecReport& r) { eng.on_exec(r, t); });
    eng.on_md(e, t);
  }
  void settle(Nanos t) {
    sim.poll(t, eng.book(), [&](const ExecReport& r) { eng.on_exec(r, t); });
  }
  void snapshot(Nanos t) {
    MdEvent e{};
    e.type = MdType::BookSnapshot;
    e.flags = kFirstChunk | kLastChunk;
    e.first_id = e.last_id = 10;
    e.n_levels = 2;
    e.levels[0] = LevelUpdate{px(100.00), kScale, Side::Buy, {}};
    e.levels[1] = LevelUpdate{px(100.01), kScale, Side::Sell, {}};
    md(e, t);
  }
  void trade(Side aggressor, double price, Qty qty, Nanos t) {
    MdEvent e{};
    e.type = MdType::Trade;
    e.flags = kFirstChunk | kLastChunk;
    e.trade.aggressor = aggressor;
    e.trade.px = px(price);
    e.trade.qty = qty;
    md(e, t);
  }
};

}  // namespace

TEST(Engine, QuotesBothSidesOnceBookIsValid) {
  Rig r;
  r.snapshot(0);
  EXPECT_EQ(r.eng.stats().orders_sent, 2u);
  r.settle(2 * kLat);
  EXPECT_EQ(r.eng.oms().live_count(), 2u);
  EXPECT_EQ(r.eng.oms().open_qty(Side::Buy), 100'000);
  EXPECT_EQ(r.eng.oms().open_qty(Side::Sell), 100'000);
}

TEST(Engine, FillUpdatesPositionAndRequotes) {
  Rig r;
  r.snapshot(0);
  r.settle(2 * kLat);
  r.trade(Side::Sell, 99.98, kScale, 3 * kLat);  // sells through our 99.99 bid
  r.settle(5 * kLat);
  EXPECT_EQ(r.eng.stats().fills, 1u);
  EXPECT_EQ(r.eng.position().qty(), 100'000);
  EXPECT_EQ(r.eng.position().fees(), muldiv(notional(px(99.99), 100'000), 1000, 1'000'000));
  EXPECT_EQ(r.eng.stats().orders_sent, 3u);  // the filled bid was replaced by a new one
  ASSERT_EQ(r.eng.fills().size(), 1u);
  EXPECT_EQ(r.eng.fills()[0].px, px(99.99));
}

TEST(Engine, KillSwitchCancelsEverythingAndBlocksNewOrders) {
  Rig r;
  r.snapshot(0);
  r.settle(2 * kLat);
  r.eng.kill("test", 3 * kLat);
  r.settle(10 * kLat);
  EXPECT_EQ(r.eng.oms().live_count(), 0u);
  EXPECT_EQ(r.sim.resting(), 0u);
  const auto sent = r.eng.stats().orders_sent;
  MdEvent tob{};
  tob.type = MdType::TopOfBook;
  tob.flags = kFirstChunk | kLastChunk;
  tob.last_id = 99;
  tob.tob = TopOfBook{px(101.00), kScale, px(101.01), kScale};
  r.md(tob, 11 * kLat);
  EXPECT_EQ(r.eng.stats().orders_sent, sent);
  EXPECT_TRUE(r.risk.killed());
}

TEST(Engine, BookResetPullsQuotes) {
  Rig r;
  r.snapshot(0);
  r.settle(2 * kLat);
  MdEvent reset{};
  reset.type = MdType::BookReset;
  reset.flags = kFirstChunk | kLastChunk;
  r.md(reset, 3 * kLat);
  EXPECT_EQ(r.eng.stats().cancels_sent, 2u);
  r.settle(10 * kLat);
  EXPECT_EQ(r.eng.oms().live_count(), 0u);
}

TEST(Engine, TopOfBookMovesQuotesWithReplace) {
  Rig r;
  r.snapshot(0);
  r.settle(2 * kLat);
  MdEvent tob{};
  tob.type = MdType::TopOfBook;
  tob.flags = kFirstChunk | kLastChunk;
  tob.last_id = 11;  // newer than the depth book (10)
  tob.tob = TopOfBook{px(100.50), kScale, px(100.51), kScale};
  r.md(tob, 3 * kLat);
  EXPECT_EQ(r.eng.stats().replaces_sent, 2u);
  r.settle(10 * kLat);
  EXPECT_EQ(r.eng.oms().live_count(), 2u);
}

TEST(Engine, BalanceCheckConfirmsPositionAndKillsOnMismatch) {
  Rig r;
  auto balance = [&](Qty q) {
    ExecReport b{};
    b.type = ExecType::Balance;
    b.qty = q;
    r.eng.on_exec(b, 1);
  };
  balance(kScale);  // 1 BTC before any fill: the baseline
  EXPECT_TRUE(r.eng.have_baseline());

  // a fill for an order the OMS does not know still counts
  ExecReport f{};
  f.type = ExecType::Fill;
  f.id = 0;
  f.side = Side::Buy;
  f.px = px(100.00);
  f.qty = 100'000;     // 0.001
  f.fee_base = 100;    // 0.000001 BTC fee
  r.eng.on_exec(f, 2);
  EXPECT_EQ(r.eng.position().qty(), 100'000);
  EXPECT_EQ(r.eng.stats().unknown_fills, 1u);

  balance(kScale + 100'000 - 100);  // what the fills imply
  EXPECT_EQ(r.eng.stats().balance_checks, 1u);
  EXPECT_FALSE(r.risk.killed());

  balance(kScale);  // a fill went missing
  EXPECT_EQ(r.eng.stats().balance_mismatches, 1u);
  EXPECT_TRUE(r.risk.killed());
}

TEST(Engine, FillRecoveredAfterGatewayDownUpdatesOrderAndPosition) {
  Rig r;
  r.snapshot(0);
  r.settle(2 * kLat);  // both quotes acked
  OrderId bid = 0;
  r.eng.oms().for_each_live([&](Order& o) {
    if (o.side == Side::Buy) bid = o.id;
  });
  ASSERT_NE(bid, 0u);

  ExecReport down{};
  down.type = ExecType::GatewayDown;
  r.eng.on_exec(down, 3 * kLat);
  EXPECT_TRUE(r.risk.killed());

  // after the reconnect the gateway replays the fill it missed
  ExecReport f{};
  f.type = ExecType::Fill;
  f.recovered = 1;
  f.id = bid;
  f.side = Side::Buy;
  f.px = px(99.99);
  f.qty = 100'000;
  r.eng.on_exec(f, 4 * kLat);
  EXPECT_EQ(r.eng.position().qty(), 100'000);
  EXPECT_EQ(r.eng.stats().recovered_fills, 1u);
  EXPECT_EQ(r.eng.stats().unknown_fills, 0u);
  EXPECT_EQ(r.eng.oms().find(bid), nullptr);  // fully filled: done
}

TEST(Engine, KillFlagFromWatcherThreadTripsKillSwitch) {
  Rig r;
  std::atomic<bool> flag{false};
  r.eng.watch_kill_flag(&flag);
  r.snapshot(0);
  r.settle(2 * kLat);
  r.eng.on_timer(3 * kLat);
  EXPECT_FALSE(r.risk.killed());
  flag.store(true);  // what the watcher does when the KILL file appears
  r.eng.on_timer(4 * kLat);
  EXPECT_TRUE(r.risk.killed());
  r.settle(10 * kLat);
  EXPECT_EQ(r.eng.oms().live_count(), 0u);
}

TEST(Engine, MarkoutsRecordMidAfterEachFill) {
  Rig r;
  r.snapshot(0);
  r.settle(2 * kLat);
  r.trade(Side::Sell, 99.98, kScale, 3 * kLat);  // fills our 99.99 bid
  r.settle(5 * kLat);
  ASSERT_EQ(r.eng.fills().size(), 1u);
  const Nanos t = r.eng.fills()[0].ts;
  EXPECT_EQ(r.eng.fills()[0].mid, (px(100.00) + px(100.01)) / 2);

  UpdateId id = 10;
  auto tob = [&](double bid, Nanos at) {
    MdEvent e{};
    e.type = MdType::TopOfBook;
    e.flags = kFirstChunk | kLastChunk;
    e.last_id = ++id;
    e.tob = TopOfBook{px(bid), kScale, px(bid + 0.01), kScale};
    r.md(e, at);
  };
  tob(99.95, t + 1'000'000'000);   // 1 s later the mid has dropped 5 cents
  tob(99.90, t + 5'000'000'000);   // 5 s: 10 cents
  EXPECT_EQ(r.eng.fills()[0].mid_after[2], 0);  // 30 s not reached yet
  tob(100.10, t + 30'000'000'000);  // 30 s: recovered above
  const FillRecord& f = r.eng.fills()[0];
  EXPECT_EQ(f.mid_after[0], (px(99.95) + px(99.96)) / 2);
  EXPECT_EQ(f.mid_after[1], (px(99.90) + px(99.91)) / 2);
  EXPECT_EQ(f.mid_after[2], (px(100.10) + px(100.11)) / 2);
  EXPECT_EQ(r.eng.markout_summary(), "bps per fill: spread +1.50 | drift 1s -5.00 5s -10.00 30s +10.00 | fee 10.00");
}
