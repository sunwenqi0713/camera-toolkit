/**
 * @file stream_output.h
 * @brief 输出侧内部职责：分包、写出、重连、同步帧筛选与 finish
 *
 * 不直接访问编码器上下文：需要关键帧时仅调用注入的回调置位。
 * 本头文件不安装，仅库内部使用。
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>

#include "camera_toolkit/application/pipeline.h"
#include "camera_toolkit/core/bounded_queue.h"
#include "camera_toolkit/core/retry.h"

namespace camera_toolkit {
namespace detail {

/**
 * @brief 输出侧运行统计（原子加载，不保证跨字段同一瞬间）
 */
struct StreamOutputStats {
  std::uint64_t sentPackets = 0;          /**< 成功写出的包/数据块数 */
  std::uint64_t sentBytes = 0;            /**< 成功写出的字节数 */
  std::uint64_t droppedAu = 0;            /**< 输出侧丢弃的 AU 数（降级/筛选） */
  std::uint64_t transportRecoveries = 0;  /**< 传输恢复验证成功次数 */
};

/**
 * @brief 输出侧具体类：从输出队列取项，经传输或 sink 写出
 */
class StreamOutput {
 public:
  using EventSink =
      std::function<void(PipelineEventType, PipelineStage, const Error&, int)>;
  using FaultSink = std::function<void(PipelineStage, const Error&)>;
  using RequestKeyFrame = std::function<void()>;

  /**
   * @param config 流水线配置（引用，生命周期由 Pipeline 保证）
   * @param outputQueue 输出队列（Pipeline 持有）
   * @param transport/packetizer/sink 可空的输出组件（不含编码器）
   * @param abortRequested Pipeline 的全局中止标志
   * @param emitEvent/fault Pipeline 的事件与首错上报入口
   * @param requestKeyFrame 重连成功后请求关键帧（仅传递原子标志）
   */
  StreamOutput(const PipelineConfig& config, BoundedQueue<OutputItem>& outputQueue,
               ITransport* transport, IPacketizer* packetizer, IByteSink* sink,
               const std::atomic<bool>& abortRequested, EventSink emitEvent, FaultSink fault,
               RequestKeyFrame requestKeyFrame);
  ~StreamOutput();

  StreamOutput(const StreamOutput&) = delete;
  StreamOutput& operator=(const StreamOutput&) = delete;

  /**
   * @brief 输出循环：消费输出队列直至关闭；退出前执行 sink finish
   */
  void run(const StopToken& st);

  StreamOutputStats stats() const;

 private:
  struct TransportRecovery {
    explicit TransportRecovery(const RetryPolicy& policy) : backoff(policy) {}
    Backoff backoff;
    bool degraded = false;
    bool reconnected = false; /**< 已重连成功，等待并发送首个独立可解码的新 AU */
    Error lastError;
    std::uint64_t watermark = 0; /**< 故障时最新已接收 AU 的采集序号 */
    std::int64_t nextAttemptAtMs = 0;
    int attempt = 0;
  };

  struct AuSendOutcome {
    enum Kind { Ok, SendFailed, PacketizeFailed } kind = Ok;
    Error error;
  };

  AuSendOutcome sendAuToTransport(const AccessUnit& au);
  Result<void> writeAuToSink(const AccessUnit& au);
  bool scheduleNextAttempt(std::int64_t nowMs);
  bool enterDegraded(const Error& err, std::uint64_t watermark);
  bool isStopped(const StopToken& st) const;
  std::int64_t steadyMillis() const;

  const PipelineConfig& config_;
  BoundedQueue<OutputItem>& outputQueue_;
  ITransport* transport_ = nullptr;
  IPacketizer* packetizer_ = nullptr;
  IByteSink* sink_ = nullptr;
  const std::atomic<bool>& abortRequested_;
  EventSink emitEvent_;
  FaultSink fault_;
  RequestKeyFrame requestKeyFrame_;

  std::atomic<std::uint64_t> sentPackets_{0};
  std::atomic<std::uint64_t> sentBytes_{0};
  std::atomic<std::uint64_t> droppedAu_{0};
  std::atomic<std::uint64_t> transportRecoveries_{0};

  // 传输恢复状态：仅输出线程访问，run() 开始时复位
  TransportRecovery tx_;
};

}  // namespace detail
}  // namespace camera_toolkit
