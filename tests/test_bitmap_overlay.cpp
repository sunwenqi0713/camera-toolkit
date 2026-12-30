/**
 * @file test_bitmap_overlay.cpp
 * @brief BitmapOverlay 单元测试：Y 平面绘制、行尾哨兵不被改写、空帧拒绝
 */
#include <gtest/gtest.h>

#include <array>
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

  size_t nonZero = 0;
  for (size_t i = 0; i < frame->size(); ++i) {
    if (frame->data()[i] != 0) ++nonZero;
  }
  EXPECT_GT(nonZero, 0u);
}

TEST(BitmapOverlayTest, PreservesRowPaddingSentinelBytes) {
  const FrameFormat fmt{PixelFormat::YUV420, 160, 48};
  const int pad = 16;
  const size_t total = bytesForFrameWithPad(fmt, static_cast<size_t>(pad));
  ASSERT_GT(total, 0u);
  auto pool = FramePool::create(total, 1);
  auto frame = pool->acquire();
  ASSERT_TRUE(frame != nullptr);

  frame->setFormat(fmt);
  std::array<PlaneLayout, kMaxFramePlanes> layout{};
  size_t layoutTotal = 0;
  ASSERT_TRUE(makePaddedLayout(fmt, static_cast<size_t>(pad), layout, &layoutTotal));
  ASSERT_TRUE(frame->setPlaneLayout(3, layout));
  frame->setSize(layoutTotal);

  constexpr uint8_t kSentinel = 0xA5;
  std::memset(frame->data(), kSentinel, layoutTotal);

  // 从中间位置开始叠加，覆盖完整时间戳并触发边界裁剪
  OverlayParams params;
  params.startX = 24;
  params.startY = 8;
  BitmapOverlay overlay(params, std::make_shared<test::FakeClock>());
  auto r = overlay.apply(*frame);
  ASSERT_TRUE(r.has_value());

  // Y 平面有效像素被写入；每行尾部的填充字节必须保持哨兵值
  size_t changedPixels = 0;
  const size_t rowBytes = planeRowBytes(fmt.pixelFormat, fmt.width, 0);
  for (size_t row = 0; row < static_cast<size_t>(fmt.height); ++row) {
    const uint8_t* rowPtr = frame->data() + row * layout[0].stride;
    for (size_t col = 0; col < rowBytes; ++col) {
      if (rowPtr[col] != kSentinel) ++changedPixels;
    }
    for (size_t p = rowBytes; p < layout[0].stride; ++p) {
      ASSERT_EQ(rowPtr[p], kSentinel) << "row " << row << " padding " << p;
    }
  }
  EXPECT_GT(changedPixels, 0u);

  // U/V 平面不应被叠加器修改
  for (size_t plane = 1; plane <= 2; ++plane) {
    const uint8_t* base = frame->data() + layout[plane].offset;
    for (size_t i = 0; i < layout[plane].bytes; ++i) {
      ASSERT_EQ(base[i], kSentinel) << "plane " << plane << " byte " << i;
    }
  }
}

TEST(BitmapOverlayTest, ClipsTextAtRightAndBottomEdges) {
  const FrameFormat fmt{PixelFormat::YUV420, 64, 24};
  const int pad = 8;
  const size_t total = bytesForFrameWithPad(fmt, static_cast<size_t>(pad));
  auto pool = FramePool::create(total, 1);
  auto frame = pool->acquire();
  ASSERT_TRUE(frame != nullptr);
  frame->setFormat(fmt);
  std::array<PlaneLayout, kMaxFramePlanes> layout{};
  size_t layoutTotal = 0;
  ASSERT_TRUE(makePaddedLayout(fmt, static_cast<size_t>(pad), layout, &layoutTotal));
  ASSERT_TRUE(frame->setPlaneLayout(3, layout));
  frame->setSize(layoutTotal);
  std::memset(frame->data(), 0x5A, layoutTotal);

  OverlayParams params;
  params.startX = 5;
  params.startY = 18;
  params.factor = 1;  // 大号字符，超出底部与右侧
  BitmapOverlay overlay(params, std::make_shared<test::FakeClock>());
  EXPECT_TRUE(overlay.apply(*frame).has_value());

  const size_t rowBytes = planeRowBytes(fmt.pixelFormat, fmt.width, 0);
  for (size_t row = 0; row < static_cast<size_t>(fmt.height); ++row) {
    const uint8_t* rowPtr = frame->data() + row * layout[0].stride;
    for (size_t p = rowBytes; p < layout[0].stride; ++p) {
      ASSERT_EQ(rowPtr[p], 0x5A) << "row " << row << " padding " << p;
    }
  }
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
