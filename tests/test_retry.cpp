/**
 * @file test_retry.cpp
 * @brief Backoff / RetryPolicy / interruptibleSleep 单元测试
 */
#include <gtest/gtest.h>

#include <thread>

#include "camera_toolkit/core/retry.h"
#include "camera_toolkit/core/stoppable_thread.h"

using namespace camera_toolkit;

TEST(BackoffTest, ExponentialSequenceCappedAtMaxDelay) {
  RetryPolicy policy{5, Duration{100}, Duration{500}, 2.0};
  Backoff backoff(policy);

  EXPECT_EQ(backoff.next(), Duration{100});  // 100
  EXPECT_EQ(backoff.next(), Duration{200});  // 200
  EXPECT_EQ(backoff.next(), Duration{400});  // 400
  EXPECT_EQ(backoff.next(), Duration{500});  // 800 → 封顶 500
  EXPECT_EQ(backoff.next(), Duration{500});  // 封顶保持
}

TEST(BackoffTest, ExhaustsAfterMaxAttempts) {
  RetryPolicy policy{3, Duration{10}, Duration{100}, 2.0};
  Backoff backoff(policy);

  EXPECT_TRUE(backoff.next().has_value());
  EXPECT_TRUE(backoff.next().has_value());
  EXPECT_TRUE(backoff.next().has_value());
  EXPECT_FALSE(backoff.next().has_value());  // 预算耗尽
  EXPECT_EQ(backoff.attempt(), 3);
}

TEST(BackoffTest, ResetRestoresBudgetAndDelay) {
  RetryPolicy policy{2, Duration{10}, Duration{100}, 2.0};
  Backoff backoff(policy);

  backoff.next();
  backoff.next();
  ASSERT_FALSE(backoff.next().has_value());  // 已耗尽

  backoff.reset();
  EXPECT_EQ(backoff.attempt(), 0);
  auto d = backoff.next();
  ASSERT_TRUE(d.has_value());
  EXPECT_EQ(*d, Duration{10});  // 退避从头开始
}

TEST(BackoffTest, NegativeMaxAttemptsMeansUnlimited) {
  RetryPolicy policy{-1, Duration{1}, Duration{4}, 2.0};
  Backoff backoff(policy);
  for (int i = 0; i < 1000; ++i) {
    ASSERT_TRUE(backoff.next().has_value());  // 永不耗尽
  }
}

TEST(InterruptibleSleepTest, SleepsFullDurationWhenNotStopped) {
  StoppableThread owner([](const StopToken&) {});
  auto start = std::chrono::steady_clock::now();
  bool completed = interruptibleSleep(owner.get_stop_token(), Duration{80});
  auto elapsed = std::chrono::steady_clock::now() - start;

  EXPECT_TRUE(completed);
  EXPECT_GE(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 70);
}

TEST(InterruptibleSleepTest, ReturnsEarlyWhenStopRequested) {
  StoppableThread owner([](const StopToken&) {});
  owner.request_stop();  // 预先请求停止

  auto start = std::chrono::steady_clock::now();
  bool completed = interruptibleSleep(owner.get_stop_token(), Duration{5000});
  auto elapsed = std::chrono::steady_clock::now() - start;

  EXPECT_FALSE(completed);  // 被打断
  EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 500);
}
