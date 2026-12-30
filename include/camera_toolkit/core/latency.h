/**
 * @file latency.h
 * @brief 端到端延迟统计：保留最近窗口样本，计算分位数（纯标准库，header-only）
 *
 * 采样值为非负微秒数。`samples` 统计启动以来记录的总样本数；分位数基于最近
 * kWindow 个样本（避免长期运行时无界内存，同时反映稳态分布）。
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

namespace camera_toolkit {

/**
 * @brief 延迟分位摘要（单位：微秒）
 */
struct LatencySummary {
  std::uint64_t samples = 0;   /**< 启动以来记录的样本总数 */
  std::uint64_t p50Micros = 0; /**< 中位数 */
  std::uint64_t p95Micros = 0; /**< 95 分位 */
  std::uint64_t p99Micros = 0; /**< 99 分位 */
  std::uint64_t maxMicros = 0; /**< 最近窗口内最大值 */
};

/**
 * @brief 线程安全延迟跟踪器
 */
class LatencyTracker {
 public:
  static constexpr std::size_t kWindow = 2048;

  /** @brief 记录一个样本（微秒） */
  void add(std::uint64_t micros) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (samples_.size() == kWindow) samples_.pop_front();
    samples_.push_back(micros);
    ++total_;
  }

  /** @brief 生成当前摘要（空样本时全为 0） */
  LatencySummary summary() const {
    LatencySummary out;
    std::vector<std::uint64_t> v;
    {
      std::lock_guard<std::mutex> lk(mutex_);
      out.samples = total_;
      v.assign(samples_.begin(), samples_.end());
    }
    if (v.empty()) return out;
    std::sort(v.begin(), v.end());
    auto percentile = [&v](double p) -> std::uint64_t {
      const auto rank = static_cast<std::size_t>(std::ceil(p * static_cast<double>(v.size())));
      const std::size_t idx = rank == 0 ? 0 : std::min(rank - 1, v.size() - 1);
      return v[idx];
    };
    out.p50Micros = percentile(0.50);
    out.p95Micros = percentile(0.95);
    out.p99Micros = percentile(0.99);
    out.maxMicros = v.back();
    return out;
  }

  /** @brief 清空窗口与计数 */
  void reset() {
    std::lock_guard<std::mutex> lk(mutex_);
    samples_.clear();
    total_ = 0;
  }

 private:
  mutable std::mutex mutex_;
  std::deque<std::uint64_t> samples_;
  std::uint64_t total_ = 0;
};

}  // namespace camera_toolkit
