/**
 * @file test_rtp_packetizer.cpp
 * @brief RtpPacketizer 单元测试（注入 FakeClock，确定性时间戳）
 */
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "camera_toolkit/infra/rtp_packetizer.h"
#include "support/fakes.h"

namespace {

using namespace camera_toolkit;

/** @brief 构造带 4 字节起始码的 H264 NAL 编码帧 */
EncodedFrame makeEncodedFrame(uint8_t naluType, int payloadSize) {
  EncodedFrame f;
  f.data = {0x00, 0x00, 0x00, 0x01};
  f.data.push_back(static_cast<uint8_t>((3 << 5) | (naluType & 0x1f)));  // nri=3
  for (int i = 0; i < payloadSize; ++i) f.data.push_back(static_cast<uint8_t>(i & 0xff));
  f.type = NalType::I;
  return f;
}

bool rtpMarker(const Packet& p) { return (p.data[1] & 0x80) != 0; }
int rtpPayloadType(const Packet& p) { return p.data[1] & 0x7f; }
uint16_t rtpSeqNo(const Packet& p) { return static_cast<uint16_t>((p.data[2] << 8) | p.data[3]); }

std::shared_ptr<test::FakeClock> makeClock() { return std::make_shared<test::FakeClock>(); }

}  // namespace

TEST(RtpPacketizerTest, SingleNaluOnePacketWithMarker) {
  RtpPacketizer packer(PacketizerParams{}, makeClock());
  packer.submit(makeEncodedFrame(/*IDR*/ 5, 200));

  auto pkt = packer.next();
  ASSERT_TRUE(pkt.has_value());
  EXPECT_EQ(rtpPayloadType(*pkt), 96);
  EXPECT_TRUE(rtpMarker(*pkt));       // 单包即末包
  EXPECT_TRUE(pkt->marker);
  EXPECT_FALSE(packer.next().has_value());  // 无更多包
}

TEST(RtpPacketizerTest, LargeNaluFragmentedFuA) {
  PacketizerParams params;
  params.maxPacketLength = 100;
  RtpPacketizer packer(params, makeClock());
  packer.submit(makeEncodedFrame(/*IDR*/ 5, 350));  // 需 FU-A 分片

  int count = 0;
  bool lastMarker = false;
  uint16_t firstSeq = 0;
  while (auto pkt = packer.next()) {
    if (count == 0) firstSeq = rtpSeqNo(*pkt);
    lastMarker = rtpMarker(*pkt);
    ++count;
  }
  EXPECT_GT(count, 1);          // 确实分片了
  EXPECT_TRUE(lastMarker);      // 末片带 marker
  (void)firstSeq;
}

TEST(RtpPacketizerTest, SequenceNumberIncrements) {
  RtpPacketizer packer(PacketizerParams{}, makeClock());
  packer.submit(makeEncodedFrame(1, 50));
  auto p1 = packer.next();
  packer.submit(makeEncodedFrame(1, 50));
  auto p2 = packer.next();
  ASSERT_TRUE(p1 && p2);
  EXPECT_EQ(static_cast<uint16_t>(rtpSeqNo(*p1) + 1), rtpSeqNo(*p2));
}

TEST(RtpPacketizerTest, TimestampDerivedFromInjectedClock) {
  auto c = makeClock();
  c->set(1000);
  RtpPacketizer packer(PacketizerParams{}, c);  // startMillis = 1000
  c->set(1100);                                 // +100ms → +9000 (90kHz)
  packer.submit(makeEncodedFrame(1, 50));
  auto pkt = packer.next();
  ASSERT_TRUE(pkt.has_value());
  uint32_t ts = (static_cast<uint32_t>(pkt->data[4]) << 24) | (static_cast<uint32_t>(pkt->data[5]) << 16) |
                (static_cast<uint32_t>(pkt->data[6]) << 8) | static_cast<uint32_t>(pkt->data[7]);
  EXPECT_EQ(ts, 9000u);
}
