#pragma once
// What the gateway keeps to recover fills missed while it was disconnected.
//
// Execution reports arrive on the user-data stream in order, and Binance trade
// ids increase per symbol. So once the gateway has seen trade T, every trade
// after T that it has not seen happened while the stream was down. After a
// reconnect it cancels all orders (no new fills can happen), asks for
// `myTrades` from T+1, and turns each one into a Fill report.
//
// myTrades gives the exchange's order id but not our client order id, so the
// tracker also remembers exchange id -> our id for recent orders. A trade on an
// order it does not know still updates the position (id 0): this assumes the
// account is used by this program only, which the balance check confirms.
//
// Pure logic, no I/O: unit-tested directly.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "gateway/binance_ws_api.hpp"
#include "oms/order_messages.hpp"

namespace trade {

class FillTracker {
 public:
  static constexpr std::size_t kOrders = 4096;  // recent orders remembered

  void on_order(std::uint64_t exch_id, OrderId id) noexcept {
    if (exch_id == 0 || id == 0) return;
    ring_[next_ % kOrders] = Entry{exch_id, id};
    ++next_;
  }

  // Our id for an exchange order id, 0 if unknown. Newest entries first.
  OrderId order_for(std::uint64_t exch_id) const noexcept {
    const std::size_t n = std::min(next_, kOrders);
    for (std::size_t k = 1; k <= n; ++k) {
      const Entry& e = ring_[(next_ - k) % kOrders];
      if (e.exch_id == exch_id) return e.id;
    }
    return 0;
  }

  // A trade seen live. Returns false if it was already seen (or recovered).
  bool on_trade(std::int64_t trade_id) noexcept {
    if (trade_id <= last_trade_id_) return false;
    last_trade_id_ = trade_id;
    return true;
  }

  std::int64_t last_trade_id() const noexcept { return last_trade_id_; }

  // Emits a Fill report for every trade not seen yet, oldest first. Returns how many.
  template <typename F>
  std::size_t recover(std::vector<MyTrade> trades, F&& emit) {
    std::sort(trades.begin(), trades.end(), [](const MyTrade& a, const MyTrade& b) { return a.trade_id < b.trade_id; });
    std::size_t n = 0;
    for (const MyTrade& t : trades) {
      if (!on_trade(t.trade_id)) continue;
      ExecReport r{};
      r.type = ExecType::Fill;
      r.recovered = 1;
      r.id = order_for(t.exch_order_id);
      r.exch_order_id = t.exch_order_id;
      r.side = t.side;
      r.px = t.px;
      r.qty = t.qty;
      r.fee = t.fee;
      r.fee_base = t.fee_base;
      r.exch_ns = t.time_ms * 1'000'000;
      r.set_reason("missed while disconnected");
      emit(r);
      ++n;
    }
    return n;
  }

 private:
  struct Entry {
    std::uint64_t exch_id{0};
    OrderId id{0};
  };
  std::array<Entry, kOrders> ring_{};
  std::size_t next_{0};
  std::int64_t last_trade_id_{0};
};

}  // namespace trade
