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

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

#include "stoppable_thread.h"
#include "time.h"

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
    T evicted{};
    {
      std::unique_lock<std::mutex> lk(mutex_);
      if (closed_ || cancelled_ || st.stop_requested()) return false;

      if (policy_ == OverflowPolicy::Block) {
        notFull_.wait(lk, [&] { return closed_ || cancelled_ || st.stop_requested() || queue_.size() < capacity_; });
        if (closed_ || cancelled_ || st.stop_requested()) return false;
      } else {  // DropOldest：先确认仍可写入，再淘汰最旧元素
        if (queue_.size() >= capacity_) {
          evicted = std::move(queue_.front());
          queue_.pop_front();
          if (dropped) *dropped = true;
        }
      }

      queue_.push_back(std::move(item));
      const size_t depth = queue_.size();
      if (depth > peakSize_.load(std::memory_order_relaxed)) {
        peakSize_.store(depth, std::memory_order_relaxed);
      }
    }
    (void)evicted;  // 仅 DropOldest 路径写入，锁外析构
    notEmpty_.notify_one();
    return true;
  }

  /**
   * @brief 出队（阻塞）
   * @param st 停止令牌
   * @return 元素；队列被取消、收到停止请求、或关闭且已排空时返回 nullopt
   */
  std::optional<T> pop(const StopToken& st) {
    std::unique_lock<std::mutex> lk(mutex_);
    notEmpty_.wait(lk, [&] { return cancelled_ || closed_ || st.stop_requested() || !queue_.empty(); });

    if (cancelled_ || st.stop_requested()) return std::nullopt;
    if (queue_.empty()) return std::nullopt;  // closed 且排空

    T item = std::move(queue_.front());
    queue_.pop_front();
    lk.unlock();
    notFull_.notify_one();
    return item;
  }

  /**
   * @brief 带截止时间的出队（用于验证期等需要超时的等待）
   * @return 元素；停止/取消/关闭且无元素或到达截止时间返回 nullopt
   */
  std::optional<T> popUntil(const StopToken& st, Deadline deadline) {
    std::unique_lock<std::mutex> lk(mutex_);
    notEmpty_.wait_until(lk, deadline, [&] {
      return cancelled_ || closed_ || st.stop_requested() || !queue_.empty();
    });
    if (cancelled_ || st.stop_requested()) return std::nullopt;
    if (queue_.empty()) return std::nullopt;
    T item = std::move(queue_.front());
    queue_.pop_front();
    lk.unlock();
    notFull_.notify_one();
    return item;
  }

  /**
   * @brief 非阻塞出队：队列为空时立即返回 nullopt
   *
   * 供输出侧在重连等场景下清空已排队的旧数据，避免阻塞消费者。
   */
  std::optional<T> tryPop() {
    std::unique_lock<std::mutex> lk(mutex_);
    if (queue_.empty()) return std::nullopt;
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

  /** @brief 取消队列：拒绝写入、丢弃残留元素并立即唤醒等待者（Abort 语义） */
  void cancel() {
    std::deque<T> discarded;
    {
      std::lock_guard<std::mutex> lk(mutex_);
      cancelled_ = true;
      closed_ = true;
      discarded.swap(queue_);
    }
    notEmpty_.notify_all();
    notFull_.notify_all();
    // discarded 在锁外析构，释放帧/编码数据引用
  }

  size_t size() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return queue_.size();
  }

  size_t capacity() const noexcept { return capacity_; }
  /** @brief 历史最大队列深度（高水位，用于背压调优） */
  size_t peakSize() const noexcept { return peakSize_.load(std::memory_order_relaxed); }
  bool cancelled() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return cancelled_;
  }
  /** @brief 写入端已关闭（正常排空或取消） */
  bool closed() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return closed_ || cancelled_;
  }

 private:
  const size_t capacity_;
  const OverflowPolicy policy_;
  mutable std::mutex mutex_;
  std::condition_variable notEmpty_;
  std::condition_variable notFull_;
  std::deque<T> queue_;
  std::atomic<size_t> peakSize_{0};
  bool closed_ = false;
  bool cancelled_ = false;
};

}  // namespace camera_toolkit
