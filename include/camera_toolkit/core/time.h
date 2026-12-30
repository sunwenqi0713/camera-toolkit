/**
 * @file time.h
 * @brief 时长/截止时间原语：全库统一的 Duration 与 Deadline 别名
 */
#pragma once

#include <chrono>

namespace camera_toolkit {

/** @brief 全库统一的时长类型（毫秒） */
using Duration = std::chrono::milliseconds;

/** @brief 单调时钟截止时间（不依赖注入的日历/媒体时钟） */
using Deadline = std::chrono::steady_clock::time_point;

}  // namespace camera_toolkit
