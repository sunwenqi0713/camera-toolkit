/**
 * @file frame_processor.h
 * @brief 处理侧内部职责：转换、叠加、编码、编码器恢复、关键帧请求与排空
 *
 * 不创建线程、不持有传输对象；由 Pipeline 持有并在处理线程上调用 run()。
 * 本头文件不安装，仅库内部使用。
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>

#include "camera_toolkit/application/pipeline.h"
#include "camera_toolkit/core/bounded_queue.h"
#include "camera_toolkit/core/retry.h"

namespace camera_toolkit {
namespace detail {

/**
 * @brief 处理侧运行统计（原子加载，不保证跨字段同一瞬间）
 */
struct FrameProcessorStats {
  std::uint64_t processedRaw = 0;      /**< 从原始队列取出的帧数 */
  std::uint64_t encoded = 0;           /**< 写入输出队列的编码 AU 数 */
  std::uint64_t droppedAu = 0;         /**< 处理侧丢弃的 AU 数（队列淘汰/验证期过滤） */
  std::uint64_t encoderRecoveries = 0; /**< 编码器恢复验证成功次数 */
};

/**
 * @brief 处理侧具体类：转换 → 叠加 → 编码 → 输出队列；包含编码器重建与排空
 */
class FrameProcessor {
 public:
  using EventSink =
      std::function<void(PipelineEventType, PipelineStage, const Error&, int)>;
  using FaultSink = std::function<void(PipelineStage, const Error&)>;

  /**
   * @param config 流水线配置（引用，生命周期由 Pipeline 保证）
   * @param rawQueue 原始帧队列（Pipeline 持有）
   * @param outputQueue 输出队列（Pipeline 持有，退出时关闭）
   * @param converter/overlay/encoder 可空的可选处理组件
   * @param abortRequested Pipeline 的全局中止标志
   * @param emitEvent/fault Pipeline 的事件与首错上报入口
   */
  FrameProcessor(const PipelineConfig& config, BoundedQueue<FramePtr>& rawQueue,
                 BoundedQueue<OutputItem>& outputQueue, IFrameConverter* converter,
                 IOverlay* overlay, IVideoEncoder* encoder,
                 const std::atomic<bool>& abortRequested, EventSink emitEvent,
                 FaultSink fault);
  ~FrameProcessor();

  FrameProcessor(const FrameProcessor&) = delete;
  FrameProcessor& operator=(const FrameProcessor&) = delete;

  /**
   * @brief 处理循环：消费原始队列直至关闭
   *
   * 退出前关闭输出队列；正常排空时先调用编码器 drain 交付尾帧。
   */
  void run(const StopToken& st);

  /**
   * @brief 请求下一帧关键帧（线程安全）
   *
   * 仅置原子标志；由处理线程在下一帧编码前消费并转发给编码器。
   */
  void requestKeyFrame() noexcept;

  FrameProcessorStats stats() const;

 private:
  Result<void> pushItem(OutputItem&& item, const StopToken& st);
  Result<void> pushAu(AccessUnit&& au, const StopToken& st);
  Result<void> emitAu(AccessUnit&& au, const StopToken& st);
  Result<void> recoverEncoder(const StopToken& st, const Error& cause);
  bool stopped(const StopToken& st) const;

  const PipelineConfig& config_;
  BoundedQueue<FramePtr>& rawQueue_;
  BoundedQueue<OutputItem>& outputQueue_;
  IFrameConverter* converter_ = nullptr;
  IOverlay* overlay_ = nullptr;
  IVideoEncoder* encoder_ = nullptr;
  const std::atomic<bool>& abortRequested_;
  EventSink emitEvent_;
  FaultSink fault_;

  std::atomic<bool> keyFrameRequested_{false};
  std::atomic<std::uint64_t> processedRaw_{0};
  std::atomic<std::uint64_t> encoded_{0};
  std::atomic<std::uint64_t> droppedAu_{0};
  std::atomic<std::uint64_t> encoderRecoveries_{0};

  // 编码器恢复状态：仅处理线程访问，run() 开始时复位
  std::optional<Backoff> encBackoff_;
  bool encFailing_ = false;
  bool encAwaitSync_ = false;
  Error encLastErr_;
  Deadline encVerifyDeadline_{};
};

}  // namespace detail
}  // namespace camera_toolkit
