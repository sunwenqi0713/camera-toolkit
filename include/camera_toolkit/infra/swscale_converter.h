/**
 * @file swscale_converter.h
 * @brief 基于 FFmpeg swscale 的色彩/分辨率转换器（IFrameConverter 实现）
 *
 * 基础设施层实现：把上一层交付的输入帧视图转换为帧池分配的拥有型输出帧。
 * 头文件零 FFmpeg 依赖（PIMPL 隐藏），仅暴露领域接口，便于上层面向接口编排与替身测试。
 */
#pragma once

#include <memory>

#include "camera_toolkit/domain/interfaces.h"

namespace camera_toolkit {

/**
 * @brief swscale 转换器：将输入帧转换为目标像素格式/分辨率
 *
 * 通过 create() 工厂构造（构造期可能失败，不抛异常，改为返回 Result）。
 * 输出帧内存来自注入的 FramePool，实现内存复用与背压。
 */
class SwscaleConverter : public IFrameConverter {
 public:
  /**
   * @brief 创建转换器
   * @param params 转换参数（输入/输出的宽高与像素格式）
   * @param pool   输出帧池（容量须不小于目标帧字节数）
   * @return 成功返回实例；格式不支持/参数非法/资源分配失败返回对应 Error
   */
  static Result<std::unique_ptr<SwscaleConverter>> create(const ConverterParams& params, std::shared_ptr<FramePool> pool);

  ~SwscaleConverter() override;

  /** @brief 按输入帧的平面布局转换一帧，输出来自帧池的拥有型帧 */
  Result<FramePtr> convert(const VideoFrameView& input) override;

  /** @brief 输出帧格式 */
  FrameFormat outputFormat() const override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
  explicit SwscaleConverter(std::unique_ptr<Impl> impl);
};

}  // namespace camera_toolkit
