#include <gtest/gtest.h>

#include <cstdio>
#include <filesystem>

#include "backtest/recorder.hpp"
#include "core/tsc_clock.hpp"

using namespace trade;

TEST(Recorder, RoundTripsEventsCompactly) {
  const std::string path = (std::filesystem::temp_directory_path() / "trade_rec_test.bin").string();
  const Nanos before = wall_ns();
  {
    MdRecorder rec;
    ASSERT_TRUE(rec.open(path, "BTCUSDT"));
    MdEvent snap{};
    snap.type = MdType::BookSnapshot;
    snap.flags = kFirstChunk | kLastChunk;
    snap.first_id = snap.last_id = 42;
    snap.n_levels = 2;
    snap.local_ns = 1000;
    snap.levels[0] = LevelUpdate{100, 5, Side::Buy, {}};
    snap.levels[1] = LevelUpdate{101, 6, Side::Sell, {}};
    rec.write(snap);

    MdEvent tob{};
    tob.type = MdType::TopOfBook;
    tob.last_id = 43;
    tob.local_ns = 2000;
    tob.tob = TopOfBook{100, 1, 101, 2};
    rec.write(tob);

    MdEvent tr{};
    tr.type = MdType::Trade;
    tr.local_ns = 3000;
    tr.trade = TradeTick{101, 7, 999, Side::Buy, {}};
    rec.write(tr);
    rec.close();
    // 64 header + 3 * 2-byte lengths + (56 + 48) + (56 + 32) + (56 + 32)
    EXPECT_EQ(std::filesystem::file_size(path), 64u + 6u + 104u + 88u + 88u);
  }
  MdReplayer rep;
  EXPECT_EQ(rep.created_ns(), 0);
  std::string err;
  ASSERT_TRUE(rep.open(path, &err)) << err;
  EXPECT_EQ(rep.symbol(), "BTCUSDT");
  // stamped with the wall clock when opened: what multi-file backtests sort by
  EXPECT_GE(rep.created_ns(), before);
  EXPECT_LE(rep.created_ns(), wall_ns());
  MdEvent e{};
  ASSERT_TRUE(rep.next(e));
  EXPECT_EQ(e.type, MdType::BookSnapshot);
  EXPECT_EQ(e.n_levels, 2);
  EXPECT_EQ(e.levels[1].px, 101);
  EXPECT_EQ(e.levels[1].side, Side::Sell);
  ASSERT_TRUE(rep.next(e));
  EXPECT_EQ(e.type, MdType::TopOfBook);
  EXPECT_EQ(e.tob.ask_qty, 2);
  EXPECT_EQ(e.local_ns, 2000);
  ASSERT_TRUE(rep.next(e));
  EXPECT_EQ(e.type, MdType::Trade);
  EXPECT_EQ(e.trade.trade_id, 999u);
  EXPECT_FALSE(rep.next(e));
  std::remove(path.c_str());
}
