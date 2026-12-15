#pragma once
// Price-ladder order book for one symbol.
//
// Each side is an array indexed directly by price tick (circular, 262,144
// ticks), so setting or clearing a level is O(1) wherever it sits in the
// book. A bitmap of occupied ticks (one bit per tick) finds the next best
// price after the best level is removed with a few count-zero instructions.
//
// The window covers +/-131,071 ticks around the best price (about +/-$1,310,
// or 2.8%, for BTCUSDT at a 0.01 tick; +/-$327 proved too narrow when BTC
// moved $700 in an hour). A new level outside it is not stored: it is far
// from anything a market maker quotes. A level that is already stored always
// takes its updates, removals included, wherever the market is: otherwise a
// removal that arrives while the market is briefly more than a window away is
// lost, and the dead level resurfaces when the price comes back (seen live on
// 14 Dec 2026 as a crossed book). Slots are tagged with their full price, so
// an entry from a whole ring lap away is recognized and discarded instead of
// being mistaken for a nearby level.
//
// The first version used sorted arrays: a deep insert or delete shifted up
// to 1,000 levels (~0.35 us each), which showed up as a 10 us p90 on depth
// diffs. Here every update costs the same few nanoseconds.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "core/types.hpp"
#include "marketdata/md_events.hpp"

namespace trade {

class OrderBook {
 public:
  static constexpr std::size_t kTicks = 1 << 18;  // ladder size per side (4 MB of slots)
  static constexpr std::int64_t kHalf = kTicks / 2;

  explicit OrderBook(Price tick_size) : tick_(tick_size > 0 ? tick_size : 1) {
    for (auto& s : sides_) {
      s.slots.assign(kTicks, Level{0, 0});
      s.bits.assign(kTicks / 64, 0);
    }
  }

  void clear() noexcept {
    for (auto& s : sides_) {
      // a slot means nothing unless its bit is set, so wiping the 32 KB
      // bitmap empties the side; the 4 MB of slots are left as they are
      std::fill(s.bits.begin(), s.bits.end(), 0);
      s.count = 0;
      s.best = kNoPrice;
    }
    last_update_id_ = 0;
    valid_ = false;
  }

  // Sets the quantity at a price level; qty == 0 removes it (removing a level
  // that does not exist is a no-op, as Binance specifies).
  void apply(Side side, Price px, Qty qty) noexcept {
    if (px <= 0 || px % tick_ != 0) {
      ++ignored_;
      return;
    }
    S& s = sides_[idx(side)];
    const std::size_t i = slot_of(px);
    Level& slot = s.slots[i];
    const bool occupied = test(s, i);
    const bool same = occupied && slot.px == px;
    if (!same && !in_window(px)) {  // only new far-away levels are dropped
      ++ignored_;
      return;
    }

    if (qty == 0) {
      if (!same) return;
      clear_slot(s, i);
      --s.count;
      if (px == s.best) s.best = find_next(side, px);
      return;
    }
    if (!occupied) {
      set(s, i);
      ++s.count;
    } else if (!same) {
      // stale level from a full window away: replace it in place
    }
    slot.px = px;
    slot.qty = qty;
    if (s.best == kNoPrice || better(side, px, s.best)) s.best = px;
  }

  void apply(const LevelUpdate& u) noexcept { apply(u.side, u.px, u.qty); }

  Price best_bid() const noexcept { return sides_[0].best; }
  Price best_ask() const noexcept { return sides_[1].best; }
  Qty best_bid_qty() const noexcept { return qty_at(Side::Buy, sides_[0].best); }
  Qty best_ask_qty() const noexcept { return qty_at(Side::Sell, sides_[1].best); }

  Qty qty_at(Side side, Price px) const noexcept {
    if (px <= 0 || px % tick_ != 0) return 0;
    const S& s = sides_[idx(side)];
    const std::size_t i = slot_of(px);
    return test(s, i) && s.slots[i].px == px ? s.slots[i].qty : 0;
  }

  // Number of occupied levels (may include stale far-away entries).
  std::size_t depth(Side side) const noexcept { return sides_[idx(side)].count; }

  // Copies up to n best levels (best first) into out; returns how many.
  std::size_t top(Side side, Level* out, std::size_t n) const noexcept {
    std::size_t k = 0;
    for (Price p = best(side); p != kNoPrice && k < n; p = find_next_const(side, p)) out[k++] = Level{p, qty_at(side, p)};
    return k;
  }

  // i-th best level (0 = best), or {0, 0} if the side has fewer levels.
  Level level(Side side, std::size_t i) const noexcept {
    Price p = best(side);
    for (std::size_t k = 0; k < i && p != kNoPrice; ++k) p = find_next_const(side, p);
    return p == kNoPrice ? Level{0, 0} : Level{p, qty_at(side, p)};
  }

