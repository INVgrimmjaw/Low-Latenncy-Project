// Binance diff-depth synchronization rules.
#include <gtest/gtest.h>

#include <vector>

#include "marketdata/book_sync.hpp"

using namespace trade;

namespace {

DepthDiff diff(UpdateId U, UpdateId u, std::vector<Level> bids = {}, std::vector<Level> asks = {}) {
  DepthDiff d;
  d.first_id = U;
  d.last_id = u;
  d.bids = std::move(bids);
  d.asks = std::move(asks);
  return d;
}

DepthSnapshot snapshot(UpdateId id, std::vector<Level> bids, std::vector<Level> asks) {
  DepthSnapshot s;
  s.last_update_id = id;
  s.bids = std::move(bids);
  s.asks = std::move(asks);
  return s;
}

// Applies emitted events to a book exactly like the engine does.
struct Sink {
  OrderBook book{1};
  std::vector<MdEvent> events;
  void operator()(const MdEvent& e) {
    events.push_back(e);
    if (e.type == MdType::BookSnapshot && (e.flags & kFirstChunk)) book.clear();
    if (e.type == MdType::BookReset) book.set_valid(false);
    for (int i = 0; i < e.n_levels; ++i) book.apply(e.levels[i]);
    if (e.flags & kLastChunk) {
      book.set_last_update_id(e.last_id);
      if (e.type == MdType::BookSnapshot) book.set_valid(true);
    }
  }
};

}  // namespace

TEST(BookSync, BuffersUntilSnapshotThenAppliesStraddlingDiff) {
  BookSync s(1, true);
  Sink sink;
  EXPECT_EQ(s.on_diff(diff(95, 100, {{10, 1}}), 0, 0, sink), BookSync::Status::NeedSnapshot);
  EXPECT_EQ(s.on_diff(diff(101, 105, {{11, 2}}), 0, 0, sink), BookSync::Status::Buffered);
  EXPECT_TRUE(sink.events.empty());

  // snapshot at 102: diff 95..100 is stale, 101..105 straddles 103 and applies
  EXPECT_EQ(s.on_snapshot(snapshot(102, {{9, 5}}, {{20, 5}}), 0, 0, sink), BookSync::Status::Applied);
  EXPECT_TRUE(s.synced());
  EXPECT_EQ(s.last_update_id(), 105u);
  EXPECT_EQ(s.stale(), 1u);
  EXPECT_TRUE(sink.book.valid());
  EXPECT_EQ(sink.book.best_bid(), 11);
  EXPECT_EQ(sink.book.qty_at(Side::Buy, 10), 0);  // stale diff's level was not applied
  EXPECT_EQ(s.mirror().best_bid(), 11);
}

TEST(BookSync, ContinuousDiffsApplyAndStaleOnesDrop) {
  BookSync s(1);
  Sink sink;
  s.on_diff(diff(1, 1), 0, 0, sink);
  s.on_snapshot(snapshot(10, {{100, 1}}, {{200, 1}}), 0, 0, sink);
  EXPECT_EQ(s.on_diff(diff(11, 12, {{101, 3}}), 0, 0, sink), BookSync::Status::Applied);
  EXPECT_EQ(s.on_diff(diff(5, 12), 0, 0, sink), BookSync::Status::Stale);
  EXPECT_EQ(s.on_diff(diff(13, 13, {}, {{200, 0}}), 0, 0, sink), BookSync::Status::Applied);
  EXPECT_EQ(sink.book.best_bid(), 101);
  EXPECT_EQ(sink.book.best_ask(), kNoPrice);
  EXPECT_EQ(sink.book.last_update_id(), 13u);
}

TEST(BookSync, GapResetsAndResyncsFromNewSnapshot) {
  BookSync s(1);
  Sink sink;
  s.on_diff(diff(1, 1), 0, 0, sink);
  s.on_snapshot(snapshot(10, {{100, 1}}, {{200, 1}}), 0, 0, sink);
  // 11..12 missing: next diff starts at 13
  EXPECT_EQ(s.on_diff(diff(13, 14, {{150, 1}}), 0, 0, sink), BookSync::Status::NeedSnapshot);
  EXPECT_EQ(s.gaps(), 1u);
  EXPECT_FALSE(s.synced());
  EXPECT_EQ(sink.events.back().type, MdType::BookReset);
  EXPECT_FALSE(sink.book.valid());
  EXPECT_EQ(s.on_diff(diff(15, 16, {{151, 1}}), 0, 0, sink), BookSync::Status::Buffered);

  // new snapshot at 14: buffered 13..14 is stale, 15..16 applies
  EXPECT_EQ(s.on_snapshot(snapshot(14, {{140, 1}}, {{200, 1}}), 0, 0, sink), BookSync::Status::Applied);
  EXPECT_TRUE(sink.book.valid());
  EXPECT_EQ(sink.book.best_bid(), 151);
  EXPECT_EQ(sink.book.qty_at(Side::Buy, 150), 0);
}

