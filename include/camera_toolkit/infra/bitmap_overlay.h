/**
 * @file bitmap_overlay.h
 * @brief 位图时间戳叠加 BitmapOverlay（IOverlay 实现）
 *
 * 使用内置点阵字体在帧的 Y 平面上原地绘制时间戳，取代旧的 Timestamp 类。
 */
#pragma once

#include <memory>

#include "camera_toolkit/domain/interfaces.h"

namespace camera_toolkit {

/**
 * @brief 位图时间戳叠加实现
 */
class BitmapOverlay : public IOverlay {
 public:
  /**
   * @brief 构造函数
   * @param params 叠加参数（起始坐标、视频宽度、字号）
   * @param clock  时钟抽象（为未来确定性测试注入，当前显示串直接取墙钟）
   */
  BitmapOverlay(const OverlayParams& params, std::shared_ptr<IClock> clock);

  /**
   * @brief 析构函数
   */
  ~BitmapOverlay() override;

  /**
   * @brief 在帧的 Y 平面上原地绘制当前时间戳
   * @param frame 目标帧（其 data() 视为 Y 平面）
   * @return 成功返回 ok()；空帧返回 InvalidArgument
   */
  Result<void> apply(FrameBuffer& frame) override;

 private:
  class Impl;                    /**< PIMPL 前置声明 */
  std::unique_ptr<Impl> impl_;   /**< 实现指针 */
};

}  // namespace camera_toolkit
