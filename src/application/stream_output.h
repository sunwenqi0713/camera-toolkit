/**
 * @file stream_output.h
 * @brief 输出侧内部职责：分包、写出、重连、同步帧筛选与 finish
 *
 * 不持有队列或线程（队列与线程由 Pipeline 持有）：通过 write(item, end) 写出单个输出项，
 * finish(end) 完成收尾，cancel() 发出取消通知；不直接访问编码器上下文，需要关键帧时
 * 仅调用注入的回调置位。本头文件不安装，仅库内部使用。
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>

#include "camera_toolkit/application/pipeline.h"
#include "camera_toolkit/core/retry.h"
#include "camera_toolkit/core/stoppable_thread.h"

namespace camera_toolkit {
namespace detail {

/**
 * @brief 输出侧运行统计（原子加载，不保证跨字段同一瞬间）
 */
struct StreamOutputStats {
  std::uint64_t sentPackets = 0;          /**< 成功写出的包/数据块数 */
  std::uint64_t sentBytes = 0;            /**< 成功写出的字节数 */
  std::uint64_t droppedAu = 0;            /**< 输出侧丢弃的 AU/输出项数（降级/筛选/重连清理） */
  std::uint64_t transportRecoveries = 0;  /**< 传输恢复验证成功次数 */
};

/**
 * @brief 输出侧具体类：写出单个输出项，维护传输降级/重连与 sink 收尾
 */
class StreamOutput {
 public:
  using EventSink =
      std::function<void(PipelineEventType, PipelineStage, const Error&, int)>;
  using FaultSink = std::function<void(PipelineStage, const Error&)>;
  using RequestKeyFrame = std::function<void()>;

  /**
   * @param config 流水线配置（引用，生命周期由 Pipeline 保证）
   * @param transport/packetizer/sink 可空的输出组件（不含编码器）
   * @param stopToken 输出线程的取消令牌（由 Pipeline 的稳定取消源派生）
   * @param abortRequested Pipeline 的全局中止标志
   * @param drainRequested Pipeline 已进入 Drain：不得开启新的无限恢复周期
   * @param emitEvent/fault Pipeline 的事件与首错上报入口
   * @param requestKeyFrame 重连成功后请求关键帧（仅传递原子标志）
   */
  StreamOutput(const PipelineConfig& config, ITransport* transport, IPacketizer* packetizer,
               IByteSink* sink, StopToken stopToken, const std::atomic<bool>& abortRequested,
               const std::atomic<bool>& drainRequested, EventSink emitEvent, FaultSink fault,
               RequestKeyFrame requestKeyFrame);
  ~StreamOutput();

  StreamOutput(const StreamOutput&) = delete;
  StreamOutput& operator=(const StreamOutput&) = delete;

  /**
   * @brief 写出单个输出项（原始帧直通或编码 AU）
   *
   * 返回错误表示输出循环应停止：取消、致命故障或预算耗尽（已通过 fault 上报）。
   * 项被丢弃（降级过滤、退避期、重连清理）仍返回成功。
   * @param[out] delivered 可选：本次调用是否真正写出/发送了该项（用于延迟统计）
   */
  Result<void> write(const OutputItem& item, Deadline end, bool* delivered = nullptr);

  /**
   * @brief 输出收尾：flush/close sink；Drain 期间处于传输降级时报告未完成输出
   */
  Result<void> finish(Deadline end);

  /** @brief 取消通知：使后续 write/finish 尽快收敛（幂等） */
  void cancel() noexcept;

  /**
   * @brief 重连成功后是否请求清空输出队列中残留的旧项（由 Pipeline 执行）
   *
   * 取走标志后返回 true；Pipeline 应弹出队列中所有旧项并逐项调用
   * noteQueuedItemDropped()，避免重连前积压的旧 IDR 误触发恢复。
   */
  bool consumeQueueFlushRequest() noexcept;

  /**
   * @brief 记录一个已从队列清理的旧输出项：推进水位并计入丢弃统计
   */
  void noteQueuedItemDropped(const OutputItem& item) noexcept;

  StreamOutputStats stats() const;

 private:
  struct TransportRecovery {
    explicit TransportRecovery(const RetryPolicy& policy) : backoff(policy) {}
    Backoff backoff;
    bool degraded = false;
    bool reconnected = false; /**< 已重连成功，等待并发送首个独立可解码的新 AU */
    Error lastError;
    std::uint64_t watermark = 0; /**< 故障/重连期间已见旧项的最大采集序号 */
    std::int64_t nextAttemptAtMs = 0;
    std::int64_t verifyDeadlineMs = 0; /**< 重连后验证期截止时刻（稳态毫秒）；0 表示未计时 */
    int attempt = 0;
  };

  struct AuSendOutcome {
    enum Kind { Ok, SendFailed, PacketizeFailed } kind = Ok;
    Error error;
  };

  struct AuWriteOutcome {
    enum Kind { Ok, SinkFailed, PacketizeFailed } kind = Ok;
    Error error;
  };

  AuSendOutcome sendAuToTransport(const AccessUnit& au, Deadline end);
  AuWriteOutcome writeAuToSink(const AccessUnit& au);
  bool scheduleNextAttempt(std::int64_t nowMs);
  bool enterDegraded(const Error& err, std::uint64_t watermark);
  std::int64_t steadyMillis() const;
  std::int64_t verifyTimeoutMillis() const;
  void beginVerification(std::int64_t nowMs) noexcept;
  /** @brief 验证截止：消耗同一恢复预算；返回 false 表示已耗尽并上报 Faulted */
  bool failVerification(std::int64_t nowMs);
  bool stopped() const;

  const PipelineConfig& config_;
  ITransport* transport_ = nullptr;
  IPacketizer* packetizer_ = nullptr;
  IByteSink* sink_ = nullptr;
  StopToken stopToken_;
  const std::atomic<bool>& abortRequested_;
  const std::atomic<bool>& drainRequested_;
  EventSink emitEvent_;
  FaultSink fault_;
  RequestKeyFrame requestKeyFrame_;

  std::atomic<std::uint64_t> sentPackets_{0};
  std::atomic<std::uint64_t> sentBytes_{0};
  std::atomic<std::uint64_t> droppedAu_{0};
  std::atomic<std::uint64_t> transportRecoveries_{0};
  std::atomic<bool> cancelled_{false};

  // 输出线程访问的恢复/收尾状态
  TransportRecovery tx_;
  bool incompleteDuringDrain_ = false;
  bool flushQueuedRequested_ = false;
};

}  // namespace detail
}  // namespace camera_toolkit
