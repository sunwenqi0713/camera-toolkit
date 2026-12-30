/**
 * @file rtp_packetizer.cpp
 * @brief RtpPacketizer 实现（H264 访问单元 → RTP 单 NAL / FU-A 分片）
 *
 * 约定：
 *  - 一次 packetize 处理一个完整访问单元（AU）；
 *  - 时间戳由 AU 的 MediaTime 按 90 kHz 有理数换算，同一 AU 内所有 NAL 及分片共享；
 *  - 仅最后一个 NAL 的最后一个 RTP 包置 Marker，FU-A 的 End 位只表示该 NAL 结束；
 *  - 显式按大端写 RTP 头，Packet::marker 与实际 RTP 头保持一致；
 *  - 解析失败、容量不足或 emit 返回错误时立即停止并返回错误。
 */
#include "camera_toolkit/infra/rtp_packetizer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "camera_toolkit/core/logger.h"

namespace camera_toolkit {

namespace {

constexpr uint8_t H264_PAYLOAD_TYPE = 96;
constexpr uint8_t FU_A_TYPE = 28;
constexpr std::size_t RTP_HEADER_SIZE = 12;
constexpr std::size_t MAX_OUTBUF_SIZE = 10 * 1024;
constexpr int MAX_PACKET_LENGTH = static_cast<int>(MAX_OUTBUF_SIZE) - 14;

void writeU16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
  p[1] = static_cast<uint8_t>(v & 0xFF);
}

void writeU32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
  p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
  p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
  p[3] = static_cast<uint8_t>(v & 0xFF);
}

struct NalSpan {
  std::size_t offset = 0;  ///< NAL 头在 AU 缓冲区中的偏移
  std::size_t length = 0;  ///< 含 NAL 头的字节数
};

/**
 * @brief 从 from 开始查找 Annex B 起始码，优先匹配 4 字节起始码
 */
bool findStartCode(const std::vector<uint8_t>& buf, std::size_t from, std::size_t* codePos, std::size_t* codeLen) {
  const std::size_t n = buf.size();
  if (n < 3 || from >= n) return false;
  for (std::size_t i = from; i + 3 <= n; ++i) {
    if (i + 4 <= n && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) {
      *codePos = i;
      *codeLen = 4;
      return true;
    }
    if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
      *codePos = i;
      *codeLen = 3;
      return true;
    }
  }
  return false;
}

/**
 * @brief 拆分 Annex B 码流为 NAL 列表（跳过空 NAL）
 * @return 未找到任何起始码或没有有效 NAL 时返回 false
 */
bool parseNals(const std::vector<uint8_t>& buf, std::vector<NalSpan>* out) {
  std::size_t cursor = 0;
  bool sawStartCode = false;
  while (true) {
    std::size_t codePos = 0;
    std::size_t codeLen = 0;
    if (!findStartCode(buf, cursor, &codePos, &codeLen)) break;
    sawStartCode = true;
    const std::size_t dataStart = codePos + codeLen;
    std::size_t nextPos = 0;
    std::size_t nextLen = 0;
    const bool hasNext = findStartCode(buf, dataStart, &nextPos, &nextLen);
    const std::size_t dataEnd = hasNext ? nextPos : buf.size();
    if (dataEnd > dataStart) {
      out->push_back(NalSpan{dataStart, dataEnd - dataStart});
    }
    if (!hasNext) break;
    cursor = nextPos;
  }
  return sawStartCode && !out->empty();
}

/**
 * @brief MediaTime → 90 kHz RTP 时间戳（四舍五入到最近 tick，32 位截断）
 *
 * 微秒等非整除时基下必须四舍五入，否则截断误差会逐帧累积（如 33333us 的
 * 2999.97 tick 若截断为 2999，30fps 相邻帧将偏移 1 tick）。
 * @return 时间基非法时返回 false
 */
bool toRtpTimestamp(const MediaTime& t, uint32_t* ticks) {
  if (t.num <= 0 || t.den <= 0) return false;
#if defined(__SIZEOF_INT128__)
  const __int128 numerator = static_cast<__int128>(t.pts) * static_cast<__int128>(t.num) * 90000;
  const __int128 denominator = static_cast<__int128>(t.den);
  const __int128 rounded =
      numerator >= 0 ? (numerator + denominator / 2) / denominator
                     : -((-numerator + denominator / 2) / denominator);
  *ticks = static_cast<uint32_t>(static_cast<uint64_t>(rounded));
#else
  const long double seconds =
      static_cast<long double>(t.pts) * static_cast<long double>(t.num) / static_cast<long double>(t.den);
  *ticks = static_cast<uint32_t>(static_cast<int64_t>(std::llround(seconds * 90000.0L)));
#endif
  return true;
}

}  // namespace

