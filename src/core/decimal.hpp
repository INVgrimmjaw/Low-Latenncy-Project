#pragma once
// Allocation-free conversion between decimal strings and fixed-point integers.
// Binance sends every price and quantity as a string such as "43123.45000000";
// parsing it straight to int64 avoids strtod, locale lookups and rounding.

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "core/types.hpp"

namespace trade {

// Parses "[-]digits[.digits]" into a fixed-point value with kScaleDigits
// decimals. Fractional digits beyond kScaleDigits are accepted only if they
// are zeros. Returns false (and leaves `out` untouched) on malformed input or
// overflow.
constexpr bool parse_fixed(std::string_view s, std::int64_t& out) noexcept {
  std::size_t i = 0;
  const std::size_t n = s.size();
  bool neg = false;
  if (i < n && (s[i] == '-' || s[i] == '+')) {
    neg = s[i] == '-';
    ++i;
  }
  if (i == n) return false;

  constexpr std::uint64_t kMaxInt = static_cast<std::uint64_t>(INT64_MAX) / kScale;
  std::uint64_t int_part = 0;
  std::size_t int_digits = 0;
  while (i < n && s[i] >= '0' && s[i] <= '9') {
    int_part = int_part * 10 + static_cast<std::uint64_t>(s[i] - '0');
    if (int_part > kMaxInt) return false;
    ++i;
    ++int_digits;
  }

  std::uint64_t frac = 0;
  int frac_digits = 0;
  if (i < n && s[i] == '.') {
    ++i;
    std::size_t start = i;
    while (i < n && s[i] >= '0' && s[i] <= '9') {
      if (frac_digits < kScaleDigits) {
        frac = frac * 10 + static_cast<std::uint64_t>(s[i] - '0');
        ++frac_digits;
      } else if (s[i] != '0') {
        return false;  // would lose precision
      }
      ++i;
    }
    if (i == start && int_digits == 0) return false;  // "." or "-."
  } else if (int_digits == 0) {
    return false;
  }
  if (i != n) return false;  // trailing garbage

  for (int d = frac_digits; d < kScaleDigits; ++d) frac *= 10;
  const std::uint64_t mag = int_part * static_cast<std::uint64_t>(kScale) + frac;
  if (mag > static_cast<std::uint64_t>(INT64_MAX)) return false;
  out = neg ? -static_cast<std::int64_t>(mag) : static_cast<std::int64_t>(mag);
  return true;
}

// Writes `v` as a decimal string with trailing fractional zeros trimmed
// ("43123.45", "0.0001", "100"). `out` must hold at least 32 chars. Returns
// the number of characters written (no terminator).
inline std::size_t format_fixed(std::int64_t v, char* out) noexcept {
  char tmp[32];
  std::size_t len = 0;
  std::uint64_t mag = v < 0 ? static_cast<std::uint64_t>(-(v + 1)) + 1 : static_cast<std::uint64_t>(v);
  std::uint64_t ip = mag / static_cast<std::uint64_t>(kScale);
  std::uint64_t fp = mag % static_cast<std::uint64_t>(kScale);

  // fractional digits, most significant first, trailing zeros trimmed
  char frac[kScaleDigits];
  int flen = 0;
  if (fp != 0) {
    for (int d = kScaleDigits - 1; d >= 0; --d) {
      frac[d] = static_cast<char>('0' + fp % 10);
      fp /= 10;
    }
    flen = kScaleDigits;
    while (flen > 0 && frac[flen - 1] == '0') --flen;
  }

  // integer digits, written reversed into tmp
  do {
    tmp[len++] = static_cast<char>('0' + ip % 10);
    ip /= 10;
  } while (ip != 0);

  std::size_t o = 0;
  if (v < 0) out[o++] = '-';
  while (len > 0) out[o++] = tmp[--len];
  if (flen > 0) {
    out[o++] = '.';
    for (int d = 0; d < flen; ++d) out[o++] = frac[d];
  }
  return o;
}

// Small owning buffer for logging and request building.
struct FixedStr {
  char buf[32];
  std::size_t len;
  explicit FixedStr(std::int64_t v) noexcept : len(format_fixed(v, buf)) {}
  std::string_view view() const noexcept { return {buf, len}; }
};

}  // namespace trade
