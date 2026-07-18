/**
 * @file pipeline.h
 * @brief 流水线编排器：取代旧 main() 里的巨型循环
 *
 * Pipeline 仅依赖领域接口（可注入 fake 测试），内部以三线程分级流水线
 * （采集 / 处理 / 输出）+ 有界队列背压运行，用 StoppableThread 管理生命周期，
 * 用 StateMachine 管理状态。各阶段组件均可选（对应旧的 -s 位掩码裁剪）。
 */
#pragma once

#include <functional>
#include <memory>
#include <vector>

#include "camera_toolkit/core/bounded_queue.h"
#include "camera_toolkit/core/frame.h"
#include "camera_toolkit/core/retry.h"
#include "camera_toolkit/core/state_machine.h"
#include "camera_toolkit/core/stoppable_thread.h"
#include "camera_toolkit/domain/interfaces.h"

namespace camera_toolkit {

/**
 * @brief 流水线阶段标识（事件上报用）
 */
enum class PipelineStage { Source, Converter, Overlay, Encoder, Packetizer, Transport };

/**
 * @brief 流水线运行事件类型
 */
enum class PipelineEventType {
  StageError,        /**< 阶段出错，即将进入恢复流程 */
  RecoveryAttempt,   /**< 第 attempt 次恢复尝试开始 */
  Recovered,         /**< 恢复成功，阶段回到正常运行 */
  RecoveryExhausted, /**< 重试预算耗尽，流水线将进入 Faulted */
  Faulted,           /**< 流水线进入 Faulted 终态 */
};

/**
 * @brief 流水线事件：错误与恢复过程的结构化通知
 */
struct PipelineEvent {
  PipelineEventType type;
  PipelineStage stage;
  Error error;     /**< 触发事件的错误（Recovered 时为恢复前的最后错误） */
  int attempt = 0; /**< 恢复尝试序号（仅恢复类事件有意义） */
};

/**
 * @brief 事件回调：在工作线程上同步调用，实现必须线程安全且不得阻塞
 */
using PipelineEventCallback = std::function<void(const PipelineEvent&)>;

/**
 * @brief 流水线组件集合（依赖注入的载体）
 *
 * source 必需；converter/overlay/encoder/packetizer/transport 可选（nullptr 表示跳过该阶段）。
 * 未配置 transport 时，末级字节写入 sink。
 */
struct PipelineComponents {
  std::unique_ptr<IVideoSource> source;
  std::unique_ptr<IFrameConverter> converter;
  std::unique_ptr<IOverlay> overlay;
  std::unique_ptr<IVideoEncoder> encoder;
  std::unique_ptr<IPacketizer> packetizer;
  std::unique_ptr<ITransport> transport;
  std::shared_ptr<IByteSink> sink;                       /**< 末级落地（无 transport 时） */
  std::shared_ptr<IClock> clock;
  std::vector<std::shared_ptr<FramePool>> pools;         /**< 需在停机时关闭以唤醒阻塞的 acquire */
};

/**
 * @brief 流水线运行配置
 */
struct PipelineConfig {
  size_t rawQueueDepth = 3;                              /**< 原始帧队列深度（背压深度） */
  size_t encodedQueueDepth = 8;                          /**< 编码帧队列深度 */
  OverflowPolicy rawPolicy = OverflowPolicy::DropOldest; /**< 实时优先：丢最旧原始帧 */
  OverflowPolicy encodedPolicy = OverflowPolicy::Block;  /**< 编码后不轻易丢弃 */
  Duration frameTimeout{2000};                           /**< 采集/取帧超时 */
  bool debug = false;                                    /**< 调试日志（阶段进度） */

  // --- 错误恢复策略（Recoverable 级错误的重试预算与退避；见 core/error.h 的分级） ---
  RetryPolicy sourceRetry{5, std::chrono::milliseconds(200), std::chrono::milliseconds(3000), 2.0};
  /**< 采集设备恢复：重开设备（USB 拔插等），预算耗尽 → Faulted */
  RetryPolicy encoderRetry{3, std::chrono::milliseconds(50), std::chrono::milliseconds(1000), 2.0};
  /**< 编码器恢复：重建编码上下文，预算耗尽 → Faulted */
  RetryPolicy transportRetry{-1, std::chrono::milliseconds(200), std::chrono::milliseconds(5000), 2.0};
  /**< 网络重连：默认无限重试（网络中断不应终止实时流水线），重连期间丢包 */

  PipelineEventCallback onEvent; /**< 错误/恢复事件回调（工作线程调用，可为空） */
};

/**
 * @brief 视频处理流水线
 */
class Pipeline {
 public:
  Pipeline(PipelineComponents components, PipelineConfig config);
  ~Pipeline();

  Pipeline(const Pipeline&) = delete;
  Pipeline& operator=(const Pipeline&) = delete;

  /**
   * @brief 启动流水线（source.start + 拉起三个工作线程）
   * @return 启动失败返回错误
   */
  Result<void> start();

  /**
   * @brief 请求停止（幂等，可从信号处理上下文外调用）
   */
  void requestStop();

  /**
   * @brief 停止并等待所有线程退出，关闭 source
   */
  void stop();

  /** @brief 当前生命周期状态 */
  PipelineState state() const;

  /** @brief 是否已进入终止态（Stopped/Faulted） */
  bool finished() const;

 private:
  /**
   * @brief 传输降级状态（仅输出线程访问）
   *
   * send 失败后进入降级：按退避节奏尝试 reconnect，期间到达的实时包被丢弃
   * （不阻塞上游）。重连成功后请求关键帧，让解码端尽快恢复画面。
   */
  struct TransportRecovery {
    explicit TransportRecovery(const RetryPolicy& policy) : backoff(policy) {}
    Backoff backoff;
    bool degraded = false;
    Error lastError;
    int64_t nextAttemptAtMs = 0;
  };

  void captureLoop(const StopToken& st);
  void processLoop(const StopToken& st);
  void outputLoop(const StopToken& st);

  /** @brief Recoverable 错误的通用恢复循环：退避等待 → 调用 recoverFn，直至成功/预算耗尽/停机 */
  bool recoverStage(const StopToken& st, PipelineStage stage, const Error& cause, const RetryPolicy& policy,
                    const std::function<Result<void>()>& recoverFn);

  /** @brief 发送一个包（含降级/重连处理）；返回 false 表示流水线已 Faulted，输出线程应退出 */
  bool sendPacket(const Packet& packet, TransportRecovery& recovery);

  void fault(PipelineStage stage, const Error& err);
  void emitEvent(PipelineEventType type, PipelineStage stage, const Error& err, int attempt = 0);
  int64_t nowMillis() const;
  bool emitEncoded(const EncodedFrame& encoded, TransportRecovery& recovery);  // 供 outputLoop 使用

  PipelineComponents comps_;
  PipelineConfig config_;

  BoundedQueue<FramePtr> rawQueue_;
  BoundedQueue<EncodedFrame> encodedQueue_;

  StoppableThread captureThread_;
  StoppableThread processThread_;
  StoppableThread outputThread_;

  StateMachine<PipelineState> fsm_;
};

}  // namespace camera_toolkit
