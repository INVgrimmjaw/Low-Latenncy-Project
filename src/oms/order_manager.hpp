#pragma once
// Order state machine and O(1) order lookup.
//
//   PendingNew --ack--> New --fill--> PartiallyFilled --fill--> Filled
//        |               |                  |
//        |               +--cancel req--> PendingCancel --canceled--> Canceled
//        +--reject--> Rejected              (cancel rejected -> back to previous state)
//
// Order ids encode their pool slot in the low bits: id = (sequence << bits) |
// slot. Lookup is one mask plus an id comparison, and ids still increase
// monotonically. Orders leave the pool as soon as they reach a terminal
// state; late reports for them find nothing and are ignored.

#include <bit>
#include <cstdint>

#include "core/object_pool.hpp"
#include "core/types.hpp"

namespace trade {

enum class OrdStatus : std::uint8_t { PendingNew, New, PartiallyFilled, Filled, PendingCancel, Canceled, Rejected };

constexpr const char* to_string(OrdStatus s) noexcept {
  switch (s) {
    case OrdStatus::PendingNew: return "PendingNew";
    case OrdStatus::New: return "New";
    case OrdStatus::PartiallyFilled: return "PartiallyFilled";
    case OrdStatus::Filled: return "Filled";
    case OrdStatus::PendingCancel: return "PendingCancel";
    case OrdStatus::Canceled: return "Canceled";
    case OrdStatus::Rejected: return "Rejected";
  }
  return "?";
}

struct Order {
  OrderId id{0};
  std::uint64_t exch_id{0};
  Side side{Side::Buy};
  OrdStatus status{OrdStatus::PendingNew};
  OrdStatus before_cancel{OrdStatus::New};
  Price px{0};
  Qty qty{0};
  Qty filled{0};
  Nanos created_ns{0};

  Qty leaves() const noexcept { return qty - filled; }
};

template <std::uint32_t N = 256>
class OrderManager {
  static_assert(std::has_single_bit(N), "pool size must be a power of two");
  static constexpr int kSlotBits = std::countr_zero(N);
  static constexpr OrderId kSlotMask = N - 1;

 public:
  // Creates a PendingNew order. Returns nullptr if too many orders are live.
  Order* create(Side side, Price px, Qty qty, Nanos now) noexcept {
    const std::uint32_t slot = pool_.allocate();
    if (slot == decltype(pool_)::kInvalid) return nullptr;
    Order& o = pool_[slot];
    o.id = (next_seq_++ << kSlotBits) | slot;
    o.side = side;
    o.px = px;
    o.qty = qty;
    o.status = OrdStatus::PendingNew;
    o.created_ns = now;
    open_qty_[idx(side)] += qty;
    return &o;
  }

  Order* find(OrderId id) noexcept {
    if (id == 0) return nullptr;
    Order& o = pool_[static_cast<std::uint32_t>(id & kSlotMask)];
    return o.id == id ? &o : nullptr;
  }

  void on_ack(Order& o, std::uint64_t exch_id) noexcept {
    o.exch_id = exch_id;
    if (o.status == OrdStatus::PendingNew) o.status = OrdStatus::New;
    else if (o.status == OrdStatus::PendingCancel && o.before_cancel == OrdStatus::PendingNew)
      o.before_cancel = OrdStatus::New;
  }

  // Applies a fill. Returns true if the order is now fully filled (and released).
  bool on_fill(Order& o, Qty qty) noexcept {
    if (qty > o.leaves()) qty = o.leaves();
    o.filled += qty;
    open_qty_[idx(o.side)] -= qty;
    if (o.filled >= o.qty) {
      o.status = OrdStatus::Filled;
      release(o);
      return true;
    }
    if (o.status == OrdStatus::PendingCancel) o.before_cancel = OrdStatus::PartiallyFilled;
    else o.status = OrdStatus::PartiallyFilled;
    return false;
  }

  // Marks the order PendingCancel. Only orders the exchange has acknowledged
  // can be cancelled (it cannot cancel what it has not seen yet).
  bool request_cancel(Order& o) noexcept {
    if (o.status != OrdStatus::New && o.status != OrdStatus::PartiallyFilled) return false;
    o.before_cancel = o.status;
    o.status = OrdStatus::PendingCancel;
    return true;
  }

  void on_canceled(Order& o) noexcept {
    o.status = OrdStatus::Canceled;
    finish(o);
  }

  void on_rejected(Order& o) noexcept {
    o.status = OrdStatus::Rejected;
    finish(o);
  }

  void on_cancel_rejected(Order& o) noexcept {
    if (o.status == OrdStatus::PendingCancel) o.status = o.before_cancel;
  }

  // Open (unfilled) quantity of live orders on a side, including PendingNew
  // and PendingCancel: what could still fill.
  Qty open_qty(Side s) const noexcept { return open_qty_[idx(s)]; }
  std::uint32_t live_count() const noexcept { return pool_.in_use(); }

  template <typename F>
  void for_each_live(F&& f) {
    for (std::uint32_t i = 0; i < N; ++i)
      if (pool_[i].id != 0) f(pool_[i]);
  }

 private:
  static constexpr std::size_t idx(Side s) noexcept { return s == Side::Buy ? 0 : 1; }

  void finish(Order& o) noexcept {
    open_qty_[idx(o.side)] -= o.leaves();
    release(o);
  }

  void release(Order& o) noexcept {
    const auto slot = static_cast<std::uint32_t>(o.id & kSlotMask);
    o.id = 0;  // stale ids no longer match this slot
    pool_.release(slot);
  }

  ObjectPool<Order, N> pool_;
  OrderId next_seq_{1};
  Qty open_qty_[2]{0, 0};
};

}  // namespace trade
