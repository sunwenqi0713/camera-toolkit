/**
 * @file startup_gate.h
 * @brief 启动门：工作线程创建完成后统一放行，失败/取消时统一退出（内部实现）
 */
#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>

#include "camera_toolkit/core/stoppable_thread.h"

namespace camera_toolkit {
namespace detail {

class StartupGate {
 public:
  /** @brief 工作线程入口等待：门打开且未取消才返回 true */
  bool wait(const StopToken& st) {
    std::unique_lock<std::mutex> lk(mutex_);
    cv_.wait(lk, [&] { return open_ || cancelled_ || cancelRequested_.load() || st.stop_requested(); });
    return open_ && !cancelled_ && !cancelRequested_.load() && !st.stop_requested();
  }

  /** @brief 在同一临界区内发布状态并打开启动门 */
  bool tryOpen(const std::function<void()>& publish) {
    std::unique_lock<std::mutex> lk(mutex_);
    if (cancelled_ || cancelRequested_.load()) return false;
    publish();
    open_ = true;
    lk.unlock();
    cv_.notify_all();
    return true;
  }

  /** @brief 取消启动（幂等，可先于线程等待调用） */
  void cancel() noexcept {
    cancelRequested_.store(true, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lk(mutex_);
      cancelled_ = true;
    }
    cv_.notify_all();
  }

  bool cancelled() const noexcept { return cancelled_ || cancelRequested_.load(); }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  bool open_ = false;
  bool cancelled_ = false;
  std::atomic<bool> cancelRequested_{false};
};

}  // namespace detail
}  // namespace camera_toolkit
