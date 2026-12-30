/**
 * @file test_rtp_packetizer.cpp
 * @brief RtpPacketizer 单元测试：按访问单元打包、MediaTime→90kHz 换算、FU-A 与错误传播
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "camera_toolkit/infra/rtp_packetizer.h"

namespace {

using namespace camera_toolkit;

bool rtpMarker(const Packet& p) { return (p.data[1] & 0x80) != 0; }
int rtpPayloadType(const Packet& p) { return p.data[1] & 0x7f; }
uint16_t rtpSeqNo(const Packet& p) { return static_cast<uint16_t>((p.data[2] << 8) | p.data[3]); }
uint32_t rtpTimestamp(const Packet& p) {
  return (static_cast<uint32_t>(p.data[4]) << 24) | (static_cast<uint32_t>(p.data[5]) << 16) |
         (static_cast<uint32_t>(p.data[6]) << 8) | static_cast<uint32_t>(p.data[7]);
}

std::vector<uint8_t> makeNal(uint8_t header, int payloadSize, uint8_t seed) {
  std::vector<uint8_t> nal;
  nal.push_back(header);
  for (int i = 0; i < payloadSize; ++i) nal.push_back(static_cast<uint8_t>((seed + i) & 0xff));
  return nal;
}

void appendNal(std::vector<uint8_t>& au, const std::vector<uint8_t>& nal, bool fourByteStartCode) {
  if (fourByteStartCode) au.push_back(0);
  au.push_back(0);
  au.push_back(0);
  au.push_back(1);
  au.insert(au.end(), nal.begin(), nal.end());
}

AccessUnit makeAu(std::vector<uint8_t> annexB, MediaTime time = MediaTime{0, 1, 30}) {
  AccessUnit au;
  au.annexB = std::move(annexB);
  au.time = time;
  return au;
}

/** @brief 打包一个 AU，收集全部包 */
std::vector<Packet> packetizeAll(RtpPacketizer& packer, const AccessUnit& au) {
  std::vector<Packet> packets;
  auto r = packer.packetize(au, [&](const Packet& p) -> Result<void> {
    packets.push_back(p);
    return ok();
  });
  EXPECT_TRUE(r.has_value()) << (r ? std::string() : r.error().message());
  return packets;
}

/** @brief 将 RTP 包（单 NAL 或 FU-A）重组回完整 NAL 列表 */
std::vector<std::vector<uint8_t>> depacketize(const std::vector<Packet>& packets) {
  std::vector<std::vector<uint8_t>> nals;
  std::vector<uint8_t> current;
  bool inFu = false;
  for (const auto& p : packets) {
    const uint8_t* payload = p.data.data() + 12;
    const size_t len = p.data.size() - 12;
    const uint8_t type = payload[0] & 0x1F;
    if (type == 28) {
      const uint8_t fuIndicator = payload[0];
      const uint8_t fuHeader = payload[1];
      const bool start = (fuHeader & 0x80) != 0;
      const bool end = (fuHeader & 0x40) != 0;
      if (start) {
        current.clear();
        current.push_back(static_cast<uint8_t>((fuIndicator & 0xE0) | (fuHeader & 0x1F)));
        inFu = true;
      }
      current.insert(current.end(), payload + 2, payload + len);
      if (end) {
        nals.push_back(current);
        current.clear();
        inFu = false;
      }
    } else {
      EXPECT_FALSE(inFu);
      nals.emplace_back(payload, payload + len);
    }
  }
  EXPECT_FALSE(inFu);
  return nals;
}

}  // namespace

TEST(RtpPacketizerTest, SingleNaluOnePacketWithMarker) {
  RtpPacketizer packer(PacketizerParams{});
  const auto idr = makeNal(static_cast<uint8_t>((3 << 5) | 5), 200, 0x10);
  std::vector<uint8_t> bytes;
  appendNal(bytes, idr, true);
  auto packets = packetizeAll(packer, makeAu(bytes));

  ASSERT_EQ(packets.size(), 1u);
  EXPECT_EQ(rtpPayloadType(packets[0]), 96);
  EXPECT_TRUE(rtpMarker(packets[0]));
  EXPECT_TRUE(packets[0].marker);
  EXPECT_EQ(packets[0].data.size(), 12u + idr.size());
  EXPECT_TRUE(std::equal(idr.begin(), idr.end(), packets[0].data.begin() + 12));
}

