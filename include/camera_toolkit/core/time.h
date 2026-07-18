/**
 * @file time.h
 * @brief 时长原语：全库统一的 Duration 别名
 *
 * 放在 core 层，使 core（retry/queue）、domain（接口超时）、application
 * （运行期配置）共用同一个时长类型，避免 std::chrono::milliseconds 与
 * Duration 两种写法并存。
 */
#pragma once

#include <chrono>

namespace camera_toolkit {

/** @brief 全库统一的时长类型（毫秒） */
using Duration = std::chrono::milliseconds;

}  // namespace camera_toolkit
