/**
 * @file test_latency_tracker.cpp
 * @brief 端到端延迟分位统计单元测试
 */
#include <gtest/gtest.h>

#include "camera_toolkit/core/latency.h"

using namespace camera_toolkit;

TEST(LatencyTrackerTest, EmptySummaryIsZero) {
  LatencyTracker tracker;
  const auto s = tracker.summary();
  EXPECT_EQ(s.samples, 0u);
  EXPECT_EQ(s.p50Micros, 0u);
  EXPECT_EQ(s.p95Micros, 0u);
  EXPECT_EQ(s.p99Micros, 0u);
  EXPECT_EQ(s.maxMicros, 0u);
}

TEST(LatencyTrackerTest, PercentilesUseNearestRank) {
  LatencyTracker tracker;
  for (int i = 1; i <= 100; ++i) tracker.add(static_cast<std::uint64_t>(i) * 100);
  const auto s = tracker.summary();
  EXPECT_EQ(s.samples, 100u);
  EXPECT_EQ(s.p50Micros, 5000u);  // ceil(0.50*100)=50 → 第 50 个样本
  EXPECT_EQ(s.p95Micros, 9500u);  // ceil(0.95*100)=95
  EXPECT_EQ(s.p99Micros, 9900u);  // ceil(0.99*100)=99
  EXPECT_EQ(s.maxMicros, 10000u);
}

TEST(LatencyTrackerTest, SortsOutOfOrderSamples) {
  LatencyTracker tracker;
  tracker.add(300);
  tracker.add(100);
  tracker.add(200);
  const auto s = tracker.summary();
  EXPECT_EQ(s.p50Micros, 200u);
  EXPECT_EQ(s.maxMicros, 300u);
}

TEST(LatencyTrackerTest, WindowKeepsRecentSamplesButCountsAll) {
  LatencyTracker tracker;
  for (std::size_t i = 0; i < LatencyTracker::kWindow; ++i) tracker.add(1000);
  tracker.add(9000);  // 挤出最旧一个 1000
  const auto s = tracker.summary();
  EXPECT_EQ(s.samples, LatencyTracker::kWindow + 1);
  EXPECT_EQ(s.p50Micros, 1000u);
  EXPECT_EQ(s.p99Micros, 1000u);
  EXPECT_EQ(s.maxMicros, 9000u);
}

TEST(LatencyTrackerTest, ResetClearsSamplesAndCount) {
  LatencyTracker tracker;
  tracker.add(500);
  tracker.reset();
  const auto s = tracker.summary();
  EXPECT_EQ(s.samples, 0u);
  EXPECT_EQ(s.maxMicros, 0u);
}