TEST(RtpPacketizerTest, LargeNaluFragmentedFuA) {
  PacketizerParams params;
  params.maxPacketLength = 100;
  RtpPacketizer packer(params);
  const auto idr = makeNal(static_cast<uint8_t>((3 << 5) | 5), 350, 0x20);
  std::vector<uint8_t> bytes;
  appendNal(bytes, idr, true);

  auto packets = packetizeAll(packer, makeAu(bytes));
  ASSERT_GT(packets.size(), 1u);
  for (size_t i = 0; i < packets.size(); ++i) {
    EXPECT_LE(packets[i].data.size(), 12u + 2u + 100u);
    const uint8_t fuInd = packets[i].data[12];
    const uint8_t fuHdr = packets[i].data[13];
    EXPECT_EQ(static_cast<unsigned>(fuInd & 0x1F), 28u);
    EXPECT_EQ(static_cast<unsigned>(fuHdr & 0x1F), 5u);
    EXPECT_EQ((fuHdr & 0x80) != 0, i == 0);
    EXPECT_EQ((fuHdr & 0x40) != 0, i + 1 == packets.size());
    EXPECT_EQ(packets[i].marker, i + 1 == packets.size());
    EXPECT_EQ(rtpMarker(packets[i]), i + 1 == packets.size());
  }
  auto nals = depacketize(packets);
  ASSERT_EQ(nals.size(), 1u);
  EXPECT_EQ(nals[0], idr);
}

TEST(RtpPacketizerTest, SequenceNumberIncrementsAcrossAccessUnits) {
  RtpPacketizer packer(PacketizerParams{});
  std::vector<uint8_t> bytes;
  appendNal(bytes, makeNal(1, 50, 0x01), true);
  auto p1 = packetizeAll(packer, makeAu(bytes, MediaTime{0, 1, 30}));
  auto p2 = packetizeAll(packer, makeAu(bytes, MediaTime{1, 1, 30}));
  ASSERT_EQ(p1.size(), 1u);
  ASSERT_EQ(p2.size(), 1u);
  EXPECT_EQ(static_cast<uint16_t>(rtpSeqNo(p1[0]) + 1), rtpSeqNo(p2[0]));
}

TEST(RtpPacketizerTest, TimestampFromMediaTimeAt30FpsIncrements3000AndSkipIs6000) {
  RtpPacketizer packer(PacketizerParams{});
  std::vector<uint8_t> bytes;
  appendNal(bytes, makeNal(1, 20, 0x30), true);

  auto p0 = packetizeAll(packer, makeAu(bytes, MediaTime{0, 1, 30}));
  auto p1 = packetizeAll(packer, makeAu(bytes, MediaTime{1, 1, 30}));
  auto p2 = packetizeAll(packer, makeAu(bytes, MediaTime{2, 1, 30}));
  auto pSkip = packetizeAll(packer, makeAu(bytes, MediaTime{4, 1, 30}));  // 跳过一帧（pts=3）

  ASSERT_EQ(p0.size(), 1u);
  ASSERT_EQ(p1.size(), 1u);
  ASSERT_EQ(p2.size(), 1u);
  ASSERT_EQ(pSkip.size(), 1u);
  EXPECT_EQ(rtpTimestamp(p0[0]), 0u);
  EXPECT_EQ(rtpTimestamp(p1[0]) - rtpTimestamp(p0[0]), 3000u);
  EXPECT_EQ(rtpTimestamp(p2[0]) - rtpTimestamp(p1[0]), 3000u);
  EXPECT_EQ(rtpTimestamp(pSkip[0]) - rtpTimestamp(p2[0]), 6000u);
}

