/**
 * @file stoppable_thread.h
 * @brief C++17 版 jthread：StoppableThread + StopToken
 *
 * std::jthread / std::stop_token 是 C++20 设施，而本项目基线为 C++17
 * （README 声明 GCC 7+ / Clang 5+）。此处以最小封装复刻 jthread 的两个核心语义：
 *   1) 析构自动 request_stop() + join()，杜绝 detach 泄漏与忘记 join 的 terminate；
 *   2) 协作式停止：线程体轮询 StopToken::stop_requested()。
 *
 * 接口刻意与 std::jthread 对齐：将来若全平台升级到 GCC 10+，可无缝替换。
 */
#pragma once

#include <atomic>
#include <memory>
#include <thread>
#include <utility>

namespace camera_toolkit {

/**
 * @brief 协作停止信号（复刻 std::stop_token）
 *
 * 内部用 shared_ptr<atomic_bool> 承载，保证 StoppableThread 移动后仍与线程体
 * 共享同一信号。
 */
class StopToken {
 public:
  bool stop_requested() const noexcept { return flag_ && flag_->load(std::memory_order_acquire); }

 private:
  friend class StoppableThread;
  friend class StopSource;
  explicit StopToken(std::shared_ptr<std::atomic_bool> flag) : flag_(std::move(flag)) {}
  std::shared_ptr<std::atomic_bool> flag_;
};

/**
 * @brief 稳定取消源：取消标志与可移动的线程句柄解耦
 *
 * 任意线程可安全调用 request_stop()；持有其 token() 的工作线程共享同一标志。
 * 便于流水线在启动/停止并发时只操作稳定状态，不访问正在移动赋值的线程对象。
 */
class StopSource {
 public:
  StopSource() : flag_(std::make_shared<std::atomic_bool>(false)) {}

  void request_stop() noexcept { flag_->store(true, std::memory_order_release); }
  bool stop_requested() const noexcept { return flag_->load(std::memory_order_acquire); }
  StopToken token() const noexcept { return StopToken(flag_); }

 private:
  std::shared_ptr<std::atomic_bool> flag_;
};

/**
 * @brief 可停止线程（复刻 std::jthread）
 *
 * 线程体签名为 void(StopToken)，通过 token 感知停止请求。
 */
class StoppableThread {
 public:
  StoppableThread() = default;

  /**
   * @brief 构造并启动线程
   * @param fn 线程体，接收一个 StopToken 参数
   */
  template <class Fn>
  explicit StoppableThread(Fn&& fn)
      : flag_(std::make_shared<std::atomic_bool>(false)),
        thread_([f = std::forward<Fn>(fn), tok = StopToken(flag_)]() mutable { f(tok); }) {}

  StoppableThread(StoppableThread&&) noexcept = default;
  StoppableThread& operator=(StoppableThread&& other) noexcept {
    if (this != &other) {
      stopAndJoin();
      flag_ = std::move(other.flag_);
      thread_ = std::move(other.thread_);
    }
    return *this;
  }
  StoppableThread(const StoppableThread&) = delete;
  StoppableThread& operator=(const StoppableThread&) = delete;

  ~StoppableThread() { stopAndJoin(); }

  /** @brief 请求停止（幂等，移动后安全） */
  void request_stop() noexcept {
    if (flag_) flag_->store(true, std::memory_order_release);
  }

  bool joinable() const noexcept { return thread_.joinable(); }
  void join() {
    if (thread_.joinable()) thread_.join();
  }

  /** @brief 获取用于外部检查的 token */
  StopToken get_stop_token() const { return StopToken(flag_); }

 private:
  void stopAndJoin() noexcept {
    request_stop();
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  std::shared_ptr<std::atomic_bool> flag_;
  std::thread thread_;
};

}  // namespace camera_toolkit
