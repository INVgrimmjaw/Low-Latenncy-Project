#pragma once
// Keeps a local order book in step with Binance's diff-depth stream, following
// Binance's documented procedure:
//   1. buffer diffs from the stream, then fetch a REST snapshot;
//   2. with the snapshot's lastUpdateId as the local id, for each diff:
//        u <= local id      -> stale, drop it
//        U >  local id + 1  -> a diff was missed: reset and fetch a new snapshot
//        otherwise          -> apply it, local id = u
// This single rule also covers the "first diff must straddle lastUpdateId"
// check and the "snapshot is older than the buffered diffs" case.
//
// BookSync does no I/O. It turns diffs and snapshots into MdEvents through an
// `emit(const MdEvent&)` callback and tells the caller when a snapshot is
// needed. Optionally it keeps its own mirror book (used to verify the stream
// against REST snapshots).

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "core/decimal.hpp"
#include "core/tsc_clock.hpp"
#include "marketdata/binance_parse.hpp"
#include "marketdata/md_events.hpp"
#include "marketdata/order_book.hpp"

namespace trade {

class BookSync {
 public:
  enum class Status { Applied, Stale, Buffered, NeedSnapshot };

  static constexpr std::size_t kMaxBuffered = 20'000;

  explicit BookSync(Price tick_size, bool keep_mirror = false) : keep_mirror_(keep_mirror), mirror_(tick_size) {}

  // Back to the initial state (e.g. after a reconnect). Does not emit.
  void reset() noexcept {
    synced_ = false;
    snapshot_requested_ = false;
    buffer_.clear();
    last_id_ = 0;
    mirror_.clear();
  }

  // Drops the book on purpose (e.g. it failed a REST check): emits BookReset
  // so consumers pull quotes, then buffers diffs until on_snapshot(). The
  // caller must fetch a snapshot.
  template <typename Emit>
  void force_resync(Tsc recv_tsc, Nanos local_ns, Emit&& emit) {
    synced_ = false;
    snapshot_requested_ = true;
    buffer_.clear();
    MdEvent ev{};
    ev.type = MdType::BookReset;
    ev.flags = kFirstChunk | kLastChunk;
    ev.first_id = ev.last_id = last_id_;
    ev.local_ns = local_ns;
    ev.recv_tsc = recv_tsc;
    emit(ev);
    mirror_.set_valid(false);
    ++forced_;
  }

  bool synced() const noexcept { return synced_; }
  std::uint64_t forced_resyncs() const noexcept { return forced_; }
  UpdateId last_update_id() const noexcept { return last_id_; }
  const OrderBook& mirror() const noexcept { return mirror_; }

  std::uint64_t gaps() const noexcept { return gaps_; }
  std::uint64_t stale() const noexcept { return stale_; }
  std::uint64_t applied() const noexcept { return applied_; }

  template <typename Emit>
  Status on_diff(const DepthDiff& d, Tsc recv_tsc, Nanos local_ns, Emit&& emit) {
    if (!synced_) {
      if (buffer_.size() < kMaxBuffered) buffer_.push_back(d);
      if (!snapshot_requested_) {
        snapshot_requested_ = true;
        return Status::NeedSnapshot;
      }
      return Status::Buffered;
    }
    const Status st = apply(d, recv_tsc, local_ns, emit);
    if (st == Status::NeedSnapshot) {
      buffer_.push_back(d);  // first diff of the new continuous segment
      snapshot_requested_ = true;
    }
    return st;
  }

  // Applies a REST snapshot, then replays buffered diffs. Returns Applied
  // when the book is in sync, or NeedSnapshot if the snapshot could not be
  // joined to the stream (fetch another one).
  template <typename Emit>
  Status on_snapshot(const DepthSnapshot& s, Tsc recv_tsc, Nanos local_ns, Emit&& emit) {
    snapshot_requested_ = false;
    emit_snapshot(s, recv_tsc, local_ns, emit);
    last_id_ = s.last_update_id;
    synced_ = true;
    if (keep_mirror_) {
      mirror_.clear();
      for (const auto& l : s.bids) mirror_.apply(Side::Buy, l.px, l.qty);
      for (const auto& l : s.asks) mirror_.apply(Side::Sell, l.px, l.qty);
      mirror_.set_last_update_id(last_id_);
      mirror_.set_valid(true);
    }

    for (std::size_t i = 0; i < buffer_.size(); ++i) {
      if (apply(buffer_[i], recv_tsc, local_ns, emit) == Status::NeedSnapshot) {
        // keep the continuous tail from this diff on for the next snapshot
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(i));
        snapshot_requested_ = true;
        return Status::NeedSnapshot;
      }
    }
    buffer_.clear();
    return Status::Applied;
  }

 private:
  template <typename Emit>
  Status apply(const DepthDiff& d, Tsc recv_tsc, Nanos local_ns, Emit& emit) {
    if (d.last_id <= last_id_) {
      ++stale_;
      return Status::Stale;
    }
    if (d.first_id > last_id_ + 1) {
      ++gaps_;
      synced_ = false;
      MdEvent ev{};
      ev.type = MdType::BookReset;
      ev.flags = kFirstChunk | kLastChunk;
      ev.first_id = d.first_id;
      ev.last_id = last_id_;
      ev.exch_ns = d.exch_ns;
      ev.local_ns = local_ns;
      ev.recv_tsc = recv_tsc;
      emit(ev);
      mirror_.set_valid(false);
      return Status::NeedSnapshot;
    }
    emit_levels(MdType::BookDelta, d.first_id, d.last_id, d.exch_ns, d.bids, d.asks, recv_tsc, local_ns, emit);
    if (keep_mirror_) {
      for (const auto& l : d.bids) mirror_.apply(Side::Buy, l.px, l.qty);
      for (const auto& l : d.asks) mirror_.apply(Side::Sell, l.px, l.qty);
      mirror_.set_last_update_id(d.last_id);
    }
    last_id_ = d.last_id;
    ++applied_;
    return Status::Applied;
  }