TEST(RtpPacketizerTest, TimestampSupportsOtherTimeBase) {
  RtpPacketizer packer(PacketizerParams{});
  std::vector<uint8_t> bytes;
  appendNal(bytes, makeNal(1, 10, 0x40), true);
  // 100 ms（时间基 1/1000）→ 9000 tick
  auto p = packetizeAll(packer, makeAu(bytes, MediaTime{100, 1, 1000}));
  ASSERT_EQ(p.size(), 1u);
  EXPECT_EQ(rtpTimestamp(p[0]), 9000u);
}

TEST(RtpPacketizerTest, MicrosecondTimeBaseRoundsToNearestRtpTick) {
  RtpPacketizer packer(PacketizerParams{});
  std::vector<uint8_t> bytes;
  appendNal(bytes, makeNal(1, 10, 0x40), true);

  // 30fps 采集时间戳为微秒时基：33333us = 2999.97 tick，四舍五入后仍相差 3000
  auto p0 = packetizeAll(packer, makeAu(bytes, MediaTime{0, 1, 1000000}));
  auto p1 = packetizeAll(packer, makeAu(bytes, MediaTime{33333, 1, 1000000}));
  auto p2 = packetizeAll(packer, makeAu(bytes, MediaTime{66667, 1, 1000000}));
  auto p3 = packetizeAll(packer, makeAu(bytes, MediaTime{100000, 1, 1000000}));
  auto pSkip = packetizeAll(packer, makeAu(bytes, MediaTime{166667, 1, 1000000}));  // 跳过 1 帧
  ASSERT_EQ(p0.size(), 1u);
  ASSERT_EQ(p1.size(), 1u);
  ASSERT_EQ(p2.size(), 1u);
  ASSERT_EQ(p3.size(), 1u);
  ASSERT_EQ(pSkip.size(), 1u);
  EXPECT_EQ(rtpTimestamp(p0[0]), 0u);
  EXPECT_EQ(rtpTimestamp(p1[0]), 3000u);
  EXPECT_EQ(rtpTimestamp(p2[0]), 6000u);
  EXPECT_EQ(rtpTimestamp(p3[0]), 9000u);
  EXPECT_EQ(rtpTimestamp(pSkip[0]) - rtpTimestamp(p3[0]), 6000u);
}

TEST(RtpPacketizerTest, AccessUnitSharesTimestampAndOnlyLastPacketHasMarker) {
  PacketizerParams params;
  params.maxPacketLength = 100;
  RtpPacketizer packer(params);

  const auto sps = makeNal(static_cast<uint8_t>(0x60 | 7), 8, 0x10);
  const auto pps = makeNal(static_cast<uint8_t>(0x60 | 8), 4, 0x20);
  const auto idr = makeNal(static_cast<uint8_t>(0x60 | 5), 250, 0x30);
  std::vector<uint8_t> au;
  appendNal(au, sps, true);   // 4 字节起始码
  appendNal(au, pps, false);  // 3 字节起始码
  appendNal(au, idr, false);  // 3 字节起始码

  auto packets = packetizeAll(packer, makeAu(au, MediaTime{100, 1, 1000}));
  ASSERT_EQ(packets.size(), 5u);  // SPS 1 + PPS 1 + IDR 3
  for (size_t i = 0; i < packets.size(); ++i) {
    EXPECT_EQ(rtpTimestamp(packets[i]), 9000u) << "packet " << i;
    EXPECT_EQ(packets[i].marker, rtpMarker(packets[i])) << "packet " << i;
    EXPECT_EQ(rtpMarker(packets[i]), i + 1 == packets.size()) << "packet " << i;
    if (i > 0) {
      EXPECT_EQ(rtpSeqNo(packets[i]), static_cast<uint16_t>(rtpSeqNo(packets[i - 1]) + 1));
    }
  }

  // IDR 的 FU-A 分片：首片 S=1，末片 E=1，仅末片（也是全区最后一个包）带 Marker
  for (size_t i = 2; i < packets.size(); ++i) {
    const uint8_t fuInd = packets[i].data[12];
    const uint8_t fuHdr = packets[i].data[13];
    EXPECT_EQ(static_cast<unsigned>(fuInd & 0x1F), 28u);
    EXPECT_EQ(static_cast<unsigned>(fuHdr & 0x1F), 5u);
    EXPECT_EQ((fuHdr & 0x80) != 0, i == 2u);
    EXPECT_EQ((fuHdr & 0x40) != 0, i == 4u);
  }

  auto nals = depacketize(packets);
  ASSERT_EQ(nals.size(), 3u);
  EXPECT_EQ(nals[0], sps);
  EXPECT_EQ(nals[1], pps);
  EXPECT_EQ(nals[2], idr);
}

