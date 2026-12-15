#pragma once
// Thread placement helpers.

#include <pthread.h>
#include <sched.h>

#include <string>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace trade {

// Pins the calling thread to one CPU core. core < 0 leaves it unpinned.
// Returns false if the OS refused.
inline bool pin_current_thread(int core) noexcept {
  if (core < 0) return true;
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(static_cast<unsigned>(core), &set);
  return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
}

// Names the thread for top/htop/perf (max 15 chars).
inline void name_current_thread(const std::string& name) noexcept {
  pthread_setname_np(pthread_self(), name.substr(0, 15).c_str());
}

// Hint to the CPU inside busy-wait loops: saves power and frees the sibling
// hyper-thread without giving up the core.
inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(__i386__)
  _mm_pause();
#endif
}

}  // namespace trade
