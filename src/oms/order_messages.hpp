#pragma once
// Messages between the engine and an order gateway (simulated or Binance).

#include <cstdint>
#include <cstring>
#include <string_view>

#include "core/spsc_queue.hpp"
#include "core/types.hpp"

namespace trade {

enum class ReqType : std::uint8_t {
  New,        // place order `id`
  Cancel,     // cancel order `id`
  Replace,    // cancel `cancel_id` and place `id` in one exchange request
  CancelAll,  // cancel every open order on the symbol (kill switch)
};

struct OrderRequest {
  ReqType type{ReqType::New};
  Side side{Side::Buy};
  std::uint8_t pad[6]{};
  OrderId id{0};
  OrderId cancel_id{0};
  Price px{0};
  Qty qty{0};
  Tsc decided_tsc{0};  // when the engine created the request
  Nanos sent_ns{0};    // engine clock when sent
};

enum class ExecType : std::uint8_t {
  Ack,             // order is live on the book
  Fill,            // partial or full fill (`qty` = this fill)
  Canceled,        // order is gone
  Rejected,        // new order refused
  CancelRejected,  // cancel refused (order already filled, or unknown)
  GatewayDown,     // connection to the exchange lost: order states are unknown
  Balance,         // the exchange's balance of the base asset (`qty`), for reconciliation
};

struct ExecReport {
  ExecType type{ExecType::Ack};
  Side side{Side::Buy};
  std::uint8_t recovered{0};  // Fill fetched after a reconnect, not received live
  std::uint8_t pad[5]{};
  OrderId id{0};
  std::uint64_t exch_order_id{0};
  Price px{0};       // fill price for Fill, order price otherwise
  Qty qty{0};        // this fill's quantity (Balance: the balance)
  Qty leaves{0};     // quantity still open after this report
  Notional fee{0};   // fee for this fill, in quote currency
  Qty fee_base{0};   // the part of the fee paid in the base asset, in base units (lowers the balance)
  Nanos exch_ns{0};  // exchange timestamp
  Tsc recv_tsc{0};   // when the gateway received it
  char reason[48]{};

  void set_reason(std::string_view r) noexcept {
    const std::size_t n = r.size() < sizeof(reason) - 1 ? r.size() : sizeof(reason) - 1;
    std::memcpy(reason, r.data(), n);
    reason[n] = '\0';
  }
};

using OrderQueue = SpscQueue<OrderRequest, 1024>;
using ExecQueue = SpscQueue<ExecReport, 4096>;

}  // namespace trade
