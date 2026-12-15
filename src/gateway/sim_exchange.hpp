#pragma once
// Simulated exchange for backtests and live paper trading.
//
// Fill model (deliberately conservative):
//   - Orders reach the exchange `latency` after they are sent, and every
//     report reaches the engine `latency` after the exchange produces it.
//   - On arrival a post-only order that would cross the book is rejected,
//     like Binance LIMIT_MAKER. Otherwise it joins the back of the queue:
//     queue_ahead = quantity already resting at that price.
//   - Only trades fill resting orders. A trade *through* our price fills the
//     whole order; a trade *at* our price first eats the queue ahead of us.
//     Cancellations by others are assumed to be behind us (never shrink the
//     queue), which under-estimates fills.
//   - Maker fee is charged on every fill.
// Everything is driven by event timestamps, so a backtest is deterministic.

#include <array>
#include <cstdint>
#include <vector>

#include "core/types.hpp"
#include "marketdata/md_events.hpp"
#include "marketdata/order_book.hpp"
#include "oms/order_messages.hpp"

namespace trade {

struct SimConfig {
  Nanos latency_ns{50'000'000};    // one way
  std::int64_t maker_fee_ppm{1000};  // parts per million of notional (10 bps = 1000)
};

template <typename T, std::size_t N>
class FifoRing {
 public:
  bool push(const T& v) noexcept {
    if (tail_ - head_ == N) return false;
    buf_[tail_++ % N] = v;
    return true;
  }
  bool empty() const noexcept { return head_ == tail_; }
  const T& front() const noexcept { return buf_[head_ % N]; }
  void pop() noexcept { ++head_; }

 private:
  std::array<T, N> buf_{};
  std::size_t head_{0}, tail_{0};
};

class SimExchange {
 public:
  explicit SimExchange(const SimConfig& c) : cfg_(c) { resting_.reserve(64); }

  void send(const OrderRequest& r, Nanos now) noexcept {
    if (!inflight_.push(InFlight{now + cfg_.latency_ns, r})) ++dropped_;
  }

  // Feed every market-data event, after the engine has applied it to `book`.
  void on_market_data(const MdEvent& e, const OrderBook& book, Nanos now) noexcept {
    if (e.type == MdType::TopOfBook) {
      tob_ = e.tob;
      tob_id_ = e.last_id;
    } else if (e.type == MdType::BookReset) {
      tob_id_ = 0;
    }
    process_arrivals(now, book);
    if (e.type == MdType::Trade) on_trade(e.trade, now);
  }

  // Delivers reports whose arrival time has come. f(const ExecReport&).
  template <typename F>
  void poll(Nanos now, const OrderBook& book, F&& f) {
    process_arrivals(now, book);
    while (!outbox_.empty() && outbox_.front().at <= now) {
      const ExecReport rep = outbox_.front().rep;
      outbox_.pop();
      f(rep);
    }
  }

  std::size_t resting() const noexcept { return resting_.size(); }
  std::uint64_t fills() const noexcept { return fills_; }
  std::uint64_t dropped() const noexcept { return dropped_; }

 private:
  struct Resting {
    OrderId id;
    Side side;
    Price px;
    Qty leaves;
    Qty queue_ahead;
  };
  struct InFlight {
    Nanos at;
    OrderRequest req;
  };
  struct Outgoing {
    Nanos at;
    ExecReport rep;
  };

  void process_arrivals(Nanos now, const OrderBook& book) noexcept {
    while (!inflight_.empty() && inflight_.front().at <= now) {
      const InFlight f = inflight_.front();
      inflight_.pop();
      arrive(f.req, f.at, book);
    }
  }

  void arrive(const OrderRequest& r, Nanos t, const OrderBook& book) noexcept {
    switch (r.type) {
      case ReqType::New: place(r.id, r.side, r.px, r.qty, t, book); break;
      case ReqType::Cancel: cancel(r.id, t, "unknown order"); break;
      case ReqType::Replace:
        if (find(r.cancel_id) == resting_.end()) {
          report_simple(ExecType::CancelRejected, r.cancel_id, r.side, t, "cancel failed: order not open");
          report_simple(ExecType::Rejected, r.id, r.side, t, "replace aborted: cancel failed");
        } else {
          cancel(r.cancel_id, t, "");
          place(r.id, r.side, r.px, r.qty, t, book);
        }
        break;
      case ReqType::CancelAll:
        for (const auto& o : resting_) report_simple(ExecType::Canceled, o.id, o.side, t, "cancel all");
        resting_.clear();
        break;
    }
  }