TEST(BookSync, ForcedResyncResetsAndRejoinsOnNextSnapshot) {
  BookSync s(1, true);
  Sink sink;
  s.on_diff(diff(1, 1), 0, 0, sink);
  s.on_snapshot(snapshot(10, {{100, 1}}, {{200, 1}}), 0, 0, sink);
  s.on_diff(diff(11, 12, {{101, 1}}), 0, 0, sink);

  s.force_resync(0, 0, sink);  // e.g. the book failed a REST check
  EXPECT_EQ(sink.events.back().type, MdType::BookReset);
  EXPECT_FALSE(sink.book.valid());
  EXPECT_FALSE(s.synced());
  EXPECT_FALSE(s.mirror().valid());
  EXPECT_EQ(s.forced_resyncs(), 1u);

  // diffs wait in the buffer until the snapshot arrives
  EXPECT_EQ(s.on_diff(diff(13, 14, {{102, 1}}), 0, 0, sink), BookSync::Status::Buffered);
  EXPECT_EQ(s.on_diff(diff(15, 16, {{103, 1}}), 0, 0, sink), BookSync::Status::Buffered);
  EXPECT_EQ(s.on_snapshot(snapshot(14, {{99, 1}}, {{200, 1}}), 0, 0, sink), BookSync::Status::Applied);
  EXPECT_TRUE(sink.book.valid());
  EXPECT_EQ(sink.book.best_bid(), 103);
  EXPECT_EQ(sink.book.qty_at(Side::Buy, 101), 0);  // the old book is gone
  EXPECT_EQ(s.last_update_id(), 16u);
  EXPECT_TRUE(s.mirror().valid());
}

TEST(BookSync, SnapshotOlderThanStreamAsksForAnother) {
  BookSync s(1);
  Sink sink;
  s.on_diff(diff(50, 60), 0, 0, sink);
  // snapshot 40 < first buffered U - 1: cannot be joined
  EXPECT_EQ(s.on_snapshot(snapshot(40, {}, {}), 0, 0, sink), BookSync::Status::NeedSnapshot);
  EXPECT_FALSE(s.synced());
  EXPECT_EQ(s.on_snapshot(snapshot(55, {{1, 1}}, {{2, 1}}), 0, 0, sink), BookSync::Status::Applied);
  EXPECT_EQ(s.last_update_id(), 60u);
}

TEST(BookSync, LargeUpdatesAreChunked) {
  BookSync s(1);
  Sink sink;
  s.on_diff(diff(1, 1), 0, 0, sink);
  std::vector<Level> bids, asks;
  for (int i = 0; i < 45; ++i) bids.push_back({1000 - i, 1});
  for (int i = 0; i < 30; ++i) asks.push_back({2000 + i, 1});
  s.on_snapshot(snapshot(1, bids, asks), 0, 0, sink);
  ASSERT_EQ(sink.events.size(), 4u);  // 75 levels / 20 per event
  EXPECT_EQ(sink.events.front().flags, kFirstChunk);
  EXPECT_EQ(sink.events.back().flags, kLastChunk);
  EXPECT_EQ(sink.book.depth(Side::Buy), 45u);
  EXPECT_EQ(sink.book.depth(Side::Sell), 30u);
}

TEST(BookVerifier, MatchesWhenRolledForwardAndCatchesCorruption) {
  BookSync s(1, true);
  Sink sink;
  s.on_diff(diff(1, 1), 0, 0, sink);
  s.on_snapshot(snapshot(10, {{100, 1}, {99, 2}}, {{101, 1}}), 0, 0, sink);

  // REST snapshot taken at 11 (mid-way between diffs we have not seen yet)
  BookVerifier v(1);
  const auto rest = snapshot(11, {{100, 5}, {99, 2}}, {{101, 1}});
  EXPECT_EQ(v.begin(rest, s.mirror(), 20), BookVerifier::Result::Pending);
  const auto d = diff(11, 12, {{100, 5}, {98, 1}});
  s.on_diff(d, 0, 0, sink);
  // verifier applies only the part after 11, but the levels agree at id 12
  EXPECT_EQ(v.on_applied(d, s.mirror()), BookVerifier::Result::Match);

  // corrupted REST view -> mismatch
  const auto bad = snapshot(12, {{100, 4}, {99, 2}, {98, 1}}, {{101, 1}});
  EXPECT_EQ(v.begin(bad, s.mirror(), 20), BookVerifier::Result::Mismatch);
  EXPECT_NE(v.detail().find("level 0"), std::string::npos);

  // snapshot older than the stream cannot be verified
  EXPECT_EQ(v.begin(snapshot(5, {}, {}), s.mirror(), 20), BookVerifier::Result::Abandoned);
}