  bool crossed() const noexcept {
    return best_bid() != kNoPrice && best_ask() != kNoPrice && best_bid() >= best_ask();
  }

  bool valid() const noexcept { return valid_; }
  void set_valid(bool v) noexcept { valid_ = v; }
  UpdateId last_update_id() const noexcept { return last_update_id_; }
  void set_last_update_id(UpdateId id) noexcept { last_update_id_ = id; }
  Price tick_size() const noexcept { return tick_; }
  std::uint64_t ignored() const noexcept { return ignored_; }

 private:
  struct S {
    std::vector<Level> slots;         // slot i holds the level whose tick index maps to i
    std::vector<std::uint64_t> bits;  // occupancy bitmap
    std::size_t count{0};
    Price best{kNoPrice};
  };

  static constexpr std::size_t idx(Side s) noexcept { return s == Side::Buy ? 0 : 1; }
  static constexpr bool better(Side s, Price a, Price b) noexcept { return s == Side::Buy ? a > b : a < b; }

  std::size_t slot_of(Price px) const noexcept { return static_cast<std::size_t>(px / tick_) & (kTicks - 1); }
  static bool test(const S& s, std::size_t i) noexcept { return (s.bits[i >> 6] >> (i & 63)) & 1; }
  static void set(S& s, std::size_t i) noexcept { s.bits[i >> 6] |= 1ULL << (i & 63); }
  static void clear_slot(S& s, std::size_t i) noexcept {
    s.bits[i >> 6] &= ~(1ULL << (i & 63));
    s.slots[i] = Level{0, 0};
  }

  Price best(Side side) const noexcept { return sides_[idx(side)].best; }

  // Accept prices within kHalf-1 ticks of the current best (either side).
  bool in_window(Price px) const noexcept {
    Price anchor = sides_[0].best != kNoPrice ? sides_[0].best : sides_[1].best;
    if (anchor == kNoPrice) return true;
    const Price d = px > anchor ? px - anchor : anchor - px;
    return d / tick_ < kHalf - 1;
  }

  // Next worse occupied price after `from` on a side (bids: lower, asks:
  // higher), skipping and purging stale slots. kNoPrice if none in window.
  Price find_next(Side side, Price from) noexcept {
    S& s = sides_[idx(side)];
    for (;;) {
      const Price p = scan(side, s, from);
      if (p == kNoPrice) return kNoPrice;
      const std::size_t i = slot_of(p);
      if (s.slots[i].px == p) return p;
      clear_slot(s, i);  // stale entry from another lap of the ring
      --s.count;
      from = p;
    }
  }

  Price find_next_const(Side side, Price from) const noexcept {
    const S& s = sides_[idx(side)];
    for (;;) {
      const Price p = scan(side, s, from);
      if (p == kNoPrice) return kNoPrice;
      if (s.slots[slot_of(p)].px == p) return p;
      from = p;
    }
  }

  // Bitmap walk from `from` (exclusive) toward worse prices, at most kHalf ticks.
  Price scan(Side side, const S& s, Price from) const noexcept {
    const std::size_t start = slot_of(from);
    std::int64_t walked = 0;
    if (side == Side::Buy) {  // decreasing index
      std::size_t i = (start - 1) & (kTicks - 1);
      while (walked < kHalf) {
        const std::size_t w = i >> 6;
        const unsigned b = i & 63;
        const std::uint64_t word = s.bits[w] & (b == 63 ? ~0ULL : ((1ULL << (b + 1)) - 1));
        if (word != 0) {
          const unsigned hi = 63u - static_cast<unsigned>(std::countl_zero(word));
          walked += static_cast<std::int64_t>(b - hi);
          if (walked >= kHalf) return kNoPrice;
          return from - (walked + 1) * tick_;
        }
        walked += static_cast<std::int64_t>(b) + 1;
        i = ((w == 0 ? kTicks / 64 : w) - 1) * 64 + 63;
      }
    } else {  // increasing index
      std::size_t i = (start + 1) & (kTicks - 1);
      while (walked < kHalf) {
        const std::size_t w = i >> 6;
        const unsigned b = i & 63;
        const std::uint64_t word = s.bits[w] & (~0ULL << b);
        if (word != 0) {
          const unsigned lo = static_cast<unsigned>(std::countr_zero(word));
          walked += static_cast<std::int64_t>(lo - b);
          if (walked >= kHalf) return kNoPrice;
          return from + (walked + 1) * tick_;
        }
        walked += 64 - static_cast<std::int64_t>(b);
        i = ((w + 1) % (kTicks / 64)) * 64;
      }
    }
    return kNoPrice;
  }

  Price tick_;
  S sides_[2];
  UpdateId last_update_id_{0};
  bool valid_{false};
  std::uint64_t ignored_{0};
};

}  // namespace trade
