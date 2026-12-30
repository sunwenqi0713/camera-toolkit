/**
 * @file test_bounded_queue.cpp
 * @brief BoundedQueue 单元测试：溢出策略 / 停机唤醒 / 排空语义
 */
#include <gtest/gtest.h>

#include <thread>

#include "camera_toolkit/core/bounded_queue.h"
#include "camera_toolkit/core/stoppable_thread.h"

using namespace camera_toolkit;

namespace {

/** @brief 构造一个未触发停止的 StopToken（经一个存活的 StoppableThread 取得） */
class TokenFixture {
 public:
  TokenFixture() : thread_([](const StopToken&) {}) {}
  StopToken token() const { return thread_.get_stop_token(); }

 private:
  StoppableThread thread_;
};

}  // namespace

TEST(BoundedQueueTest, FifoOrderPreserved) {
  TokenFixture fx;
  BoundedQueue<int> q(8, OverflowPolicy::Block);
  for (int i = 0; i < 5; ++i) ASSERT_TRUE(q.push(i, fx.token()));
  for (int i = 0; i < 5; ++i) {
    auto v = q.pop(fx.token());
    ASSERT_TRUE(v.has_value());
    EXPECT_EQ(*v, i);
  }
}

TEST(BoundedQueueTest, DropOldestEvictsFrontWhenFull) {
  TokenFixture fx;
  BoundedQueue<int> q(3, OverflowPolicy::DropOldest);
  bool dropped = false;
  for (int i = 0; i < 3; ++i) ASSERT_TRUE(q.push(i, fx.token(), &dropped));
  EXPECT_FALSE(dropped);  // 未满前不丢

  ASSERT_TRUE(q.push(99, fx.token(), &dropped));
  EXPECT_TRUE(dropped);  // 满后丢最旧（0）

  // 剩余应为 1,2,99
  EXPECT_EQ(*q.pop(fx.token()), 1);
  EXPECT_EQ(*q.pop(fx.token()), 2);
  EXPECT_EQ(*q.pop(fx.token()), 99);
}

TEST(BoundedQueueTest, CloseThenDrainReturnsRemainingThenNullopt) {
  TokenFixture fx;
  BoundedQueue<int> q(8, OverflowPolicy::Block);
  q.push(1, fx.token());
  q.push(2, fx.token());
  q.close();

  // 关闭后仍可取尽已入队元素
  EXPECT_EQ(*q.pop(fx.token()), 1);
  EXPECT_EQ(*q.pop(fx.token()), 2);
  // 排空后返回 nullopt
  EXPECT_FALSE(q.pop(fx.token()).has_value());
}

TEST(BoundedQueueTest, CloseWakesBlockedProducer) {
  TokenFixture fx;
  BoundedQueue<int> q(1, OverflowPolicy::Block);
  ASSERT_TRUE(q.push(0, fx.token()));  // 队满

  std::atomic<bool> returned{false};
  bool pushResult = true;
  std::thread producer([&] {
    pushResult = q.push(1, fx.token());  // 阻塞在 notFull_
    returned.store(true);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(returned.load());  // 确实阻塞

  q.close();  // 应唤醒生产者
  producer.join();
  EXPECT_TRUE(returned.load());
  EXPECT_FALSE(pushResult);  // 关闭导致 push 失败
}

TEST(BoundedQueueTest, StopTokenWakesBlockedConsumer) {
  StoppableThread owner([](const StopToken&) {});
  BoundedQueue<int> q(4, OverflowPolicy::Block);

  std::atomic<bool> returned{false};
  bool hasValue = true;
  std::thread consumer([&] {
    auto v = q.pop(owner.get_stop_token());  // 空队列阻塞
    hasValue = v.has_value();
    returned.store(true);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(returned.load());

  owner.request_stop();
  q.close();  // 触发条件变量重新检查谓词
  consumer.join();
  EXPECT_TRUE(returned.load());
  EXPECT_FALSE(hasValue);  // 停机返回 nullopt
}

TEST(BoundedQueueTest, PeakSizeTracksHighWater) {
  TokenFixture fx;
  BoundedQueue<int> q(4, OverflowPolicy::DropOldest);
  EXPECT_EQ(q.peakSize(), 0u);
  q.push(1, fx.token());
  q.push(2, fx.token());
  q.push(3, fx.token());
  EXPECT_EQ(q.peakSize(), 3u);

  q.pop(fx.token());
  q.pop(fx.token());  // 深度降到 1
  q.push(4, fx.token());
  q.push(5, fx.token());
  q.push(6, fx.token());  // 深度回到容量 4
  EXPECT_EQ(q.peakSize(), 4u);

  q.pop(fx.token());
  q.push(7, fx.token());  // 满后 DropOldest：深度仍为 4，峰值不变
  EXPECT_EQ(q.peakSize(), 4u);
  EXPECT_EQ(q.size(), 4u);
}

TEST(BoundedQueueTest, ZeroCapacityTreatedAsOne) {
  TokenFixture fx;
  BoundedQueue<int> q(0, OverflowPolicy::DropOldest);
  bool dropped = false;
  ASSERT_TRUE(q.push(1, fx.token(), &dropped));
  EXPECT_FALSE(dropped);
  ASSERT_TRUE(q.push(2, fx.token(), &dropped));
  EXPECT_TRUE(dropped);  // 容量视为 1，第二次即丢最旧
  EXPECT_EQ(*q.pop(fx.token()), 2);
}
