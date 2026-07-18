/**
 * @file ffmpeg_h264_encoder.h
 * @brief 基于 FFmpeg libavcodec 的 H264 视频编码器（IVideoEncoder 实现）
 *
 * 基础设施层实现：封装 libx264（H264）编码全过程。
 * - 对外仅暴露领域接口 IVideoEncoder，FFmpeg 依赖藏于 .cpp 的 PIMPL 中。
 * - 构造期不可用通过工厂 create() 返回 Result<unique_ptr>，绝不抛异常。
 */
#pragma once

#include <memory>

#include "camera_toolkit/domain/interfaces.h"

namespace camera_toolkit {

/**
 * @brief FFmpeg H264 编码器
 *
 * 采集帧（YUV420P）→ H264 比特流。通过工厂方法构造，运行期以 Result 表达失败。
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
   * @brief 编码一帧
   * @param input 只读输入视图（须为 YUV420P，字节数与内部缓冲区一致）
   * @return 成功返回拥有型 EncodedFrame；编码器暂无输出返回 ErrorCode::Again
   */
  Result<EncodedFrame> encode(const FrameView& input) override;

  /** @brief 运行期重配置（部分参数需重开编码器方能完全生效） */
  Result<void> reconfigure(const EncoderParams& params) override;

  /** @brief 请求下一帧为关键帧（I 帧）。线程安全：原子标志，由编码线程消费 */
  void requestKeyFrame() override;

  /**
   * @brief 故障恢复：释放并以当前参数重建全部 FFmpeg 资源
   *
   * encode 返回 EncodeFailed 后由编排层调用；失败可安全重复调用。
   */
  Result<void> reset() override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
  explicit FfmpegH264Encoder(std::unique_ptr<Impl> impl);
};

}  // namespace camera_toolkit
