/**
 * @file v4l2_source.h
 * @brief V4L2 视频采集源：IVideoSource + ICameraControl 的基础设施层实现
 *
 * 由旧的 capture.cpp（裸 Buffer + 抛异常）迁移而来，改为：
 * - 工厂 create() 构造期返回 Result（不再抛异常出接口）；
 * - nextFrame() 产出拥有型 FramePtr（来自 FramePool），修复了旧代码
 *   "跨调用持有内核缓冲区"导致的重入队竞态；
 * - 图像控制（亮度/对比度/饱和度）按 ICameraControl 与采集职责分离。
 */
#pragma once

#include <memory>
#include <optional>

#include "camera_toolkit/domain/interfaces.h"

namespace camera_toolkit {

/**
 * @brief 基于 V4L2 + MMAP 的视频采集源
 *
 * 同时实现采集接口 IVideoSource 与图像控制接口 ICameraControl。
 * 必须通过 create() 构造（构造期可能失败，以 Result 表达）。
 */
class V4l2Source : public IVideoSource, public ICameraControl {
 public:
  /**
   * @brief 工厂：打开并初始化设备
   * @param params 采集参数（设备名/分辨率/像素格式/帧率）
   * @param pool 帧池，nextFrame 从中获取拥有型帧；其 capacityBytes 必须 >= V4L2 sizeimage
   * @return 成功返回实例；失败返回 Result 错误（内部异常被捕获并转换，绝不抛出）
   */
  static Result<std::unique_ptr<V4l2Source>> create(const SourceParams& params, std::shared_ptr<FramePool> pool);

  ~V4l2Source() override;

  Result<void> start() override;
  Result<void> stop() override;
  Result<FramePtr> nextFrame(Duration timeout) override;
  FrameFormat format() const override;

  /**
   * @brief 故障恢复：关闭并重新打开/初始化设备，随后恢复采集流
   *
   * 覆盖 USB 拔插等场景（旧 fd 已失效，STREAMOFF/STREAMON 无法恢复）。
   * 成功返回后可直接继续 nextFrame；失败（如设备尚未回插）返回错误，
   * 由编排层按退避策略继续重试。
   */
  Result<void> reset() override;

  std::optional<ControlRange> range(CameraControlId id) const override;
  Result<int> get(CameraControlId id) const override;
  Result<void> set(CameraControlId id, int value) override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
  explicit V4l2Source(std::unique_ptr<Impl> impl);
};

}  // namespace camera_toolkit
