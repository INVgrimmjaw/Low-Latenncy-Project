#include "marketdata/binance_parse.hpp"

#include <cstring>

#include "core/decimal.hpp"
#include "simdjson.h"

namespace trade {

namespace od = simdjson::ondemand;

namespace {

// Thrown only on malformed decimals; simdjson throws simdjson_error for
// everything else. Both are caught at the top of each parse call.
struct BadNumber {};

std::int64_t fixed(std::string_view s) {
  std::int64_t v;
  if (!parse_fixed(s, v)) throw BadNumber{};
  return v;
}

std::int64_t fixed_field(od::object& obj, std::string_view key) {
  std::string_view s = obj[key].get_string().value();
  return fixed(s);
}

void parse_levels(od::array arr, std::vector<Level>& out) {
  out.clear();
  for (auto lvl : arr) {
    std::string_view parts[2];
    int k = 0;
    for (auto x : lvl.get_array()) {
      if (k < 2) parts[k] = x.get_string().value();
      ++k;
    }
    if (k < 2) throw BadNumber{};
    out.push_back(Level{fixed(parts[0]), fixed(parts[1])});
  }
}

constexpr Nanos kMsToNs = 1'000'000;

}  // namespace

struct BinanceParser::Impl {
  od::parser parser;
  explicit Impl(std::size_t max_bytes) : parser(max_bytes) {
    // allocate now, not on the first message; on failure simdjson allocates lazily
    [[maybe_unused]] const auto err = parser.allocate(max_bytes);
  }
};

BinanceParser::BinanceParser(std::size_t max_message_bytes)
    : impl_(std::make_unique<Impl>(max_message_bytes)), buf_(max_message_bytes + simdjson::SIMDJSON_PADDING) {}

BinanceParser::~BinanceParser() = default;

std::string_view BinanceParser::pad(std::string_view s) {
  if (s.size() + simdjson::SIMDJSON_PADDING > buf_.size()) buf_.resize(s.size() + simdjson::SIMDJSON_PADDING);
  std::memcpy(buf_.data(), s.data(), s.size());
  std::memset(buf_.data() + s.size(), 0, simdjson::SIMDJSON_PADDING);
  return {buf_.data(), s.size()};
}

StreamKind BinanceParser::parse_frame(std::string_view frame, DepthDiff& depth, BookTickerMsg& tob,
                                      TradeMsg& trade) {
  try {
    const std::string_view in = pad(frame);
    od::document doc = impl_->parser.iterate(simdjson::padded_string_view(in.data(), in.size(), buf_.size()));
    std::string_view stream = doc["stream"].get_string().value();
    od::object data = doc["data"].get_object().value();

    if (stream.find("@depth") != std::string_view::npos) {
      depth.exch_ns = data["E"].get_int64().value() * kMsToNs;
      depth.first_id = data["U"].get_uint64().value();
      depth.last_id = data["u"].get_uint64().value();
      parse_levels(data["b"].get_array().value(), depth.bids);
      parse_levels(data["a"].get_array().value(), depth.asks);
      return StreamKind::Depth;
    }
    if (stream.find("@bookTicker") != std::string_view::npos) {
      tob.update_id = data["u"].get_uint64().value();
      tob.tob.bid_px = fixed_field(data, "b");
      tob.tob.bid_qty = fixed_field(data, "B");
      tob.tob.ask_px = fixed_field(data, "a");
      tob.tob.ask_qty = fixed_field(data, "A");
      return StreamKind::BookTicker;
    }
    if (stream.find("@trade") != std::string_view::npos) {
      trade.exch_ns = data["E"].get_int64().value() * kMsToNs;
      trade.tick.trade_id = data["t"].get_uint64().value();
      trade.tick.px = fixed_field(data, "p");
      trade.tick.qty = fixed_field(data, "q");
      trade.trade_ns = data["T"].get_int64().value() * kMsToNs;
      // m = "buyer is the maker", so the taker (aggressor) was the seller
      trade.tick.aggressor = data["m"].get_bool().value() ? Side::Sell : Side::Buy;
      return StreamKind::Trade;
    }
    return StreamKind::Other;
  } catch (const simdjson::simdjson_error& e) {
    last_error_ = e.what();
  } catch (const BadNumber&) {
    last_error_ = "malformed decimal";
  }
  return StreamKind::Error;
}

bool BinanceParser::parse_snapshot(std::string_view body, DepthSnapshot& out) {
  try {
    const std::string_view in = pad(body);
    od::document doc = impl_->parser.iterate(simdjson::padded_string_view(in.data(), in.size(), buf_.size()));
    out.last_update_id = doc["lastUpdateId"].get_uint64().value();
    parse_levels(doc["bids"].get_array().value(), out.bids);
    parse_levels(doc["asks"].get_array().value(), out.asks);
    return true;
  } catch (const simdjson::simdjson_error& e) {
    last_error_ = e.what();
  } catch (const BadNumber&) {
    last_error_ = "malformed decimal";
  }
  return false;
}

}  // namespace trade
