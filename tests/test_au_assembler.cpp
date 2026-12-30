/**
 * @file test_au_assembler.cpp
 * @brief 严格 Annex B H.264 访问单元组装器单元测试
 */
#include <gtest/gtest.h>

#include <cstdint>
#include <initializer_list>
#include <utility>
#include <vector>

#include "infra/h264_au_assembler.h"

using namespace camera_toolkit;
using namespace camera_toolkit::detail;

namespace {

std::vector<uint8_t> annexBNal(uint8_t header, std::initializer_list<uint8_t> payload) {
  std::vector<uint8_t> out{0, 0, 0, 1, header};
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

/** @brief 构造最小 VCL NAL：头 + ue(first_mb_in_slice) + 若干填充位 */
std::vector<uint8_t> vclNal(uint8_t type, uint32_t firstMb) {
  const uint32_t code = firstMb + 1;
  int len = 0;
  while ((code >> (len + 1)) != 0) ++len;
  std::vector<int> bits;
  for (int i = 0; i < len; ++i) bits.push_back(0);
  for (int i = len; i >= 0; --i) bits.push_back(static_cast<int>((code >> i) & 1u));
  while (bits.size() % 8 != 0) bits.push_back(0);
  std::vector<uint8_t> payload;
  for (std::size_t i = 0; i < bits.size(); i += 8) {
    uint8_t byte = 0;
    for (int j = 0; j < 8; ++j) byte = static_cast<uint8_t>((byte << 1) | bits[i + j]);
    payload.push_back(byte);
  }
  std::vector<uint8_t> out{0, 0, 0, 1, static_cast<uint8_t>(0x60 | type)};
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

std::vector<uint8_t> concat(std::initializer_list<std::vector<uint8_t>> parts) {
  std::vector<uint8_t> out;
  for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
  return out;
}

std::vector<uint8_t> spsNal() { return annexBNal(0x67, {0x42, 0xC0, 0x1E}); }
std::vector<uint8_t> ppsNal() { return annexBNal(0x68, {0xCE, 0x3C}); }

struct Collector {
  std::vector<H264AccessUnit> units;
  H264AuAssembler::Emit emit() {
    return [this](H264AccessUnit&& au) {
      units.push_back(std::move(au));
      return ok();
    };
  }
};

}  // namespace

TEST(H264AuAssemblerTest, HoldsTrailingAccessUnitUntilNextBoundaryOrFlush) {
  H264AuAssembler assembler(1024);
  Collector col;
  auto p1 = vclNal(5, 0);
  auto p2 = vclNal(1, 0);

  ASSERT_TRUE(assembler.pushPacket(p1.data(), p1.size(), true, 10, true, 8, col.emit()));
  EXPECT_TRUE(col.units.empty());
  EXPECT_EQ(assembler.bufferedBytes(), p1.size());

  ASSERT_TRUE(assembler.pushPacket(p2.data(), p2.size(), true, 11, false, 0, col.emit()));
  ASSERT_EQ(col.units.size(), 1u);
  EXPECT_EQ(col.units[0].annexB, p1);
  EXPECT_TRUE(col.units[0].hasPts);
  EXPECT_EQ(col.units[0].pts, 10);
  EXPECT_TRUE(col.units[0].hasDts);
  EXPECT_EQ(col.units[0].dts, 8);

  ASSERT_TRUE(assembler.flush(col.emit()));
  ASSERT_EQ(col.units.size(), 2u);
  EXPECT_EQ(col.units[1].annexB, p2);
  EXPECT_EQ(col.units[1].pts, 11);
  EXPECT_FALSE(col.units[1].hasDts);
}

TEST(H264AuAssemblerTest, MergesParameterSetPacketsIntoFollowingPicture) {
  H264AuAssembler assembler(1024);
  Collector col;
  auto sps = spsNal();
  auto pps = ppsNal();
  auto idr = vclNal(5, 0);
  auto pred = vclNal(1, 0);

  ASSERT_TRUE(assembler.pushPacket(sps.data(), sps.size(), false, 0, false, 0, col.emit()));
  ASSERT_TRUE(assembler.pushPacket(pps.data(), pps.size(), false, 0, false, 0, col.emit()));
  ASSERT_TRUE(assembler.pushPacket(idr.data(), idr.size(), true, 100, true, 90, col.emit()));
  EXPECT_TRUE(col.units.empty());  // 参数集 + IDR 仍待下一 AU 边界确认

  ASSERT_TRUE(assembler.pushPacket(pred.data(), pred.size(), true, 101, false, 0, col.emit()));
  ASSERT_EQ(col.units.size(), 1u);
  EXPECT_EQ(col.units[0].annexB, concat({sps, pps, idr}));
  EXPECT_EQ(col.units[0].pts, 100);
  EXPECT_TRUE(col.units[0].hasDts);
  EXPECT_EQ(col.units[0].dts, 90);

  ASSERT_TRUE(assembler.flush(col.emit()));
  ASSERT_EQ(col.units.size(), 2u);
  EXPECT_EQ(col.units[1].annexB, pred);
  EXPECT_EQ(col.units[1].pts, 101);
}

TEST(H264AuAssemblerTest, MergesContinuationSlicesAcrossPackets) {
  H264AuAssembler assembler(1024);
  Collector col;
  auto slice0 = vclNal(5, 0);
  auto slice1 = vclNal(5, 3);
  auto nextPic = vclNal(1, 0);

  ASSERT_TRUE(assembler.pushPacket(slice0.data(), slice0.size(), true, 1, false, 0, col.emit()));
  ASSERT_TRUE(assembler.pushPacket(slice1.data(), slice1.size(), true, 1, false, 0, col.emit()));
  EXPECT_TRUE(col.units.empty());
  EXPECT_EQ(assembler.bufferedBytes(), slice0.size() + slice1.size());

  ASSERT_TRUE(assembler.pushPacket(nextPic.data(), nextPic.size(), true, 2, false, 0, col.emit()));
  ASSERT_EQ(col.units.size(), 1u);
  EXPECT_EQ(col.units[0].annexB, concat({slice0, slice1}));
  EXPECT_EQ(col.units[0].pts, 1);

  ASSERT_TRUE(assembler.flush(col.emit()));
  ASSERT_EQ(col.units.size(), 2u);
  EXPECT_EQ(col.units[1].annexB, nextPic);
}

TEST(H264AuAssemblerTest, SplitsMultipleAccessUnitsInsideOnePacket) {
  H264AuAssembler assembler(1024);
  Collector col;
  auto first = vclNal(5, 0);
  auto second = vclNal(1, 0);
  auto packet = concat({first, second});

  ASSERT_TRUE(assembler.pushPacket(packet.data(), packet.size(), true, 7, false, 0, col.emit()));
  ASSERT_EQ(col.units.size(), 1u);
  EXPECT_EQ(col.units[0].annexB, first);
  EXPECT_EQ(col.units[0].pts, 7);

  ASSERT_TRUE(assembler.flush(col.emit()));
  ASSERT_EQ(col.units.size(), 2u);
  EXPECT_EQ(col.units[1].annexB, second);
  EXPECT_EQ(col.units[1].pts, 7);
}

TEST(H264AuAssemblerTest, RejectsOrphanContinuationSlice) {
  H264AuAssembler assembler(1024);
  Collector col;
  auto slice = vclNal(1, 2);
  auto r = assembler.pushPacket(slice.data(), slice.size(), true, 1, false, 0, col.emit());
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, ErrorCode::UnsupportedFormat);
  EXPECT_NE(r.error().detail.find("continuation"), std::string::npos);
  EXPECT_TRUE(col.units.empty());
}

TEST(H264AuAssemblerTest, RejectsNonAnnexBPacket) {
  H264AuAssembler assembler(1024);
  Collector col;
  const std::vector<uint8_t> raw{0x65, 0x88, 0x84};
  auto r = assembler.pushPacket(raw.data(), raw.size(), true, 1, false, 0, col.emit());
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, ErrorCode::UnsupportedFormat);
  EXPECT_TRUE(col.units.empty());
}

