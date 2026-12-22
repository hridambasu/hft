#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "hft/core/async_logger.hpp"
#include "hft/core/flat_map.hpp"
#include "hft/core/histogram.hpp"
#include "hft/core/level_bitmap.hpp"
#include "hft/core/mpmc_queue.hpp"
#include "hft/core/object_pool.hpp"
#include "hft/core/rng.hpp"
#include "hft/core/seqlock.hpp"
#include "hft/core/spsc_queue.hpp"

namespace hft {
namespace {

TEST(SpscQueue, FillsToCapacityAndPreservesOrder) {
  SpscQueue<int> q(5);
  ASSERT_EQ(q.capacity(), 8U);
  for (int round = 0; round < 3; ++round) {  // wraps around the ring
    for (int i = 0; i < 8; ++i) ASSERT_TRUE(q.try_push(i));
    EXPECT_FALSE(q.try_push(99));
    int v = -1;
    for (int i = 0; i < 8; ++i) {
      ASSERT_TRUE(q.try_pop(v));
      EXPECT_EQ(v, i);
    }
    EXPECT_FALSE(q.try_pop(v));
  }
}

TEST(SpscQueue, TransfersEverythingBetweenThreads) {
  constexpr std::uint64_t kCount = 300'000;
  SpscQueue<std::uint64_t> q(256);
  std::thread producer([&] {
    for (std::uint64_t i = 0; i < kCount;) {
      if (q.try_push(i)) ++i;
      else std::this_thread::yield();
    }
  });
  std::uint64_t expected = 0;
  while (expected < kCount) {
    std::uint64_t v;
    if (!q.try_pop(v)) {
      std::this_thread::yield();
      continue;
    }
    ASSERT_EQ(v, expected);
    ++expected;
  }
  producer.join();
  EXPECT_EQ(q.size_approx(), 0U);
}

TEST(MpmcQueue, ReportsFullAndEmpty) {
  MpmcQueue<int> q(4);
  int v;
  EXPECT_FALSE(q.try_pop(v));
  for (int i = 0; i < 4; ++i) EXPECT_TRUE(q.try_push(i));
  EXPECT_FALSE(q.try_push(4));
  EXPECT_TRUE(q.try_pop(v));
  EXPECT_EQ(v, 0);
  EXPECT_TRUE(q.try_push(4));
}

TEST(MpmcQueue, DeliversEachItemOnceUnderContention) {
  constexpr int kThreads = 3;
  constexpr std::uint64_t kEach = 50'000;
  MpmcQueue<std::uint64_t> q(128);
  std::vector<std::atomic<int>> seen(kThreads * kEach);
  std::atomic<std::uint64_t> popped{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (std::uint64_t i = 0; i < kEach;) {
        if (q.try_push(static_cast<std::uint64_t>(t) * kEach + i)) ++i;
        else std::this_thread::yield();
      }
    });
    threads.emplace_back([&] {
      std::uint64_t v;
      while (popped.load() < kThreads * kEach) {
        if (q.try_pop(v)) {
          seen[v].fetch_add(1);
          popped.fetch_add(1);
        } else {
          std::this_thread::yield();
        }
      }
    });
  }
  for (auto& t : threads) t.join();
  for (const auto& s : seen) ASSERT_EQ(s.load(), 1);
}

TEST(SeqLock, ReadersNeverSeeATornValue) {
  struct Wide {
    std::uint64_t v[8];
  };
  SeqLock<Wide> cell;
  std::atomic<bool> stop{false};
  std::thread writer([&] {
    for (std::uint64_t i = 1; !stop.load(std::memory_order_relaxed); ++i) {
      Wide w;
      for (auto& x : w.v) x = i;
      cell.store(w);
    }
  });
  std::uint64_t last = 0;
  for (int i = 0; i < 50'000; ++i) {
    const Wide w = cell.load();
    for (const auto x : w.v) ASSERT_EQ(x, w.v[0]);
    ASSERT_GE(w.v[0], last);  // and time never runs backwards
    last = w.v[0];
  }
  stop = true;
  writer.join();
}

TEST(ObjectPool, HandsOutDistinctSlotsAndReusesThem) {
  ObjectPool<int> pool(3);
  std::set<std::uint32_t> handles;
  for (int i = 0; i < 3; ++i) handles.insert(pool.acquire());
  EXPECT_EQ(handles.size(), 3U);
  EXPECT_EQ(pool.acquire(), ObjectPool<int>::kNull);
  pool.release(*handles.begin());
  EXPECT_EQ(pool.acquire(), *handles.begin());
}

