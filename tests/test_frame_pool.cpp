/**
 * @file test_frame_pool.cpp
 * @brief FramePool 单元测试：容量/复用 / 背压 / close 唤醒 / 析构归还
 */
#include <gtest/gtest.h>

#include <array>
#include <cstring>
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

TEST(FramePoolTest, PeakInUseTracksHighWater) {
  auto pool = FramePool::create(256, 3);
  EXPECT_EQ(pool->peakInUse(), 0u);

  auto a = pool->tryAcquire();
  auto b = pool->tryAcquire();
  ASSERT_TRUE(a);
  ASSERT_TRUE(b);
  EXPECT_EQ(pool->peakInUse(), 2u);

  a.reset();  // 归还一个后再借两个，累计同时借出 3
  auto c = pool->tryAcquire();
  auto d = pool->tryAcquire();
  ASSERT_TRUE(c);
  ASSERT_TRUE(d);
  EXPECT_EQ(pool->peakInUse(), 3u);

  b.reset();
  c.reset();
  d.reset();
  auto e = pool->tryAcquire();
  ASSERT_TRUE(e);
  EXPECT_EQ(pool->peakInUse(), 3u);  // 仍保持历史峰值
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
  auto pool = FramePool::create(96, 1);
  auto f = pool->acquire();
  ASSERT_TRUE(f);
  ASSERT_GE(f->capacity(), 96u);

  f->data()[0] = 0xAB;
  f->data()[63] = 0xCD;
  f->data()[95] = 0xEE;
  f->setSize(96);
  f->setFormat(FrameFormat{PixelFormat::YUV420, 8, 8});
  f->setTime(MediaTime{42, 1, 30});
  f->setCaptureSequence(7);

  VideoFrameView v = videoView(*f);
  EXPECT_EQ(v.format.pixelFormat, PixelFormat::YUV420);
  EXPECT_EQ(v.format.width, 8);
  EXPECT_EQ(v.format.height, 8);
  EXPECT_EQ(v.planeCount, 3u);
  EXPECT_EQ(v.planes[0].bytes, 64u);
  EXPECT_EQ(v.planes[0].stride, 8u);
  EXPECT_EQ(v.planes[1].bytes, 16u);
  EXPECT_EQ(v.planes[2].bytes, 16u);
  EXPECT_EQ(v.time.pts, 42);
  EXPECT_EQ(v.time.num, 1);
  EXPECT_EQ(v.time.den, 30);
  EXPECT_EQ(v.captureSequence, 7u);
  EXPECT_EQ(v.planes[0].data[0], 0xAB);
  EXPECT_EQ(v.planes[0].data[63], 0xCD);
  EXPECT_EQ(f->pts(), 42);
}

TEST(FramePoolTest, SupportsPaddedPlaneLayoutWithSentinelSpace) {
  auto pool = FramePool::create(256, 1);
  auto f = pool->acquire();
  ASSERT_TRUE(f);
  const FrameFormat fmt{PixelFormat::YUV420, 8, 8};
  f->setFormat(fmt);
  std::array<PlaneLayout, kMaxFramePlanes> layout{};
  std::size_t total = 0;
  ASSERT_TRUE(makePaddedLayout(fmt, 2, layout, &total));
  EXPECT_EQ(layout[0].stride, 10u);          // 8 + pad 2
  EXPECT_EQ(layout[0].bytes, size_t(7 * 10 + 8));    // 最后一行不要求尾部填充
  EXPECT_EQ(layout[1].stride, 6u);           // 4 + pad 2
  EXPECT_EQ(layout[1].bytes, size_t(3 * 6 + 4));     // 22
  EXPECT_EQ(layout[2].offset, layout[0].bytes + layout[1].bytes);
  EXPECT_EQ(total, 78u + 22u + 22u);
  ASSERT_TRUE(f->setPlaneLayout(3, layout));

  // 用哨兵填充整帧，验证行尾填充区可被单独检查且不改动有效像素布局
  std::memset(f->data(), 0xEE, total);
  f->setSize(total);
  VideoFrameView v = videoView(*f);
  ASSERT_EQ(v.planeCount, 3u);
  EXPECT_EQ(v.planes[0].stride, 10u);
  EXPECT_EQ(v.planes[0].bytes, 78u);
  // 第二行起始 = offset + stride
  f->data()[10] = 0x11;
  EXPECT_EQ(v.planes[0].data[10], 0x11);
  // 第一行行尾填充保持哨兵
  EXPECT_EQ(f->data()[8], 0xEE);
  EXPECT_EQ(f->data()[9], 0xEE);
}

TEST(FramePoolTest, RejectsInvalidPlaneLayout) {
  auto pool = FramePool::create(64, 1);
  auto f = pool->acquire();
  ASSERT_TRUE(f);
  const FrameFormat fmt{PixelFormat::YUV420, 8, 8};
  f->setFormat(fmt);
  ASSERT_EQ(f->planeCount(), 3u);
  const PlaneLayout original = f->planeLayout(0);

  // stride 小于行字节
  std::array<PlaneLayout, kMaxFramePlanes> bad{};
  ASSERT_TRUE(makeCompactLayout(fmt, bad));
  bad[0].stride = 7;
  EXPECT_FALSE(f->setPlaneLayout(3, bad));
  // 平面重叠
  bad[0].stride = 8;
  bad[1].offset = 0;
  EXPECT_FALSE(f->setPlaneLayout(3, bad));
  // 超出池容量
  bad[1].offset = 64;
  EXPECT_FALSE(f->setPlaneLayout(3, bad));
  // 失败后保持原布局
  EXPECT_EQ(f->planeLayout(0).stride, original.stride);
  EXPECT_EQ(f->planeLayout(0).bytes, original.bytes);
}

TEST(FramePoolTest, ReleaseAfterPoolClosedDoesNotCrash) {
  auto pool = FramePool::create(256, 2);
  auto f = pool->acquire();
  pool->close();
  // f 在此析构：删除器仍持 shared_from_this，归还到已关闭的池应安全
  f.reset();
  SUCCEED();
}
