/**
 * @file test_h264_nal.cpp
 * @brief 内部 Annex B NAL 解析器单元测试（SPS/PPS 匹配与 selfContained 判定）
 */
#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "infra/h264_nal.h"

using namespace camera_toolkit::detail;

namespace {

struct BitWriter {
  std::vector<uint8_t> bytes;
  int cur = 0;
  int bits = 0;

  void bit(int b) {
    cur = (cur << 1) | (b & 1);
    if (++bits == 8) {
      bytes.push_back(static_cast<uint8_t>(cur));
      cur = 0;
      bits = 0;
    }
  }
  void bitsv(uint32_t v, int n) {
    for (int i = n - 1; i >= 0; --i) bit((v >> i) & 1u);
  }
  void ue(uint32_t v) {
    uint32_t x = v + 1;
    int len = 0;
    while ((x >> (len + 1)) != 0) ++len;
    for (int i = 0; i < len; ++i) bit(0);
    bitsv(x, len + 1);
  }
  void se(int32_t v) { ue(v <= 0 ? static_cast<uint32_t>(-2 * v) : static_cast<uint32_t>(2 * v - 1)); }
  void rbspTrailing() {
    bit(1);
    while (bits != 0) bit(0);
  }
  std::vector<uint8_t> finish() {
    if (bits != 0) rbspTrailing();
    return bytes;
  }
};

std::vector<uint8_t> makeSps(uint32_t w, uint32_t h, uint32_t spsId) {
  BitWriter bw;
  bw.bitsv(0x42, 8);  // baseline profile
  bw.bitsv(0xC0, 8);
  bw.bitsv(0x1E, 8);
  bw.ue(spsId);
  bw.ue(0);  // log2_max_frame_num_minus4
  bw.ue(0);  // poc type 0
  bw.ue(0);  // log2_max_poc_lsb_minus4
  bw.ue(1);  // max_num_ref_frames
  bw.bit(0); // gaps
  bw.ue(w / 16 - 1);
  bw.ue(h / 16 - 1);
  bw.bit(1);  // frame_mbs_only
  bw.bit(1);  // direct_8x8_inference_flag
  bw.bit(0);  // cropping
  bw.bit(0);  // vui
  bw.rbspTrailing();
  std::vector<uint8_t> nal;
  nal.push_back(0x67);
  nal.insert(nal.end(), bw.bytes.begin(), bw.bytes.end());
  return nal;
}

std::vector<uint8_t> makePps(uint32_t ppsId, uint32_t spsId) {
  BitWriter bw;
  bw.ue(ppsId);
  bw.ue(spsId);
  bw.bit(0); // entropy coding
  bw.bit(0); // bottom field pic order
  bw.ue(0);
  bw.ue(0);
  bw.ue(0);
  bw.bit(0);
  bw.ue(0);
  bw.ue(0);
  bw.se(0);
  bw.bit(0);
  bw.bit(0);
  bw.rbspTrailing();
  std::vector<uint8_t> nal;
  nal.push_back(0x68);
  nal.insert(nal.end(), bw.bytes.begin(), bw.bytes.end());
  return nal;
}

void appendNal(std::vector<uint8_t>& out, const std::vector<uint8_t>& nal) {
  out.insert(out.end(), {0, 0, 0, 1});
  out.insert(out.end(), nal.begin(), nal.end());
}

}  // namespace

TEST(H264NalTest, MatchingSpsPpsBeforeIdrIsSelfContained) {
  std::vector<uint8_t> au;
  appendNal(au, makeSps(640, 480, 0));
  appendNal(au, makePps(0, 0));
  appendNal(au, {0x65, 0x88, 0x84, 0x21});
  const auto s = scanH264Nals(au.data(), au.size(), 640, 480);
  EXPECT_TRUE(s.idr);
  EXPECT_TRUE(s.selfContained);
}

TEST(H264NalTest, SizeMismatchIsNotSelfContained) {
  std::vector<uint8_t> au;
  appendNal(au, makeSps(640, 480, 0));
  appendNal(au, makePps(0, 0));
  appendNal(au, {0x65, 0x88, 0x84, 0x21});
  const auto s = scanH264Nals(au.data(), au.size(), 1280, 720);
  EXPECT_TRUE(s.idr);
  EXPECT_FALSE(s.selfContained);
}

TEST(H264NalTest, PpsReferencingDifferentSpsIsNotSelfContained) {
  std::vector<uint8_t> au;
  appendNal(au, makeSps(640, 480, 1));
  appendNal(au, makePps(0, 0));
  appendNal(au, {0x65, 0x88});
  const auto s = scanH264Nals(au.data(), au.size(), 640, 480);
  EXPECT_TRUE(s.idr);
  EXPECT_FALSE(s.selfContained);
}

TEST(H264NalTest, IdrWithoutParameterSetsIsNotSelfContained) {
  std::vector<uint8_t> au;
  appendNal(au, {0x65, 0x88});
  const auto s = scanH264Nals(au.data(), au.size(), 640, 480);
  EXPECT_TRUE(s.idr);
  EXPECT_FALSE(s.selfContained);
}

TEST(H264NalTest, NonIdrSliceWithParameterSetsIsNotIdr) {
  std::vector<uint8_t> au;
  appendNal(au, makeSps(640, 480, 0));
  appendNal(au, makePps(0, 0));
  appendNal(au, {0x61, 0x88, 0x84});
  const auto s = scanH264Nals(au.data(), au.size(), 640, 480);
  EXPECT_FALSE(s.idr);
  EXPECT_FALSE(s.selfContained);
}

TEST(H264NalTest, SplitsAnnexBNalsAndParsesFirstMbInSlice) {
  std::vector<uint8_t> stream;
  appendNal(stream, makeSps(640, 480, 0));
  appendNal(stream, {0x65, 0x88});  // first_mb=0 (ue '1' + padding)
  appendNal(stream, {0x61, 0x40});  // first_mb=1 (ue '010')

  std::vector<H264NalSpan> spans;
  ASSERT_TRUE(splitAnnexBNals(stream.data(), stream.size(), &spans));
  ASSERT_EQ(spans.size(), 3u);
  EXPECT_EQ(spans[0].startCodeOffset, 0u);
  EXPECT_TRUE(spans[0].isSps());
  EXPECT_TRUE(spans[1].isVcl());
  EXPECT_TRUE(spans[1].isIdr());
  EXPECT_TRUE(spans[2].isVcl());
  EXPECT_FALSE(spans[2].isIdr());

  std::uint32_t firstMb = 99;
  ASSERT_TRUE(h264SliceFirstMbInSlice(stream.data(), spans[1], &firstMb));
  EXPECT_EQ(firstMb, 0u);
  firstMb = 99;
  ASSERT_TRUE(h264SliceFirstMbInSlice(stream.data(), spans[2], &firstMb));
  EXPECT_EQ(firstMb, 1u);
}
