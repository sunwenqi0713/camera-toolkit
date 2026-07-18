/**
 * @file test_bitmap_overlay.cpp
 * @brief BitmapOverlay 单元测试
 */
#include <gtest/gtest.h>

#include <cstring>

#include "camera_toolkit/core/frame.h"
#include "camera_toolkit/infra/bitmap_overlay.h"
#include "support/fakes.h"

using namespace camera_toolkit;

namespace {
constexpr int kW = 640;
constexpr int kH = 480;
}  // namespace

TEST(BitmapOverlayTest, DrawsTimestampOntoYPlane) {
  auto pool = FramePool::create(static_cast<size_t>(kW) * kH, 1);
  auto frame = pool->acquire();
  ASSERT_TRUE(frame != nullptr);
  std::memset(frame->data(), 0, static_cast<size_t>(kW) * kH);
  frame->setSize(static_cast<size_t>(kW) * kH);
  frame->setFormat({PixelFormat::YUV420, kW, kH});

  BitmapOverlay overlay(OverlayParams{}, std::make_shared<test::FakeClock>());
  auto r = overlay.apply(*frame);
  EXPECT_TRUE(r.has_value());

  // 叠加区域应写入非零像素（时间戳文字）
  size_t nonZero = 0;
  for (size_t i = 0; i < frame->size(); ++i) {
    if (frame->data()[i] != 0) ++nonZero;
  }
  EXPECT_GT(nonZero, 0u);
}

TEST(BitmapOverlayTest, EmptyFrameRejected) {
  auto pool = FramePool::create(16, 1);
  auto frame = pool->acquire();
  ASSERT_TRUE(frame != nullptr);
  frame->setSize(0);  // 空帧

  BitmapOverlay overlay(OverlayParams{}, std::make_shared<test::FakeClock>());
  auto r = overlay.apply(*frame);
  EXPECT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, ErrorCode::InvalidArgument);
}
