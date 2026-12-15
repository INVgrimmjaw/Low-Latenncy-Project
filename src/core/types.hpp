#pragma once
// Basic value types shared by every module.
//
// Prices and quantities are signed 64-bit fixed-point numbers with 8 decimal
// places (Binance's own precision), so 1 BTC == 100'000'000 and 0.01 USDT ==
// 1'000'000. Integer arithmetic keeps the hot path exact and free of floating
// point rounding.

#include <cmath>
#include <cstdint>

namespace trade {

using Price = std::int64_t;     // fixed-point, 1e-8 quote units per base unit
using Qty = std::int64_t;       // fixed-point, 1e-8 base units (signed for positions)
using Notional = std::int64_t;  // fixed-point, 1e-8 quote units
using OrderId = std::uint64_t;  // our client order id
using UpdateId = std::uint64_t; // exchange book update id
using Tsc = std::uint64_t;      // CPU timestamp-counter ticks
using Nanos = std::int64_t;     // nanoseconds (epoch or monotonic, see field docs)

// 128-bit integer for exact intermediate products (GCC/Clang extension).
__extension__ typedef __int128 i128;

inline constexpr int kScaleDigits = 8;
inline constexpr std::int64_t kScale = 100'000'000;
inline constexpr Price kNoPrice = 0;

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };

constexpr Side opposite(Side s) noexcept { return s == Side::Buy ? Side::Sell : Side::Buy; }
constexpr std::int64_t side_sign(Side s) noexcept { return s == Side::Buy ? 1 : -1; }
constexpr const char* to_string(Side s) noexcept { return s == Side::Buy ? "BUY" : "SELL"; }

// price * qty -> notional, exact via 128-bit intermediate (1e5 USD * 1e8 scale
// * 1 BTC * 1e8 scale overflows int64).
constexpr Notional notional(Price px, Qty qty) noexcept {
  return static_cast<Notional>((static_cast<i128>(px) * qty) / kScale);
}

// a * b / c with a 128-bit intermediate, truncating toward zero.
constexpr std::int64_t muldiv(std::int64_t a, std::int64_t b, std::int64_t c) noexcept {
  return static_cast<std::int64_t>((static_cast<i128>(a) * b) / c);
}

inline double to_double(std::int64_t fx) noexcept { return static_cast<double>(fx) / kScale; }
inline std::int64_t from_double(double v) noexcept { return std::llround(v * kScale); }

// Rounds down/up to a multiple of `step` (step > 0). Works for negatives too.
constexpr std::int64_t floor_to(std::int64_t v, std::int64_t step) noexcept {
  std::int64_t q = v / step;
  if ((v % step != 0) && (v < 0)) --q;
  return q * step;
}
constexpr std::int64_t ceil_to(std::int64_t v, std::int64_t step) noexcept {
  std::int64_t q = v / step;
  if ((v % step != 0) && (v > 0)) ++q;
  return q * step;
}

}  // namespace trade
