/**
 * @file frame_processor.h
 * @brief 处理侧内部职责：转换、叠加、编码、编码器恢复、关键帧请求与排空
 *
 * 不持有队列或线程（队列与线程由 Pipeline 持有）：通过 process(frame, emit) 处理单帧、
 * drain(emit) 交付尾帧；结果经同步 emit 回调交还调用方。本头文件不安装，仅库内部使用。
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>

#include "camera_toolkit/application/pipeline.h"
#include "camera_toolkit/core/retry.h"
#include "camera_toolkit/core/stoppable_thread.h"

namespace camera_toolkit {
namespace detail {

/**
 * @brief 处理侧运行统计（原子加载，不保证跨字段同一瞬间）
 */
struct FrameProcessorStats {
  std::uint64_t processedRaw = 0;      /**< 交给处理侧处理的原始帧数 */
  std::uint64_t droppedConvert = 0;    /**< 转换暂时失败（池空等）丢弃的帧数 */
  std::uint64_t overlayFailures = 0;   /**< 叠加失败并丢弃的帧数 */
  std::uint64_t encoded = 0;           /**< 成功经 emit 交付的编码 AU 数 */
  std::uint64_t droppedAu = 0;         /**< 处理侧丢弃的 AU 数（验证过滤/验证截止） */
  std::uint64_t encoderRecoveries = 0; /**< 编码器恢复验证成功次数 */
};

/**
 * @brief 处理侧具体类：转换 → 叠加 → 编码 → emit；包含编码器重建与排空
 */
class FrameProcessor {
 public:
  using EventSink =
      std::function<void(PipelineEventType, PipelineStage, const Error&, int)>;
  using FaultSink = std::function<void(PipelineStage, const Error&)>;

  /**
   * @param config 流水线配置（引用，生命周期由 Pipeline 保证）
   * @param converter/overlay/encoder 可空的可选处理组件
   * @param stopToken 处理线程的取消令牌（由 Pipeline 的稳定取消源派生）
   * @param abortRequested Pipeline 的全局中止标志
   * @param emitEvent/fault Pipeline 的事件与首错上报入口
   */
  FrameProcessor(const PipelineConfig& config, IFrameConverter* converter, IOverlay* overlay,
                 IVideoEncoder* encoder, StopToken stopToken,
                 const std::atomic<bool>& abortRequested, EventSink emitEvent, FaultSink fault);
  ~FrameProcessor();

  FrameProcessor(const FrameProcessor&) = delete;
  FrameProcessor& operator=(const FrameProcessor&) = delete;

  /**
   * @brief 处理一帧：转换 → 叠加 → 编码/直通，并把输出项同步交给 emit
   *
   * 返回错误表示处理循环应停止（取消/已上报故障）；帧被跳过（叠加失败、
   * 编码暂时错误、进入恢复）仍返回成功。
   */
  Result<void> process(FramePtr frame, const EmitItem& emit);

  /**
   * @brief 排空编码器尾帧：经 emit 交付并结束编码会话
   *
   * 仅在处理循环正常收敛（原始队列关闭且未中止）后调用一次。
   */
  Result<void> drain(const EmitItem& emit);

  /**
   * @brief 请求下一帧关键帧（线程安全）
   *
   * 仅置原子标志；由处理线程在下一帧编码前消费并转发给编码器。
   */
  void requestKeyFrame() noexcept;

  /**
   * @brief 编码器恢复验证期截止时间；非验证期返回空
   *
   * 处理循环据此在原始队列上等待到该截止时间，以便无新帧时也能触发超时恢复。
   */
  std::optional<Deadline> verificationDeadline() const noexcept;

  /**
   * @brief 验证期到达截止时间仍无有效同步帧：消耗同一恢复预算并继续恢复尝试
   *
   * 返回错误表示处理循环应停止（已上报故障或已中止）。
   */
  Result<void> handleVerificationTimeout();

  FrameProcessorStats stats() const;

 private:
  Result<void> emitAu(AccessUnit&& au, const EmitItem& emit);
  Result<void> recoverEncoder(const Error& cause);
  bool stopped() const;

  const PipelineConfig& config_;
  IFrameConverter* converter_ = nullptr;
  IOverlay* overlay_ = nullptr;
  IVideoEncoder* encoder_ = nullptr;
  StopToken stopToken_;
  const std::atomic<bool>& abortRequested_;
  EventSink emitEvent_;
  FaultSink fault_;

  std::atomic<bool> keyFrameRequested_{false};
  std::atomic<std::uint64_t> processedRaw_{0};
  std::atomic<std::uint64_t> droppedConvert_{0};
  std::atomic<std::uint64_t> overlayFailures_{0};
  std::atomic<std::uint64_t> encoded_{0};
  std::atomic<std::uint64_t> droppedAu_{0};
  std::atomic<std::uint64_t> encoderRecoveries_{0};
  std::int64_t lastOverlayWarnMs_ = 0;  /**< 仅处理线程访问 */

  // 编码器恢复状态：仅处理线程访问
  Backoff encBackoff_;
  bool encFailing_ = false;
  bool encAwaitSync_ = false;
  Error encLastErr_;
  Deadline encVerifyDeadline_{};
};

}  // namespace detail
}  // namespace camera_toolkit
