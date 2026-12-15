#pragma once
// Parses Binance Spot market-data JSON (combined-stream frames and the REST
// depth snapshot) with simdjson. Output containers are reused between calls,
// so parsing allocates nothing once warmed up.

#include <memory>
#include <string_view>
#include <vector>

#include "core/types.hpp"
#include "marketdata/md_events.hpp"

namespace trade {

struct DepthDiff {
  UpdateId first_id{0};  // U
  UpdateId last_id{0};   // u
  Nanos exch_ns{0};      // E
  std::vector<Level> bids;
  std::vector<Level> asks;
};

struct DepthSnapshot {
  UpdateId last_update_id{0};
  std::vector<Level> bids;  // best first, as Binance sends them
  std::vector<Level> asks;
};

struct BookTickerMsg {
  UpdateId update_id{0};
  TopOfBook tob{};
};

struct TradeMsg {
  Nanos exch_ns{0};   // event time E
  Nanos trade_ns{0};  // trade time T
  TradeTick tick{};
};

enum class StreamKind { Depth, BookTicker, Trade, Other, Error };

class BinanceParser {
 public:
  explicit BinanceParser(std::size_t max_message_bytes = 4 << 20);
  ~BinanceParser();
  BinanceParser(const BinanceParser&) = delete;
  BinanceParser& operator=(const BinanceParser&) = delete;

  // Parses one combined-stream frame {"stream":"...","data":{...}} and fills
  // the output that matches the stream type.
  StreamKind parse_frame(std::string_view frame, DepthDiff& depth, BookTickerMsg& tob, TradeMsg& trade);

  // Parses the body of GET /api/v3/depth.
  bool parse_snapshot(std::string_view body, DepthSnapshot& out);

  const char* last_error() const noexcept { return last_error_; }

 private:
  std::string_view pad(std::string_view s);

  struct Impl;  // holds the simdjson parser (kept out of this header)
  std::unique_ptr<Impl> impl_;
  std::vector<char> buf_;  // copy of the input with simdjson's required padding
  const char* last_error_{""};
};

}  // namespace trade
