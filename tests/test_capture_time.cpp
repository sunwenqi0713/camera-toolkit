/**
 * @file test_capture_time.cpp
 * @brief CaptureTimeTracker 单元测试：设备时间戳优先/回退、首帧归零、单调性与 reset 新原点
 */
#include <gtest/gtest.h>

#include "infra/capture_time.h"

using namespace camera_toolkit;
using namespace camera_toolkit::detail;

namespace {

CaptureTimestamp deviceTs(std::int64_t us, std::int64_t captureUs) {
  CaptureTimestamp ts;
  ts.hasDeviceTimestamp = true;
  ts.deviceMonotonic = true;
  ts.deviceTimestampUs = us;
  ts.captureMonotonicUs = captureUs;
  return ts;
}

}  // namespace

TEST(CaptureTimeTrackerTest, DeviceTimestampsAreRelativeToFirstFrame) {
  CaptureTimeTracker tracker;
  // 首帧归零，即使设备时间戳本身从较大值开始
  const MediaTime t0 = tracker.next(deviceTs(1'000'000, 1'000'000));
  const MediaTime t1 = tracker.next(deviceTs(1'033'333, 1'033'340));
  const MediaTime t2 = tracker.next(deviceTs(1'066'667, 1'066'670));

  EXPECT_EQ(t0, (MediaTime{0, 1, 1000000}));
  EXPECT_EQ(t1, (MediaTime{33333, 1, 1000000}));
  EXPECT_EQ(t2, (MediaTime{66667, 1, 1000000}));
  EXPECT_TRUE(tracker.deviceTimestampsActive());
}

TEST(CaptureTimeTrackerTest, FallsBackToCaptureMonotonicWhenNoDeviceTimestamp) {
  CaptureTimeTracker tracker;
  CaptureTimestamp first;
  first.captureMonotonicUs = 500'000;
  CaptureTimestamp second;
  second.captureMonotonicUs = 533'333;

  EXPECT_EQ(tracker.next(first), (MediaTime{0, 1, 1000000}));
  EXPECT_EQ(tracker.next(second), (MediaTime{33333, 1, 1000000}));
  EXPECT_FALSE(tracker.deviceTimestampsActive());
}

TEST(CaptureTimeTrackerTest, NonMonotonicFlagFallsBackToCaptureTime) {
  CaptureTimeTracker tracker;
  CaptureTimestamp first = deviceTs(10'000, 10'000);
  first.deviceMonotonic = false;
  CaptureTimestamp second = deviceTs(43'333, 43'333);
  second.deviceMonotonic = false;

  EXPECT_EQ(tracker.next(first), (MediaTime{0, 1, 1000000}));
  EXPECT_EQ(tracker.next(second), (MediaTime{33333, 1, 1000000}));
  EXPECT_FALSE(tracker.deviceTimestampsActive());
}

TEST(CaptureTimeTrackerTest, DeviceTimestampRegressionFallsBackAndStaysFallbackUntilReset) {
  CaptureTimeTracker tracker;
  EXPECT_EQ(tracker.next(deviceTs(1'000'000, 1'000'000)), (MediaTime{0, 1, 1000000}));
  EXPECT_EQ(tracker.next(deviceTs(1'033'333, 1'033'333)), (MediaTime{33333, 1, 1000000}));

  // 设备时间戳倒退 → 从该帧起回退到采集单调时刻（与首帧同一时钟域）
  EXPECT_EQ(tracker.next(deviceTs(900'000, 1'066'667)), (MediaTime{66667, 1, 1000000}));
  EXPECT_FALSE(tracker.deviceTimestampsActive());

  // 回退后即使设备时间戳恢复正常，也不得切回（避免时间线混用两时钟）
  EXPECT_EQ(tracker.next(deviceTs(1'100'000, 1'100'000)), (MediaTime{100000, 1, 1000000}));
  EXPECT_FALSE(tracker.deviceTimestampsActive());
}

TEST(CaptureTimeTrackerTest, OutputIsClampedToNeverGoBackward) {
  CaptureTimeTracker tracker;
  // 先使用设备时间戳到 50ms
  EXPECT_EQ(tracker.next(deviceTs(1'000'000, 1'000'000)), (MediaTime{0, 1, 1000000}));
  EXPECT_EQ(tracker.next(deviceTs(1'050'000, 1'050'000)), (MediaTime{50000, 1, 1000000}));
  // 回退到采集时刻，但采集时刻相对首帧仅 40ms（两时钟域偏差）→ 钳制到上一输出值，不得倒退
  CaptureTimestamp regressed;
  regressed.captureMonotonicUs = 1'040'000;
  EXPECT_EQ(tracker.next(regressed), (MediaTime{50000, 1, 1000000}));
  // 后续恢复递增
  CaptureTimestamp later;
  later.captureMonotonicUs = 1'073'333;
  EXPECT_EQ(tracker.next(later), (MediaTime{73333, 1, 1000000}));
}

TEST(CaptureTimeTrackerTest, ResetStartsNewOriginAndReEnablesDeviceTimestamps) {
  CaptureTimeTracker tracker;
  EXPECT_EQ(tracker.next(deviceTs(1'000'000, 1'000'000)), (MediaTime{0, 1, 1000000}));
  EXPECT_EQ(tracker.next(deviceTs(1'200'000, 1'200'000)), (MediaTime{200000, 1, 1000000}));

  tracker.reset();
  EXPECT_TRUE(tracker.deviceTimestampsActive());
  // 重开流后的首帧重新归零，即使绝对时间更大
  EXPECT_EQ(tracker.next(deviceTs(5'000'000, 5'000'000)), (MediaTime{0, 1, 1000000}));
  EXPECT_EQ(tracker.next(deviceTs(5'040'000, 5'040'000)), (MediaTime{40000, 1, 1000000}));
  EXPECT_TRUE(tracker.deviceTimestampsActive());
}

TEST(CaptureTimeTrackerTest, ResetAfterFallbackReEnablesDeviceTimestamps) {
  CaptureTimeTracker tracker;
  CaptureTimestamp noDevice;
  noDevice.captureMonotonicUs = 100;
  tracker.next(noDevice);
  EXPECT_FALSE(tracker.deviceTimestampsActive());

  tracker.reset();
  EXPECT_TRUE(tracker.deviceTimestampsActive());
  EXPECT_EQ(tracker.next(deviceTs(2'000'000, 2'000'000)), (MediaTime{0, 1, 1000000}));
  EXPECT_TRUE(tracker.deviceTimestampsActive());
}
