/**
 * @file system_clock.h
 * @brief IClock 的默认实现：基于 steady_clock 的单调毫秒时钟
 */
#pragma once

#include <chrono>

#include "camera_toolkit/domain/interfaces.h"

namespace camera_toolkit {

/**
 * @brief 单调时钟（生产实现）；测试可注入 FakeClock
 */
class SystemClock : public IClock {
 public:
  int64_t nowMillis() const override {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
  }
};

}  // namespace camera_toolkit