class RtpPacketizer::Impl {
 public:
  explicit Impl(const PacketizerParams& params) : params_(params) {
    if (params_.maxPacketLength <= 0 || params_.maxPacketLength > MAX_PACKET_LENGTH) {
      throw std::invalid_argument("RtpPacketizer: maxPacketLength must be in [1, " +
                                  std::to_string(MAX_PACKET_LENGTH) + "]");
    }
    log::info("RtpPacketizer opened");
  }

  ~Impl() { log::info("RtpPacketizer closed"); }

  Result<void> packetize(const AccessUnit& au, const EmitPacket& emit) {
    if (!emit) {
      return makeError(ErrorCode::PacketizeFailed, "packetize requires an emit callback");
    }
    if (au.annexB.empty()) return ok();

    std::vector<NalSpan> nals;
    if (!parseNals(au.annexB, &nals)) {
      return makeError(ErrorCode::PacketizeFailed, "no valid H.264 NAL unit in access unit");
    }

    uint32_t timestamp = 0;
    if (!toRtpTimestamp(au.time, &timestamp)) {
      return makeError(ErrorCode::PacketizeFailed, "invalid media time base in access unit");
    }

    const std::size_t maxPayload = static_cast<std::size_t>(params_.maxPacketLength);
    for (std::size_t i = 0; i < nals.size(); ++i) {
      const NalSpan& nal = nals[i];
      const bool lastNal = (i + 1 == nals.size());

      if (nal.length <= maxPayload) {
        const bool marker = lastNal;
        const std::size_t outSize = RTP_HEADER_SIZE + nal.length;
        if (outSize > MAX_OUTBUF_SIZE) {
          return makeError(ErrorCode::PacketizeFailed, "RTP packet exceeds maximum size");
        }
        Packet pkt;
        pkt.data.resize(outSize);
        writeRtpHeader(pkt.data.data(), marker, timestamp);
        std::memcpy(pkt.data.data() + RTP_HEADER_SIZE, au.annexB.data() + nal.offset, nal.length);
        pkt.marker = marker;
        auto r = emit(pkt);
        if (!r) return r.error();
        continue;
      }

      // FU-A 分片：分片载荷为 NAL 头之后的字节
      const std::size_t payloadLen = nal.length - 1;
      const uint8_t nalHeader = au.annexB[nal.offset];
      std::size_t fragOffset = 0;
      while (fragOffset < payloadLen) {
        const std::size_t chunk = std::min(maxPayload, payloadLen - fragOffset);
        const bool start = (fragOffset == 0);
        const bool end = (fragOffset + chunk == payloadLen);
        const bool marker = end && lastNal;
        const std::size_t outSize = RTP_HEADER_SIZE + 2 + chunk;
        if (outSize > MAX_OUTBUF_SIZE) {
          return makeError(ErrorCode::PacketizeFailed, "RTP FU-A packet exceeds maximum size");
        }
        Packet pkt;
        pkt.data.resize(outSize);
        writeRtpHeader(pkt.data.data(), marker, timestamp);
        // FU indicator: F + NRI 取自原 NAL 头，类型为 FU-A(28)
        pkt.data[RTP_HEADER_SIZE] = static_cast<uint8_t>((nalHeader & 0xE0) | FU_A_TYPE);
        // FU header: S | E | 原始 NAL 类型
        uint8_t fuHeader = static_cast<uint8_t>(nalHeader & 0x1F);
        if (start) fuHeader |= 0x80;
        if (end) fuHeader |= 0x40;
        pkt.data[RTP_HEADER_SIZE + 1] = fuHeader;
        std::memcpy(pkt.data.data() + RTP_HEADER_SIZE + 2, au.annexB.data() + nal.offset + 1 + fragOffset, chunk);
        pkt.marker = marker;
        auto r = emit(pkt);
        if (!r) return r.error();
        fragOffset += chunk;
      }
    }
    return ok();
  }

 private:
  void writeRtpHeader(uint8_t* out, bool marker, uint32_t timestamp) {
    out[0] = 0x80;  // V=2, P=0, X=0, CC=0
    out[1] = static_cast<uint8_t>((marker ? 0x80 : 0x00) | (H264_PAYLOAD_TYPE & 0x7F));
    writeU16(out + 2, seqNum_++);
    writeU32(out + 4, timestamp);
    writeU32(out + 8, params_.ssrc);
  }

  PacketizerParams params_;
  uint16_t seqNum_ = 0;
};

RtpPacketizer::RtpPacketizer(const PacketizerParams& params) : impl_(std::make_unique<Impl>(params)) {}

RtpPacketizer::~RtpPacketizer() = default;

Result<void> RtpPacketizer::packetize(const AccessUnit& au, const EmitPacket& emit) {
  return impl_->packetize(au, emit);
}

}  // namespace camera_toolkit
