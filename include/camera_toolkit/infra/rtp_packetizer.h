/**
 * @file rtp_packetizer.h
 * @brief H264 访问单元 → RTP (单 NAL / FU-A) 打包器（IPacketizer 实现）
 *
 * 基础设施层实现：把完整访问单元（Annex B 码流，可含多个 NAL）拆分为 RTP 包。
 * 时间戳直接由 AU 携带的 MediaTime（PTS + 有理时间基）换算为 90 kHz，不读取墙钟；
 * 同一 AU 内所有包共享同一时间戳，仅最后一个 NAL 的最后一个包设置 Marker。
 * 头文件零实现细节依赖（PIMPL 隐藏），仅暴露领域接口。
 */
#pragma once

#include <memory>

#include "camera_toolkit/domain/interfaces.h"

namespace camera_toolkit {

/**
 * @brief RTP 打包器
 *
 * 单个 NAL 若不超过 maxPacketLength 以单 NALU 模式打包，否则以 FU-A 分片打包。
 * packetize() 同步 emit 每个包（Packet 引用仅在回调内有效），序列号跨 AU 递增。
 */
class RtpPacketizer : public IPacketizer {
 public:
  /**
   * @brief 构造打包器
   * @param params 打包参数（maxPacketLength 必须位于 [1, 10224]）
   * @throws std::invalid_argument 参数非法
   */
  explicit RtpPacketizer(const PacketizerParams& params);
  ~RtpPacketizer() override;

  Result<void> packetize(const AccessUnit& au, const EmitPacket& emit) override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace camera_toolkit
