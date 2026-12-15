// Core primitives: fixed-point decimals, SPSC queue, object pool, histogram.
#include <gtest/gtest.h>

#include <cstring>
#include <thread>

#include "core/decimal.hpp"
#include "core/latency_histogram.hpp"
#include "core/object_pool.hpp"
#include "core/spsc_queue.hpp"

using namespace trade;

TEST(Decimal, ParsesBinanceStrings) {
  std::int64_t v = 0;
  ASSERT_TRUE(parse_fixed("43123.45000000", v));
  EXPECT_EQ(v, 4'312'345'000'000);
  ASSERT_TRUE(parse_fixed("0.00010000", v));
  EXPECT_EQ(v, 10'000);
  ASSERT_TRUE(parse_fixed("100", v));
  EXPECT_EQ(v, 10'000'000'000);
  ASSERT_TRUE(parse_fixed("-1.5", v));
  EXPECT_EQ(v, -150'000'000);
  ASSERT_TRUE(parse_fixed(".5", v));
  EXPECT_EQ(v, 50'000'000);
  ASSERT_TRUE(parse_fixed("0.000000010", v));  // extra zero digit is fine
  EXPECT_EQ(v, 1);
}

TEST(Decimal, RejectsBadInput) {
  std::int64_t v = 7;
  EXPECT_FALSE(parse_fixed("", v));
  EXPECT_FALSE(parse_fixed("-", v));
  EXPECT_FALSE(parse_fixed(".", v));
  EXPECT_FALSE(parse_fixed("1.2.3", v));
  EXPECT_FALSE(parse_fixed("12a", v));
  EXPECT_FALSE(parse_fixed("0.000000001", v));             // would lose precision
  EXPECT_FALSE(parse_fixed("99999999999999999999", v));    // overflow
  EXPECT_EQ(v, 7);                                         // untouched on failure
}

TEST(Decimal, FormatsAndRoundTrips) {
  EXPECT_EQ(FixedStr(4'312'345'000'000).view(), "43123.45");
  EXPECT_EQ(FixedStr(10'000).view(), "0.0001");
  EXPECT_EQ(FixedStr(10'000'000'000).view(), "100");
  EXPECT_EQ(FixedStr(-150'000'000).view(), "-1.5");
  EXPECT_EQ(FixedStr(0).view(), "0");
  EXPECT_EQ(FixedStr(1).view(), "0.00000001");
  for (std::int64_t x : {1LL, 123456789LL, -987654321012LL, 4'312'345'000'000LL}) {
    std::int64_t back = 0;
    ASSERT_TRUE(parse_fixed(FixedStr(x).view(), back));
    EXPECT_EQ(back, x);
  }
}

TEST(Types, RoundingAndNotional) {
  EXPECT_EQ(floor_to(105, 10), 100);
  EXPECT_EQ(ceil_to(105, 10), 110);
  EXPECT_EQ(floor_to(-105, 10), -110);
  EXPECT_EQ(ceil_to(-105, 10), -100);
  EXPECT_EQ(floor_to(100, 10), 100);
  // 100000 USDT * 1 BTC overflows int64 without the 128-bit intermediate
  EXPECT_EQ(notional(100'000 * kScale, 1 * kScale), 100'000 * kScale);
}

TEST(Spsc, SingleThreadFifoAndFull) {
  SpscQueue<int, 4> q;
  for (int i = 0; i < 4; ++i) EXPECT_TRUE(q.try_push(i));
  EXPECT_FALSE(q.try_push(99));
  int v = -1;
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(q.try_pop(v));
    EXPECT_EQ(v, i);
  }
  EXPECT_FALSE(q.try_pop(v));
}

TEST(Spsc, ConcurrentStressKeepsOrderAndLosesNothing) {
  struct Msg {
    std::uint64_t seq;
    std::uint64_t check;
  };
  auto q = std::make_unique<SpscQueue<Msg, 1024>>();
  constexpr std::uint64_t kN = 2'000'000;
  std::thread producer([&] {
    for (std::uint64_t i = 0; i < kN; ++i) {
      const Msg m{i, i * 2654435761ULL};
      while (!q->try_push(m)) {
      }
    }
  });
  std::uint64_t expected = 0;
  while (expected < kN) {
    if (const Msg* m = q->front()) {
      ASSERT_EQ(m->seq, expected);
      ASSERT_EQ(m->check, expected * 2654435761ULL);
      q->pop();
      ++expected;
    }
  }
  producer.join();
  EXPECT_EQ(q->size_approx(), 0u);
}

TEST(ObjectPool, AllocatesUntilFullAndReuses) {
  ObjectPool<int, 3> p;
  const auto a = p.allocate(), b = p.allocate(), c = p.allocate();
  EXPECT_NE(a, b);
  EXPECT_NE(b, c);
  EXPECT_EQ(p.allocate(), (ObjectPool<int, 3>::kInvalid));
  p.release(b);
  EXPECT_EQ(p.allocate(), b);
  EXPECT_EQ(p.in_use(), 3u);
}

TEST(LatencyHistogram, PercentilesWithinBucketPrecision) {
  LatencyHistogram h;
  for (std::uint64_t i = 1; i <= 10'000; ++i) h.record(i);
  EXPECT_EQ(h.count(), 10'000u);
  EXPECT_EQ(h.min(), 1u);
  EXPECT_EQ(h.max(), 10'000u);
  const auto p50 = static_cast<double>(h.percentile(50));
  const auto p99 = static_cast<double>(h.percentile(99));
  EXPECT_NEAR(p50, 5000, 5000 * 0.07);
  EXPECT_NEAR(p99, 9900, 9900 * 0.07);
  EXPECT_LE(h.percentile(100), 10'000u);
}