TEST(RtpPacketizerTest, FragmentedNonLastNalEndsWithoutMarker) {
  PacketizerParams params;
  params.maxPacketLength = 64;
  RtpPacketizer packer(params);

  const auto idr = makeNal(static_cast<uint8_t>(0x60 | 5), 200, 0x40);  // 需 4 个分片
  const auto trail = makeNal(static_cast<uint8_t>(0x40 | 1), 10, 0x50);
  std::vector<uint8_t> au;
  appendNal(au, idr, false);
  appendNal(au, trail, true);

  auto packets = packetizeAll(packer, makeAu(au));
  ASSERT_EQ(packets.size(), 5u);  // IDR 4 片 + trail 1 包

  const size_t idrFragments = 4;
  for (size_t i = 0; i < idrFragments; ++i) {
    const uint8_t fuHdr = packets[i].data[13];
    const bool end = (fuHdr & 0x40) != 0;
    EXPECT_EQ(end, i + 1 == idrFragments);
    EXPECT_FALSE(rtpMarker(packets[i]));
    EXPECT_FALSE(packets[i].marker);
  }
  EXPECT_TRUE(rtpMarker(packets.back()));
  EXPECT_TRUE(packets.back().marker);

  auto nals = depacketize(packets);
  ASSERT_EQ(nals.size(), 2u);
  EXPECT_EQ(nals[0], idr);
  EXPECT_EQ(nals[1], trail);
}

TEST(RtpPacketizerTest, EmitFailureStopsProductionAndPropagatesError) {
  PacketizerParams params;
  params.maxPacketLength = 32;
  RtpPacketizer packer(params);
  const auto idr = makeNal(static_cast<uint8_t>(0x60 | 5), 200, 0x60);
  std::vector<uint8_t> au;
  appendNal(au, idr, true);

  int callbacks = 0;
  auto r = packer.packetize(makeAu(au), [&](const Packet&) -> Result<void> {
    ++callbacks;
    return makeError(ErrorCode::SendFailed, "injected sink failure");
  });
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, ErrorCode::SendFailed);
  EXPECT_EQ(callbacks, 1);  // 首个包失败后立即停止，不再产出后续分片
}

TEST(RtpPacketizerTest, RejectsMalformedAccessUnitAndInvalidTimeBase) {
  RtpPacketizer packer(PacketizerParams{});
  std::vector<uint8_t> junk = {0x11, 0x22, 0x33};
  auto r1 = packer.packetize(makeAu(junk), [](const Packet&) -> Result<void> { return ok(); });
  ASSERT_FALSE(r1.has_value());
  EXPECT_EQ(r1.error().code, ErrorCode::PacketizeFailed);

  std::vector<uint8_t> bytes;
  appendNal(bytes, makeNal(1, 10, 0x70), true);
  MediaTime badTime{0, 0, 0};
  auto r2 = packer.packetize(makeAu(bytes, badTime), [](const Packet&) -> Result<void> { return ok(); });
  ASSERT_FALSE(r2.has_value());
  EXPECT_EQ(r2.error().code, ErrorCode::PacketizeFailed);
}

TEST(RtpPacketizerTest, EmptyAccessUnitProducesNoPackets) {
  RtpPacketizer packer(PacketizerParams{});
  int callbacks = 0;
  auto r = packer.packetize(AccessUnit{}, [&](const Packet&) -> Result<void> {
    ++callbacks;
    return ok();
  });
  EXPECT_TRUE(r.has_value());
  EXPECT_EQ(callbacks, 0);
}
