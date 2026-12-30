/**
 * @file capture_time.h
 * @brief 采集媒体时间跟踪（设计 4.3：优先可验证单调设备时间戳，缺失时回退单调采集时刻）
 *
 * 纯标准库 + 核心类型，header-only，便于在无 V4L2 环境做确定性单元测试。
 */
#pragma once

#include <cstdint>

#include "camera_toolkit/core/frame.h"

namespace camera_toolkit {
namespace detail {

/**
 * @brief 一次采集交付时可用的时间来源（由 V4L2 等适配器在 DQBUF 后填写）
 */
struct CaptureTimestamp {
  bool hasDeviceTimestamp = false;   ///< 驱动提供非零设备时间戳
  bool deviceMonotonic = false;      ///< 驱动声明该时间戳来自单调时钟（如 V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC）
  std::int64_t deviceTimestampUs = 0;
  std::int64_t captureMonotonicUs = 0;  ///< 出队时刻的单调时钟微秒计数（回退时间源）
};

/**
 * @brief 采集媒体时间跟踪器
 *
 * - 优先使用可验证的单调设备时间戳：声明单调、非零且相对上一设备时间戳不倒退；
 * - 设备时间戳缺失、非单调或倒退时，从该帧起回退到单调采集时刻，直到 reset() 不再切回，
 *   保证同一时间线不混用两个时钟；
 * - 相对首帧归零，输出微秒时基（1/1000000），并保证单调不减（时钟差异时钳制到上一输出值）；
 * - reset() 丢弃原点与设备时间戳可信状态，用于重开设备/重启流后的新时间原点。
 */
class CaptureTimeTracker {
 public:
  void reset() noexcept {
    hasOrigin_ = false;
    deviceMode_ = true;
    hasLastDeviceUs_ = false;
    captureOriginUs_ = 0;
    deviceOriginUs_ = 0;
    lastDeviceUs_ = 0;
    lastOutputUs_ = 0;
  }

  MediaTime next(const CaptureTimestamp& ts) noexcept {
    const bool deviceUsable = deviceMode_ && ts.hasDeviceTimestamp && ts.deviceMonotonic &&
                              ts.deviceTimestampUs > 0 &&
                              (!hasLastDeviceUs_ || ts.deviceTimestampUs >= lastDeviceUs_);
    if (deviceMode_ && !deviceUsable) {
      deviceMode_ = false;  // 回退到单调采集时刻；reset() 前不再切回
    }
    if (!hasOrigin_) {
      hasOrigin_ = true;
      captureOriginUs_ = ts.captureMonotonicUs;
      deviceOriginUs_ = ts.deviceTimestampUs;
    }

    std::int64_t relUs = 0;
    if (deviceMode_) {
      hasLastDeviceUs_ = true;
      lastDeviceUs_ = ts.deviceTimestampUs;
      relUs = ts.deviceTimestampUs - deviceOriginUs_;
    } else {
      relUs = ts.captureMonotonicUs - captureOriginUs_;
    }
    if (relUs < 0) relUs = 0;
    if (relUs < lastOutputUs_) relUs = lastOutputUs_;
    lastOutputUs_ = relUs;
    return MediaTime{relUs, 1, 1000000};
  }

  bool deviceTimestampsActive() const noexcept { return deviceMode_; }

 private:
  bool hasOrigin_ = false;
  bool deviceMode_ = true;
  bool hasLastDeviceUs_ = false;
  std::int64_t captureOriginUs_ = 0;
  std::int64_t deviceOriginUs_ = 0;
  std::int64_t lastDeviceUs_ = 0;
  std::int64_t lastOutputUs_ = 0;
};

}  // namespace detail
}  // namespace camera_toolkit
