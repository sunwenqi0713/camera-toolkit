/**
 * @file test_frame_pool.cpp
 * @brief FramePool 单元测试：容量/复用 / 背压 / close 唤醒 / 析构归还
 */
#include <gtest/gtest.h>

#include <thread>
#include <vector>

#include "camera_toolkit/core/frame.h"

using namespace camera_toolkit;

TEST(FramePoolTest, ReportsCapacityAndCount) {
  auto pool = FramePool::create(1024, 3);
  EXPECT_EQ(pool->capacityBytes(), 1024u);
  EXPECT_EQ(pool->count(), 3u);
}

TEST(FramePoolTest, TryAcquireReturnsNullWhenExhausted) {
  auto pool = FramePool::create(256, 2);
  auto a = pool->tryAcquire();
  auto b = pool->tryAcquire();
  ASSERT_TRUE(a);
  ASSERT_TRUE(b);
  EXPECT_FALSE(pool->tryAcquire());  // 池空
}

TEST(FramePoolTest, ReleasedFrameReturnsToPool) {
  auto pool = FramePool::create(256, 1);
  {
    auto f = pool->acquire();
    ASSERT_TRUE(f);
    EXPECT_FALSE(pool->tryAcquire());  // 唯一槽位被占
  }
  // 上一帧析构后槽位归还
  EXPECT_TRUE(pool->tryAcquire());
}

TEST(FramePoolTest, AcquireForTimesOutWhenExhausted) {
  auto pool = FramePool::create(256, 1);
  auto held = pool->acquire();
  ASSERT_TRUE(held);

  auto start = std::chrono::steady_clock::now();
  auto f = pool->acquireFor(std::chrono::milliseconds(50));
  auto elapsed = std::chrono::steady_clock::now() - start;

  EXPECT_FALSE(f);  // 超时拿不到
  EXPECT_GE(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 40);
}

TEST(FramePoolTest, CloseWakesBlockedAcquire) {
  auto pool = FramePool::create(256, 1);
  auto held = pool->acquire();  // 占满

  std::atomic<bool> returned{false};
  bool gotFrame = true;
  std::thread waiter([&] {
    auto f = pool->acquire();  // 阻塞
    gotFrame = static_cast<bool>(f);
    returned.store(true);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(returned.load());

  pool->close();  // 唤醒
  waiter.join();
  EXPECT_TRUE(returned.load());
  EXPECT_FALSE(gotFrame);  // 关闭返回 nullptr
}

TEST(FramePoolTest, FrameBufferReadWriteRoundTrip) {
  auto pool = FramePool::create(64, 1);
  auto f = pool->acquire();
  ASSERT_TRUE(f);
  ASSERT_GE(f->capacity(), 64u);

  f->data()[0] = 0xAB;
  f->data()[63] = 0xCD;
  f->setSize(64);
  f->setFormat(FrameFormat{PixelFormat::YUV420, 8, 8});
  f->setPts(42);

  FrameView v = f->view();
  EXPECT_EQ(v.size, 64u);
  EXPECT_EQ(v.pts, 42);
  EXPECT_EQ(v.data[0], 0xAB);
  EXPECT_EQ(v.data[63], 0xCD);
  EXPECT_EQ(v.format.pixelFormat, PixelFormat::YUV420);
}

TEST(FramePoolTest, ReleaseAfterPoolClosedDoesNotCrash) {
  auto pool = FramePool::create(256, 2);
  auto f = pool->acquire();
  pool->close();
  // f 在此析构：删除器仍持 shared_from_this，归还到已关闭的池应安全
  f.reset();
  SUCCEED();
}
