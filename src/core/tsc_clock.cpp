#include "core/tsc_clock.hpp"

namespace trade {

void TscClock::calibrate(int millis) noexcept {
  const Nanos n0 = mono_ns();
  const Tsc t0 = rdtsc();
  const Nanos target = n0 + static_cast<Nanos>(millis) * 1'000'000;
  Nanos n1 = n0;
  while (n1 < target) n1 = mono_ns();  // spin: sleeping adds wake-up jitter
  const Tsc t1 = rdtsc();
  if (t1 > t0) ns_per_tick_ = static_cast<double>(n1 - n0) / static_cast<double>(t1 - t0);
}

}  // namespace trade
