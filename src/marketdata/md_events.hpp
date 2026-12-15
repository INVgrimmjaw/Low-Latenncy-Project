#pragma once
// Normalized market-data events passed from the market-data thread to the
// engine (and recorder) through SPSC queues. Fixed-size and trivially
// copyable, so a queue push is one memcpy.

#include <cstddef>
#include <cstdint>

#include "core/spsc_queue.hpp"
#include "core/types.hpp"

namespace trade {

struct Level {
  Price px;
  Qty qty;
  friend bool operator==(const Level&, const Level&) = default;
};

struct LevelUpdate {
  Price px;
  Qty qty;  // 0 = remove the level
  Side side;
  std::uint8_t pad[7];
};

struct TopOfBook {
  Price bid_px;
  Qty bid_qty;
  Price ask_px;
  Qty ask_qty;
};

struct TradeTick {
  Price px;
  Qty qty;
  std::uint64_t trade_id;
  Side aggressor;  // side of the taker
  std::uint8_t pad[7];
};

enum class MdType : std::uint8_t {
  None = 0,
  BookSnapshot = 1,  // chunked; kFirstChunk clears the book, kLastChunk makes it valid
  BookDelta = 2,     // chunked; the book is consistent again after kLastChunk
  BookReset = 3,     // sequence gap or disconnect: book is invalid until the next snapshot
  TopOfBook = 4,     // best bid/ask (Binance bookTicker), faster than depth diffs
  Trade = 5,
};

inline constexpr std::uint8_t kFirstChunk = 1;
inline constexpr std::uint8_t kLastChunk = 2;
inline constexpr std::size_t kMaxLevelsPerEvent = 20;

struct MdEvent {
  MdType type;
  std::uint8_t flags;
  std::uint16_t n_levels;
  std::uint32_t pad;
  UpdateId first_id;  // depth: U, snapshot: lastUpdateId, bookTicker: u
  UpdateId last_id;   // depth: u, snapshot: lastUpdateId, bookTicker: u
  Nanos exch_ns;      // exchange event time, epoch ns (0 if the stream has none)
  Nanos local_ns;     // local wall clock when received, epoch ns (drives the sim clock)
  Tsc recv_tsc;       // TSC when the frame came off the socket
  Tsc publish_tsc;    // TSC when the event was handed to the engine queue
  union {
    TopOfBook tob;
    TradeTick trade;
    LevelUpdate levels[kMaxLevelsPerEvent];
  };

  // Bytes actually used (header + the populated part of the payload); the
  // recorder writes only these.
  std::size_t used_bytes() const noexcept {
    constexpr std::size_t header = offsetof(MdEvent, tob);
    switch (type) {
      case MdType::BookSnapshot:
      case MdType::BookDelta: return header + n_levels * sizeof(LevelUpdate);
      case MdType::TopOfBook: return header + sizeof(TopOfBook);
      case MdType::Trade: return header + sizeof(TradeTick);
      default: return header;
    }
  }
};

static_assert(sizeof(LevelUpdate) == 24);
static_assert(offsetof(MdEvent, tob) == 56);

inline constexpr std::size_t kMdQueueSize = 8192;
using MdQueue = SpscQueue<MdEvent, kMdQueueSize>;

}  // namespace trade
