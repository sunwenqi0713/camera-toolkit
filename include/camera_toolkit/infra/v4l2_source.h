/**
 * @file v4l2_source.h
 * @brief V4L2 视频采集源：IVideoSource + ICameraControl 的基础设施层实现
 *
 * - 工厂 create() 构造期返回 Result（不再抛异常出接口）；
 * - nextFrame() 产出拥有型 FramePtr（来自 FramePool），按协商出的实际格式与
 *   行跨距填充平面布局，DQBUF 后在所有退出路径归还内核缓冲区；
 * - 请求格式仅作协商输入：设备返回的宽高/像素格式在合法范围内即被接受，
 *   format() 返回协商后的实际格式，由工厂据此推导转换/编码计划；
 * - 媒体时间优先使用可验证的单调设备时间戳（相对首帧归零），缺失或倒退时回退
 *   到出队时刻的单调采集时刻；重置/重开流后校正新的时间原点；
 * - reset(Deadline) 在截止时间内重开设备，cancel() 可唤醒等待；
 * - 图像控制（亮度/对比度/饱和度）按 ICameraControl 与采集职责分离。
 */
#pragma once

#include <cstddef>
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
   * @param params 采集参数（设备名/分辨率/像素格式/帧率，作为协商请求）
   * @param pool 帧池，nextFrame 从中获取拥有型帧；其 capacityBytes 必须 >= V4L2 sizeimage
   * @return 成功返回实例；失败返回 Result 错误（内部异常被捕获并转换，绝不抛出）
   */
  static Result<std::unique_ptr<V4l2Source>> create(const SourceParams& params, std::shared_ptr<FramePool> pool);

  /**
   * @brief 工厂（内部按协商实际格式/stride 创建源帧池）
   * @param params 采集参数
   * @param frameCount 源帧池槽数
   *
   * 打开设备并完成格式协商后，按实际格式、行跨距与 sizeimage 计算单帧容量并创建帧池；
   * 可通过 framePool() 取得该池用于停机关闭唤醒。
   */
  static Result<std::unique_ptr<V4l2Source>> create(const SourceParams& params, std::size_t frameCount);

  ~V4l2Source() override;

  Result<void> start() override;
  Result<void> stop() override;
  Result<FramePtr> nextFrame(Duration timeout) override;
  FrameFormat format() const override;

  /**
   * @brief 故障恢复：在截止时间内关闭并重新打开/初始化设备，随后恢复采集流
   *
   * 成功返回仅表示设备已重新就绪（进入验证期），首个合法新帧才代表恢复交付。
   * 超时返回 Timeout，被 cancel() 打断返回 Cancelled。
   */
  Result<void> reset(Deadline deadline) override;

  /** @brief 唤醒阻塞中的 nextFrame/reset（幂等、线程安全，不关闭设备） */
  void cancel() noexcept override;

  /** @brief 采集使用的源帧池（create(params, frameCount) 时为内部创建） */
  std::shared_ptr<FramePool> framePool() const;

  std::optional<ControlRange> range(CameraControlId id) const override;
  Result<int> get(CameraControlId id) const override;
  Result<void> set(CameraControlId id, int value) override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
  explicit V4l2Source(std::unique_ptr<Impl> impl);
};

}  // namespace camera_toolkit