  // Best price on a side: bookTicker when it is newer than the depth book
  // (it leads the 100 ms depth stream), otherwise the depth book.
  bool tob_fresh(const OrderBook& book) const noexcept { return tob_id_ != 0 && tob_id_ > book.last_update_id(); }
  Price best(Side s, const OrderBook& book) const noexcept {
    if (tob_fresh(book)) return s == Side::Buy ? tob_.bid_px : tob_.ask_px;
    return s == Side::Buy ? book.best_bid() : book.best_ask();
  }
  Qty resting_at(Side s, Price px, const OrderBook& book) const noexcept {
    if (tob_fresh(book) && px == best(s, book)) return s == Side::Buy ? tob_.bid_qty : tob_.ask_qty;
    return book.qty_at(s, px);
  }

  void place(OrderId id, Side side, Price px, Qty qty, Nanos t, const OrderBook& book) noexcept {
    const Price opp = best(opposite(side), book);
    const bool crosses = opp != kNoPrice && (side == Side::Buy ? px >= opp : px <= opp);
    if (crosses) {
      report_simple(ExecType::Rejected, id, side, t, "post-only order would cross");
      return;
    }
    resting_.push_back(Resting{id, side, px, qty, resting_at(side, px, book)});
    ExecReport rep{};
    rep.type = ExecType::Ack;
    rep.id = id;
    rep.exch_order_id = id;
    rep.side = side;
    rep.px = px;
    rep.leaves = qty;
    rep.exch_ns = t;
    out(rep, t);
  }

  void cancel(OrderId id, Nanos t, const char* missing_reason) noexcept {
    auto it = find(id);
    if (it == resting_.end()) {
      if (missing_reason[0] != '\0') report_simple(ExecType::CancelRejected, id, Side::Buy, t, missing_reason);
      return;
    }
    report_simple(ExecType::Canceled, id, it->side, t, "");
    resting_.erase(it);
  }

  void on_trade(const TradeTick& tr, Nanos t) noexcept {
    for (std::size_t i = 0; i < resting_.size();) {
      Resting& o = resting_[i];
      Qty fill = 0;
      // a buy rests on the bid: it is hit by sell aggressors (and vice versa)
      if (tr.aggressor != o.side) {
        const bool through = o.side == Side::Buy ? tr.px < o.px : tr.px > o.px;
        if (through) {
          fill = o.leaves;
        } else if (tr.px == o.px) {
          o.queue_ahead -= tr.qty;
          if (o.queue_ahead < 0) {
            fill = std::min(o.leaves, -o.queue_ahead);
            o.queue_ahead = 0;
          }
        }
      }
      if (fill > 0) {
        o.leaves -= fill;
        ++fills_;
        ExecReport rep{};
        rep.type = ExecType::Fill;
        rep.id = o.id;
        rep.exch_order_id = o.id;
        rep.side = o.side;
        rep.px = o.px;  // maker fills at its own price
        rep.qty = fill;
        rep.leaves = o.leaves;
        rep.fee = muldiv(notional(o.px, fill), cfg_.maker_fee_ppm, 1'000'000);
        rep.exch_ns = t;
        out(rep, t);
        if (o.leaves == 0) {
          resting_.erase(resting_.begin() + static_cast<std::ptrdiff_t>(i));
          continue;
        }
      }
      ++i;
    }
  }

  std::vector<Resting>::iterator find(OrderId id) noexcept {
    for (auto it = resting_.begin(); it != resting_.end(); ++it)
      if (it->id == id) return it;
    return resting_.end();
  }

  void report_simple(ExecType type, OrderId id, Side side, Nanos t, const char* reason) noexcept {
    ExecReport rep{};
    rep.type = type;
    rep.id = id;
    rep.side = side;
    rep.exch_ns = t;
    rep.set_reason(reason);
    out(rep, t);
  }

  void out(const ExecReport& rep, Nanos t) noexcept {
    if (!outbox_.push(Outgoing{t + cfg_.latency_ns, rep})) ++dropped_;
  }

  SimConfig cfg_;
  TopOfBook tob_{};
  UpdateId tob_id_{0};
  std::vector<Resting> resting_;
  FifoRing<InFlight, 1024> inflight_;
  FifoRing<Outgoing, 4096> outbox_;
  std::uint64_t fills_{0};
  std::uint64_t dropped_{0};
};

}  // namespace trade
