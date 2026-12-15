#pragma once
// Fixed-capacity pool of slots with an index free-list. No allocation after
// construction; allocate/release are O(1).

#include <array>
#include <cstdint>

namespace trade {

template <typename T, std::uint32_t N>
class ObjectPool {
 public:
  static constexpr std::uint32_t kInvalid = UINT32_MAX;

  ObjectPool() noexcept { reset(); }

  void reset() noexcept {
    for (std::uint32_t i = 0; i < N; ++i) free_[i] = N - 1 - i;  // pop lowest index first
    free_count_ = N;
  }

  // Returns a slot index, or kInvalid when the pool is exhausted.
  std::uint32_t allocate() noexcept {
    if (free_count_ == 0) return kInvalid;
    const std::uint32_t idx = free_[--free_count_];
    slots_[idx] = T{};
    return idx;
  }

  void release(std::uint32_t idx) noexcept { free_[free_count_++] = idx; }

  T& operator[](std::uint32_t idx) noexcept { return slots_[idx]; }
  const T& operator[](std::uint32_t idx) const noexcept { return slots_[idx]; }

  std::uint32_t in_use() const noexcept { return N - free_count_; }
  static constexpr std::uint32_t capacity() noexcept { return N; }

 private:
  std::array<T, N> slots_{};
  std::array<std::uint32_t, N> free_{};
  std::uint32_t free_count_{0};
};

}  // namespace trade