TEST(FlatMap, AgreesWithUnorderedMapUnderChurn) {
  FlatMap map(512);
  std::unordered_map<std::uint64_t, std::uint32_t> model;
  Rng rng(42);
  for (int i = 0; i < 200'000; ++i) {
    // A small key space forces collisions, repeats and long probe chains.
    const std::uint64_t key = 1 + rng.below(900);
    if (rng.chance(0.5)) {
      const auto value = static_cast<std::uint32_t>(rng.below(1'000'000));
      const bool room = model.size() < 512;
      ASSERT_EQ(map.insert(key, value), room && model.emplace(key, value).second);
    } else {
      ASSERT_EQ(map.erase(key), model.erase(key) == 1);
    }
    const std::uint64_t probe = 1 + rng.below(900);
    const auto it = model.find(probe);
    ASSERT_EQ(map.find(probe), it == model.end() ? FlatMap::kNotFound : it->second);
  }
  EXPECT_EQ(map.size(), model.size());
}

TEST(FlatMap, ZeroIsNeverAKey) {
  FlatMap map(8);
  EXPECT_EQ(map.find(0), FlatMap::kNotFound);
  EXPECT_FALSE(map.erase(0));
}

TEST(LevelBitmap, AgreesWithOrderedSet) {
  constexpr std::uint32_t kLevels = 100'000;
  LevelBitmap bits(kLevels);
  std::set<std::uint32_t> model;
  Rng rng(3);
  for (int i = 0; i < 100'000; ++i) {
    const auto x = static_cast<std::uint32_t>(rng.below(kLevels));
    if (rng.chance(0.5) || model.size() < 5) {
      bits.set(x);
      model.insert(x);
    } else {
      const auto victim = *model.begin();
      bits.clear(victim);
      model.erase(victim);
    }
    const auto q = static_cast<std::uint32_t>(rng.below(kLevels));
    const auto up = model.upper_bound(q);
    ASSERT_EQ(bits.next(q), up == model.end() ? LevelBitmap::kNone : *up);
    const auto lo = model.lower_bound(q);
    ASSERT_EQ(bits.prev(q), lo == model.begin() ? LevelBitmap::kNone : *std::prev(lo));
    ASSERT_EQ(bits.test(q), model.contains(q));
  }
}

TEST(Histogram, QuantilesAreWithinBucketError) {
  Histogram h;
  for (std::uint64_t i = 1; i <= 100'000; ++i) h.record(i);
  EXPECT_EQ(h.count(), 100'000U);
  EXPECT_EQ(h.max(), 100'000U);
  EXPECT_EQ(h.min(), 1U);
  EXPECT_NEAR(h.mean(), 50'000.5, 0.01);
  for (const double q : {0.5, 0.9, 0.99, 0.999}) {
    EXPECT_NEAR(static_cast<double>(h.quantile(q)), q * 1e5, q * 1e5 * 0.035);
  }
  h.record(~0ULL);  // extreme values must stay in bounds
  EXPECT_EQ(h.quantile(1.0), ~0ULL);
}

TEST(Rng, IsReproducibleWithSensibleMoments) {
  Rng a(9), b(9);
  double sum = 0, sq = 0, expo = 0;
  constexpr int kN = 200'000;
  for (int i = 0; i < kN; ++i) {
    const double x = a.normal();
    ASSERT_EQ(x, b.normal());
    sum += x;
    sq += x * x;
    expo += a.exponential(4.0);
    (void)b.exponential(4.0);
  }
  EXPECT_NEAR(sum / kN, 0.0, 0.01);
  EXPECT_NEAR(sq / kN, 1.0, 0.02);
  EXPECT_NEAR(expo / kN, 0.25, 0.005);
}

TEST(AsyncLogger, FormatsArgumentsAndFlushesOnDestruction) {
  std::FILE* f = std::tmpfile();
  ASSERT_NE(f, nullptr);
  {
    AsyncLogger log(f);
    log.log("filled {} @ {} on {} ok={}", 100U, 100.25, "ACME", -1);
    log.log("no arguments {}");
  }
  std::rewind(f);
  char buf[512] = {};
  const std::size_t n = std::fread(buf, 1, sizeof buf - 1, f);
  std::fclose(f);
  const std::string text(buf, n);
  EXPECT_NE(text.find("filled 100 @ 100.2500 on ACME ok=-1\n"), std::string::npos) << text;
  EXPECT_NE(text.find("no arguments {}\n"), std::string::npos) << text;
}

}  // namespace
}  // namespace hft
