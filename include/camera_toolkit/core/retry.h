/**
 * @file retry.h
 * @brief 重试策略与指数退避：错误恢复的统一原语
 *
 * 所有阶段的恢复（设备重开、编码器重建、网络重连）共用同一套
 * RetryPolicy/Backoff，保证退避行为与"预算耗尽即 Faulted"语义一致。
 * 与 StopToken 配合的 interruptibleSleep 保证退避等待可被停机及时打断。
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <optional>
#include <thread>

#include "time.h"
#include "stoppable_thread.h"

namespace camera_toolkit {

/**
 * @brief 重试策略：次数预算 + 指数退避参数
 */
struct RetryPolicy {
  int maxAttempts = 5;          /**< 最大重试次数；负值表示无限重试 */
  Duration initialDelay{100};   /**< 首次重试前的等待 */
  Duration maxDelay{5000};      /**< 退避等待上限 */
  double multiplier = 2.0;      /**< 每次重试等待的放大倍数 */
};

/**
 * @brief 指数退避计数器
 *
 * 每次 next() 消耗一次重试预算并返回本次应等待的时长；预算耗尽返回 nullopt。
 * 恢复成功后调用 reset() 归还全部预算（下一次故障从头开始退避）。
 */
class Backoff {
 public:
  explicit Backoff(const RetryPolicy& policy) : policy_(policy), current_(policy.initialDelay) {}

  /** @brief 消耗一次预算；返回本次等待时长，预算耗尽返回 nullopt */
  std::optional<Duration> next() {
    if (policy_.maxAttempts >= 0 && attempt_ >= policy_.maxAttempts) return std::nullopt;
    ++attempt_;
    Duration delay = current_;
    auto scaled = static_cast<long long>(static_cast<double>(current_.count()) * policy_.multiplier);
    current_ = std::min(Duration(scaled), policy_.maxDelay);
    return delay;
  }

  /** @brief 恢复成功后归还预算 */
  void reset() {
    attempt_ = 0;
    current_ = policy_.initialDelay;
  }

  /** @brief 已消耗的重试次数 */
  int attempt() const noexcept { return attempt_; }

 private:
  RetryPolicy policy_;
  Duration current_;
  int attempt_ = 0;
};

/**
 * @brief 可中断睡眠：分片等待并轮询停止令牌
 * @return 完整睡满返回 true；因停止请求提前返回 false
 */
inline bool interruptibleSleep(const StopToken& st, Duration total) {
  constexpr Duration slice{20};
  auto remaining = total;
  while (remaining.count() > 0) {
    if (st.stop_requested()) return false;
    auto step = std::min(remaining, slice);
    std::this_thread::sleep_for(step);
    remaining -= step;
  }
  return !st.stop_requested();
}

}  // namespace camera_toolkit
