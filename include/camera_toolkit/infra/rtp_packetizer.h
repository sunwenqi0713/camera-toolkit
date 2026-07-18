/**
 * @file rtp_packetizer.h
 * @brief H264 NAL → RTP (FU-A) 打包器（IPacketizer 实现）
 *
 * 基础设施层实现：把上一层交付的编码帧拆分为一个或多个 RTP 包。
 * 头文件零实现细节依赖（PIMPL 隐藏），仅暴露领域接口，便于上层面向接口编排与替身测试。
 * 时钟经由 IClock 注入，使 RTP 时间戳可确定性测试（修正旧代码直接读墙钟的抖动问题）。
 */
#pragma once
#include <memory>
#include <optional>
#include "camera_toolkit/domain/interfaces.h"
namespace camera_toolkit {

/**
 * @brief RTP 打包器：将编码帧的 NAL 单元打包为 RTP 包
 *
 * 单个 NAL 若不超过 maxPacketLength 以单 NALU 模式打包，否则以 FU-A 分片打包。
 * submit() 会拷贝调用方数据到内部缓冲区（拥有型，修正旧代码悬垂指针问题），
 * next() 反复取出下一个包直到当前帧耗尽返回 nullopt。
 */
class RtpPacketizer : public IPacketizer {
 public:
  RtpPacketizer(const PacketizerParams& params, std::shared_ptr<IClock> clock);
  ~RtpPacketizer() override;
  void submit(const EncodedFrame& frame) override;
  std::optional<Packet> next() override;
 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};
}