  template <typename Emit>
  void emit_snapshot(const DepthSnapshot& s, Tsc recv_tsc, Nanos local_ns, Emit& emit) {
    emit_levels(MdType::BookSnapshot, s.last_update_id, s.last_update_id, 0, s.bids, s.asks, recv_tsc, local_ns,
                emit);
  }

  // Splits bid+ask level updates into fixed-size events. All chunks carry the
  // same ids; the first has kFirstChunk and the last kLastChunk (one event
  // with both flags when everything fits, including the empty case).
  template <typename Emit>
  static void emit_levels(MdType type, UpdateId first, UpdateId last, Nanos exch_ns, const std::vector<Level>& bids,
                          const std::vector<Level>& asks, Tsc recv_tsc, Nanos local_ns, Emit& emit) {
    MdEvent ev{};
    ev.type = type;
    ev.first_id = first;
    ev.last_id = last;
    ev.exch_ns = exch_ns;
    ev.local_ns = local_ns;
    ev.recv_tsc = recv_tsc;
    ev.flags = kFirstChunk;

    const std::size_t total = bids.size() + asks.size();
    std::size_t done = 0;
    auto flush = [&](bool last_chunk) {
      if (last_chunk) ev.flags |= kLastChunk;
      emit(ev);
      ev.flags = 0;
      ev.n_levels = 0;
    };
    auto add = [&](const Level& l, Side side) {
      LevelUpdate& u = ev.levels[ev.n_levels++];
      u.px = l.px;
      u.qty = l.qty;
      u.side = side;
      ++done;
      if (ev.n_levels == kMaxLevelsPerEvent) flush(done == total);
    };
    for (const auto& l : bids) add(l, Side::Buy);
    for (const auto& l : asks) add(l, Side::Sell);
    if (total == 0 || ev.n_levels > 0) flush(true);
  }

  bool keep_mirror_;
  bool synced_{false};
  bool snapshot_requested_{false};
  UpdateId last_id_{0};
  std::vector<DepthDiff> buffer_;  // only used while out of sync
  OrderBook mirror_;
  std::uint64_t gaps_{0}, stale_{0}, applied_{0}, forced_{0};
};

// Checks the streamed book against an independent REST snapshot.
//
// A REST snapshot is a point in the update-id sequence that rarely lands on a
// diff boundary. So the verifier builds a second book from the snapshot and
// rolls it forward with the same diffs the main book receives; at the first
// diff boundary where both books have the same update id, their top levels
// must be identical.
class BookVerifier {
 public:
  enum class Result { Pending, Match, Mismatch, Abandoned };

  explicit BookVerifier(Price tick_size) : book_(tick_size) {}

  bool active() const noexcept { return active_; }
  const std::string& detail() const noexcept { return detail_; }

  Result begin(const DepthSnapshot& s, const OrderBook& main, int depth) {
    depth_ = depth;
    detail_.clear();
    if (s.last_update_id < main.last_update_id()) {
      detail_ = "snapshot older than the stream position";
      return Result::Abandoned;
    }
    book_.clear();
    for (const auto& l : s.bids) book_.apply(Side::Buy, l.px, l.qty);
    for (const auto& l : s.asks) book_.apply(Side::Sell, l.px, l.qty);
    book_.set_last_update_id(s.last_update_id);
    if (s.last_update_id == main.last_update_id()) return compare(main);
    active_ = true;
    return Result::Pending;
  }

  // Call after `main` has applied diff `d`.
  Result on_applied(const DepthDiff& d, const OrderBook& main) {
    if (!active_) return Result::Pending;
    if (d.last_id <= book_.last_update_id()) return Result::Pending;
    if (d.first_id > book_.last_update_id() + 1) {
      active_ = false;
      detail_ = "verifier missed a diff";
      return Result::Abandoned;
    }
    for (const auto& l : d.bids) book_.apply(Side::Buy, l.px, l.qty);
    for (const auto& l : d.asks) book_.apply(Side::Sell, l.px, l.qty);
    book_.set_last_update_id(d.last_id);
    if (book_.last_update_id() != main.last_update_id()) return Result::Pending;
    active_ = false;
    return compare(main);
  }

  void cancel() noexcept { active_ = false; }

 private:
  Result compare(const OrderBook& main) {
    Level a[64], b[64];
    const std::size_t n = std::min<std::size_t>(static_cast<std::size_t>(depth_), 64);
    for (Side side : {Side::Buy, Side::Sell}) {
      const std::size_t na = main.top(side, a, n), nb = book_.top(side, b, n);
      for (std::size_t i = 0; i < std::max(na, nb); ++i) {
        const Level x = i < na ? a[i] : Level{0, 0};
        const Level y = i < nb ? b[i] : Level{0, 0};
        if (!(x == y)) {
          detail_ = std::string(to_string(side)) + " level " + std::to_string(i) + ": stream " +
                    std::string(FixedStr(x.px).view()) + "x" + std::string(FixedStr(x.qty).view()) + " vs rest " +
                    std::string(FixedStr(y.px).view()) + "x" + std::string(FixedStr(y.qty).view());
          return Result::Mismatch;
        }
      }
    }
    return Result::Match;
  }

  OrderBook book_;
  int depth_{20};
  bool active_{false};
  std::string detail_;
};

}  // namespace trade
