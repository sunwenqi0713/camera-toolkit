/**
 * @file bounded_queue.h
 * @brief 线程安全有界队列：流水线各阶段间传递数据 + 背压
 *
 * 队满时按 OverflowPolicy 处理：
 *  - Block：阻塞生产者（文件落盘等"不丢帧"场景）
 *  - DropOldest：丢弃最旧元素（实时推流"低延迟优先"场景）
 * 配合 StopToken 在停机时优雅唤醒，避免线程卡死在 wait 上。
 */
#pragma once

#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

#include "stoppable_thread.h"

namespace camera_toolkit {

/**
 * @brief 队满溢出策略
 */
enum class OverflowPolicy {
  Block,      /**< 阻塞生产者直到有空位 */
  DropOldest  /**< 丢弃队首最旧元素，保证低延迟 */
};

/**
 * @brief 有界阻塞队列
 * @tparam T 元素类型（应为可移动的拥有型对象，如 FramePtr / EncodedFrame）
 */
template <class T>
class BoundedQueue {
 public:
  explicit BoundedQueue(size_t capacity, OverflowPolicy policy = OverflowPolicy::DropOldest)
      : capacity_(capacity == 0 ? 1 : capacity), policy_(policy) {}

  /**
   * @brief 入队
   * @param item 元素（移动语义）
   * @param st 停止令牌
   * @param[out] dropped 若因 DropOldest 丢弃了旧元素则置 true
   * @return true 入队成功；false 表示队列已关闭或收到停止请求
   */
  bool push(T item, const StopToken& st, bool* dropped = nullptr) {
    if (dropped) *dropped = false;
    std::unique_lock<std::mutex> lk(mutex_);

    if (policy_ == OverflowPolicy::Block) {
      notFull_.wait(lk, [&] { return closed_ || st.stop_requested() || queue_.size() < capacity_; });
      if (closed_ || st.stop_requested()) return false;
    } else {  // DropOldest
      if (queue_.size() >= capacity_) {
        queue_.pop_front();
        if (dropped) *dropped = true;
      }
      if (closed_) return false;
    }

    queue_.push_back(std::move(item));
    lk.unlock();
    notEmpty_.notify_one();
    return true;
  }

  /**
   * @brief 出队（阻塞）
   * @param st 停止令牌
   * @return 元素；队列关闭且已排空、或收到停止请求时返回 nullopt
   */
  std::optional<T> pop(const StopToken& st) {
    std::unique_lock<std::mutex> lk(mutex_);
    notEmpty_.wait(lk, [&] { return closed_ || st.stop_requested() || !queue_.empty(); });

    if (st.stop_requested()) return std::nullopt;
    if (queue_.empty()) return std::nullopt;  // closed 且排空

    T item = std::move(queue_.front());
    queue_.pop_front();
    lk.unlock();
    notFull_.notify_one();
    return item;
  }

  /** @brief 关闭队列：唤醒所有等待者；消费者仍可取尽剩余元素 */
  void close() {
    {
      std::lock_guard<std::mutex> lk(mutex_);
      closed_ = true;
    }
    notEmpty_.notify_all();
    notFull_.notify_all();
  }

  size_t size() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return queue_.size();
  }

 private:
  const size_t capacity_;
  const OverflowPolicy policy_;
  mutable std::mutex mutex_;
  std::condition_variable notEmpty_;
  std::condition_variable notFull_;
  std::deque<T> queue_;
  bool closed_ = false;
};

}  // namespace camera_toolkit
