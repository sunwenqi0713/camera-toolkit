/**
 * @file ffmpeg_h264_encoder.h
 * @brief 基于 FFmpeg libavcodec 的 H264 视频编码器（IVideoEncoder 实现）
 *
 * 基础设施层实现：封装 libx264（H264）编码全过程。
 * - 对外仅暴露领域接口 IVideoEncoder，FFmpeg 依赖藏于 .cpp 的 PIMPL 中。
 * - 同步 emit：一次 encode/drain 可输出零至多个完整访问单元（AccessUnit）。
 * - 构造期不可用通过工厂 create() 返回 Result<unique_ptr>，绝不抛异常。
 */
#pragma once

#include <memory>

#include "camera_toolkit/domain/interfaces.h"

namespace camera_toolkit {

/**
 * @brief FFmpeg H264 编码器
 *
 * 采集帧（YUV420P）→ H264 Annex B 访问单元。通过工厂方法构造，运行期以 Result 表达失败。
 */
class FfmpegH264Encoder : public IVideoEncoder {
 public:
  /**
   * @brief 工厂：创建并初始化编码器
   * @param params 编码参数
   * @return 成功返回编码器实例；初始化失败返回 ErrorCode::CodecInitFailed
   */
  static Result<std::unique_ptr<FfmpegH264Encoder>> create(const EncoderParams& params);

  ~FfmpegH264Encoder() override;

  /**
   * @brief 编码一帧，经 emit 同步输出零至多个完整访问单元
   *
   * 内部处理 EAGAIN：先取尽可用输出再重送输入。已进入排空态后拒绝普通输入。
   */
  Result<void> encode(const VideoFrameView& frame, const EmitAu& emit) override;

  /** @brief 流结束排空：送空帧并取包直至 EOF，尾帧全部经 emit 输出 */
  Result<void> drain(const EmitAu& emit) override;

  /** @brief 请求下一帧为关键帧（线程安全：仅置原子标志） */
  void requestKeyFrame() noexcept override;

  /**
   * @brief 故障恢复：释放并以当前参数重建全部 FFmpeg 资源
   *
   * 重建成功只表示进入验证期；由编排层等待含参数集的 IDR 后才确认恢复交付。
   * 失败时保持"未初始化"中间态（encode 返回 EncodeFailed），可安全重复调用。
   */
  Result<void> reset() override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
  explicit FfmpegH264Encoder(std::unique_ptr<Impl> impl);
};

}  // namespace camera_toolkit
