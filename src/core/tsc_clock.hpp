#pragma once
// Clocks.
//
// - rdtsc(): CPU timestamp counter, ~10 ns to read, used to time hot-path
//   stages. Converted to ns with a ratio calibrated once at startup.
// - mono_ns(): CLOCK_MONOTONIC, for intervals and timers.
// - wall_ns(): CLOCK_REALTIME epoch ns, for comparing with exchange times and
//   for the simulated exchange clock.

#include <cstdint>
#include <ctime>

#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#endif

#include "core/types.hpp"

namespace trade {

inline Tsc rdtsc() noexcept {
#if defined(__x86_64__) || defined(__i386__)
  return __rdtsc();
#else
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<Tsc>(ts.tv_sec) * 1'000'000'000ULL + static_cast<Tsc>(ts.tv_nsec);
#endif
}

inline Nanos mono_ns() noexcept {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<Nanos>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

inline Nanos wall_ns() noexcept {
  timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return static_cast<Nanos>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

class TscClock {
 public:
  // Measures TSC frequency against CLOCK_MONOTONIC. Call once at startup.
  static void calibrate(int millis = 50) noexcept;
  static double ns_per_tick() noexcept { return ns_per_tick_; }
  static double to_ns(Tsc ticks) noexcept { return static_cast<double>(ticks) * ns_per_tick_; }

 private:
  static inline double ns_per_tick_ = 1.0;
};

}  // namespace trade