TEST(H264AuAssemblerTest, RejectsAccessUnitOverByteLimitWithoutPartialAppend) {
  H264AuAssembler assembler(8);  // SPS 恰好 8 字节，再追加 PPS 即超限
  Collector col;
  auto sps = spsNal();
  auto pps = ppsNal();
  ASSERT_EQ(sps.size(), 8u);
  ASSERT_TRUE(assembler.pushPacket(sps.data(), sps.size(), false, 0, false, 0, col.emit()));
  const std::size_t before = assembler.bufferedBytes();

  auto r = assembler.pushPacket(pps.data(), pps.size(), false, 0, false, 0, col.emit());
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, ErrorCode::AccessUnitTooLarge);
  EXPECT_EQ(assembler.bufferedBytes(), before);
  EXPECT_TRUE(col.units.empty());
}

TEST(H264AuAssemblerTest, RejectsMissingPtsOnFlush) {
  H264AuAssembler assembler(1024);
  Collector col;
  auto idr = vclNal(5, 0);
  ASSERT_TRUE(assembler.pushPacket(idr.data(), idr.size(), false, 0, false, 0, col.emit()));
  auto r = assembler.flush(col.emit());
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, ErrorCode::UnsupportedFormat);
  EXPECT_NE(r.error().detail.find("PTS"), std::string::npos);
  EXPECT_TRUE(col.units.empty());
}

TEST(H264AuAssemblerTest, RejectsPtsChangeWithinOneAccessUnit) {
  H264AuAssembler assembler(1024);
  Collector col;
  auto slice0 = vclNal(1, 0);
  auto slice1 = vclNal(1, 4);
  ASSERT_TRUE(assembler.pushPacket(slice0.data(), slice0.size(), true, 1, false, 0, col.emit()));
  auto r = assembler.pushPacket(slice1.data(), slice1.size(), true, 2, false, 0, col.emit());
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, ErrorCode::UnsupportedFormat);
  EXPECT_NE(r.error().detail.find("PTS"), std::string::npos);
}

TEST(H264AuAssemblerTest, AudStartsNewAccessUnit) {
  H264AuAssembler assembler(1024);
  Collector col;
  auto first = vclNal(5, 0);
  auto aud = annexBNal(0x09, {0x10});
  auto second = vclNal(1, 0);

  ASSERT_TRUE(assembler.pushPacket(first.data(), first.size(), true, 1, false, 0, col.emit()));
  auto packet2 = concat({aud, second});
  ASSERT_TRUE(assembler.pushPacket(packet2.data(), packet2.size(), true, 2, false, 0, col.emit()));
  ASSERT_EQ(col.units.size(), 1u);
  EXPECT_EQ(col.units[0].annexB, first);

  ASSERT_TRUE(assembler.flush(col.emit()));
  ASSERT_EQ(col.units.size(), 2u);
  EXPECT_EQ(col.units[1].annexB, concat({aud, second}));
  EXPECT_EQ(col.units[1].pts, 2);
}
