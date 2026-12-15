#pragma once
// Fixed-size log-linear histogram for latency samples (HdrHistogram-style).
// Each power-of-two range is split into 16 linear sub-buckets, so any
// reported percentile is within ~6% of the true value. Recording is a few
// instructions and never allocates.

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <string>

namespace trade {

class LatencyHistogram {
  static constexpr int kSubBits = 4;
  static constexpr std::uint64_t kSub = 1ULL << kSubBits;
  static constexpr int kMajors = 64 - kSubBits + 1;

 public:
  void record(std::uint64_t v) noexcept {
    ++counts_[index(v)];
    ++count_;
    sum_ += v;
    if (v < min_) min_ = v;
    if (v > max_) max_ = v;
  }

  void reset() noexcept { *this = LatencyHistogram{}; }

  void merge(const LatencyHistogram& o) noexcept {
    for (std::size_t i = 0; i < counts_.size(); ++i) counts_[i] += o.counts_[i];
    count_ += o.count_;
    sum_ += o.sum_;
    min_ = std::min(min_, o.min_);
    max_ = std::max(max_, o.max_);
  }

  std::uint64_t count() const noexcept { return count_; }
  std::uint64_t min() const noexcept { return count_ ? min_ : 0; }
  std::uint64_t max() const noexcept { return max_; }
  double mean() const noexcept { return count_ ? static_cast<double>(sum_) / static_cast<double>(count_) : 0.0; }

  // Upper bound of the bucket that holds the p-th percentile (p in [0,100]).
  std::uint64_t percentile(double p) const noexcept {
    if (count_ == 0) return 0;
    auto rank = static_cast<std::uint64_t>(p / 100.0 * static_cast<double>(count_) + 0.5);
    rank = std::clamp<std::uint64_t>(rank, 1, count_);
    std::uint64_t seen = 0;
    for (std::size_t i = 0; i < counts_.size(); ++i) {
      seen += counts_[i];
      if (seen >= rank) return std::min(upper_bound(i), max_);
    }
    return max_;
  }

  // "n=1000 p50=1.2us p90=... p99=... p99.9=... max=..." (values in ns in, printed scaled)
  std::string summary() const {
    char b[256];
    std::snprintf(b, sizeof b, "n=%llu min=%s p50=%s p90=%s p99=%s p99.9=%s max=%s",
                  static_cast<unsigned long long>(count_), fmt(min()).c_str(), fmt(percentile(50)).c_str(),
                  fmt(percentile(90)).c_str(), fmt(percentile(99)).c_str(), fmt(percentile(99.9)).c_str(),
                  fmt(max_).c_str());
    return b;
  }

  static std::string fmt(std::uint64_t ns) {
    char b[32];
    if (ns < 1'000) std::snprintf(b, sizeof b, "%lluns", static_cast<unsigned long long>(ns));
    else if (ns < 1'000'000) std::snprintf(b, sizeof b, "%.2fus", static_cast<double>(ns) / 1e3);
    else if (ns < 1'000'000'000) std::snprintf(b, sizeof b, "%.2fms", static_cast<double>(ns) / 1e6);
    else std::snprintf(b, sizeof b, "%.2fs", static_cast<double>(ns) / 1e9);
    return b;
  }

 private:
  static std::size_t index(std::uint64_t v) noexcept {
    if (v < kSub) return static_cast<std::size_t>(v);
    const int msb = 63 - std::countl_zero(v);
    const int shift = msb - kSubBits;
    const std::uint64_t sub = (v >> shift) - kSub;
    return static_cast<std::size_t>(shift + 1) * kSub + static_cast<std::size_t>(sub);
  }

  static std::uint64_t upper_bound(std::size_t i) noexcept {
    const std::size_t major = i / kSub;
    const std::uint64_t sub = i % kSub;
    if (major == 0) return sub;
    const int shift = static_cast<int>(major) - 1;
    return ((kSub + sub + 1) << shift) - 1;
  }

  std::array<std::uint64_t, kMajors * kSub> counts_{};
  std::uint64_t count_{0};
  std::uint64_t sum_{0};
  std::uint64_t min_{UINT64_MAX};
  std::uint64_t max_{0};
};

}  // namespace trade
