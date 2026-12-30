/**
 * @file pipeline.h
 * @brief 流水线编排器：三线程（采集/处理/输出）+ 有界队列背压 + 生命周期管理
 *
 * Pipeline 只依赖领域接口（可注入 fake 测试）。启动失败回滚、优雅排空、立即中止、
 * 阶段恢复（源/编码器/传输）与统计均由本对象协调；处理侧与输出侧的具体职责分别
 * 收敛在内部具体类 detail::FrameProcessor 与 detail::StreamOutput 中。
 */
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

#include "camera_toolkit/core/bounded_queue.h"
#include "camera_toolkit/core/frame.h"
#include "camera_toolkit/core/latency.h"
#include "camera_toolkit/core/retry.h"
#include "camera_toolkit/core/state_machine.h"
#include "camera_toolkit/core/stoppable_thread.h"
#include "camera_toolkit/domain/interfaces.h"

namespace camera_toolkit {

namespace detail {
class PipelineTestAccess;
class StartupGate;
class FrameProcessor;
class StreamOutput;
}  // namespace detail

/**
 * @brief 流水线阶段标识（事件上报用）
 */
enum class PipelineStage { Source, Converter, Overlay, Encoder, Packetizer, Transport, Sink };

/**
 * @brief 流水线运行事件类型
 */
enum class PipelineEventType {
  StageError,        /**< 阶段出错，即将进入恢复流程 */
  RecoveryAttempt,   /**< 第 attempt 次恢复尝试开始 */
  Recovered,         /**< 恢复成功（通过验证），阶段回到正常交付 */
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
 * @brief 事件回调：在工作线程上同步调用，实现必须线程安全且不得阻塞、不得调用 stop/析构
 */
using PipelineEventCallback = std::function<void(const PipelineEvent&)>;

/**
 * @brief 停止模式
 */
enum class StopMode {
  Drain, /**< 停止采集并排空处理/输出链路，超时转 Abort */
  Abort  /**< 立即取消各阻塞点并丢弃在途数据 */
};

/**
 * @brief 运行统计快照（原子加载，不保证跨字段严格同一瞬间）
 */
struct PipelineStats {
  std::uint64_t captured = 0;          /**< 采集成功且入队的帧数 */
  std::uint64_t captureTimeouts = 0;   /**< 采集瞬时无帧/池空次数（Timeout/OutOfBuffers，含恢复验证期） */
  std::uint64_t droppedRaw = 0;        /**< 原始队列 DropOldest 实际淘汰帧数 */
  std::uint64_t droppedConvert = 0;    /**< 转换器暂时失败（如池空）丢弃的帧数 */
  std::uint64_t overlayFailures = 0;   /**< 叠加失败并丢弃的帧数 */
  std::uint64_t encoded = 0;           /**< 成功交付的完整编码 AU 数 */
  std::uint64_t droppedAu = 0;         /**< 丢弃的输出项数（队列淘汰/验证过滤/降级/重连清理/直通丢帧） */
  std::uint64_t sentPackets = 0;       /**< 成功写出的包/数据块数 */
  std::uint64_t sentBytes = 0;         /**< 成功写出的字节数 */
  std::uint64_t sourceRecoveries = 0;  /**< 源恢复验证成功次数 */
  std::uint64_t encoderRecoveries = 0; /**< 编码器恢复验证成功次数 */
  std::uint64_t transportRecoveries = 0; /**< 传输恢复验证成功次数 */
  std::size_t rawDepth = 0;            /**< 原始帧队列当前深度 */
  std::size_t outputDepth = 0;         /**< 输出队列当前深度 */
  std::uint64_t rawQueueHighWater = 0;  /**< 原始帧队列历史最大深度 */
  std::uint64_t outputQueueHighWater = 0; /**< 输出队列历史最大深度 */
  std::uint64_t framePoolHighWater = 0; /**< 已注册帧池同时在用槽位峰值之和（不含内部未注册池） */
  LatencySummary latency;               /**< 采集入队 → 成功交付的端到端延迟（分位基于最近 2048 个样本） */
};

/**
 * @brief 流水线组件集合（依赖注入的载体，一次性所有权转移）
 */
struct PipelineComponents {
  std::unique_ptr<IVideoSource> source;
  std::unique_ptr<IFrameConverter> converter;
  std::unique_ptr<IOverlay> overlay;
  std::unique_ptr<IVideoEncoder> encoder;
  std::unique_ptr<IPacketizer> packetizer;
  std::unique_ptr<ITransport> transport;
  std::shared_ptr<IByteSink> sink;                       /**< 末级落地（非网络或 Null） */
  std::shared_ptr<IClock> clock;
  std::vector<std::shared_ptr<FramePool>> pools;         /**< 停机时关闭以唤醒阻塞的 acquire */
};

/**
 * @brief 流水线运行配置
 */
struct PipelineConfig {
  std::size_t rawQueueDepth = 3;                         /**< 原始帧队列深度 */
  std::size_t encodedQueueDepth = 8;                     /**< 输出队列深度 */
  OverflowPolicy rawPolicy = OverflowPolicy::DropOldest; /**< 实时优先：丢最旧原始帧 */
  OverflowPolicy encodedPolicy = OverflowPolicy::Block;  /**< 编码后不轻易丢弃 */
  Duration frameTimeout{2000};                           /**< 采集/取帧超时 */
  Duration sourceStallTimeout{0};                        /**< 持续无帧升级为源故障的阈值；0=禁用（偶发超时仅计数继续等待） */
  Duration drainBudget{2000};                            /**< 默认优雅排空预算 */
  Duration recoveryVerifyTimeout{1000};                  /**< 恢复验证期截止时间 */
  Duration transportTimeout{1000};                       /**< 单次网络发送/重连截止时间 */
  std::size_t maxAccessUnitBytes = 8 * 1024 * 1024;      /**< 单个编码访问单元字节上限（限制输出队列内存上界） */
  bool debug = false;

  // --- 错误恢复策略（Recoverable 错误的重试预算与退避） ---
  RetryPolicy sourceRetry{5, std::chrono::milliseconds(200), std::chrono::milliseconds(3000), 2.0};
  RetryPolicy encoderRetry{3, std::chrono::milliseconds(50), std::chrono::milliseconds(1000), 2.0};
  RetryPolicy transportRetry{-1, std::chrono::milliseconds(200), std::chrono::milliseconds(5000), 2.0};

  PipelineEventCallback onEvent; /**< 错误/恢复事件回调（工作线程调用，可为空） */
};

/**
 * @brief 视频处理流水线（单次运行：停止后重新创建）
 */
class Pipeline {
 public:
  Pipeline(PipelineComponents components, PipelineConfig config);
  ~Pipeline() noexcept;

  Pipeline(const Pipeline&) = delete;
  Pipeline& operator=(const Pipeline&) = delete;

  /** @brief 启动源与三个工作线程；成功表示全部就绪，不表示已发送首帧 */
  Result<void> start();

  /** @brief 请求立即中止（幂等，可从普通线程或事件回调调用；不等待、不 join） */
  void requestStop() noexcept;

  /** @brief 兼容入口：使用默认排空预算；失败写入 lastError */
  void stop();

  /**
   * @brief 控制线程执行回收
   *
   * Drain 在预算内排空，预算耗尽转 Abort 并返回 Timeout；Abort 忽略预算。
   * 重复调用返回已保存结果。
   */
  Result<void> stop(StopMode mode, Duration drainBudget);

  PipelineState state() const;
  bool finished() const;
  /**
   * @brief 资源回收（线程 join、源停止、帧池关闭）是否已完成
   *
   * 正常停止或启动被取消并回收后为 true；进入 Faulted 仅表示首个故障已确立，
   * 工作线程可能仍在退出，需调用 stop() 完成回收后才返回 true。
   */
  bool cleanupCompleted() const;
  PipelineStats stats() const;
  std::optional<Error> lastError() const;

 private:
  friend class detail::PipelineTestAccess;

  using ThreadBody = std::function<void(const StopToken&)>;
  using ThreadLauncher = std::function<StoppableThread(ThreadBody)>;

  struct CompletionState {
    mutable std::mutex mutex;
    std::condition_variable cv;
    bool done[3] = {false, false, false};

    void mark(int index);
    bool allDone() const;
    bool waitAllUntil(Deadline deadline);
  };

  void captureLoop(const StopToken& st);
  void processLoop(const StopToken& st);
  void outputLoop(const StopToken& st);

  void fault(PipelineStage stage, const Error& err) noexcept;
  void emitEvent(PipelineEventType type, PipelineStage stage, const Error& err, int attempt = 0) noexcept;
  int64_t nowMillis() const;
  int64_t steadyMillis() const;
  void recordCaptureTime(std::uint64_t seq);
  void recordDeliveryTime(std::uint64_t seq);

  void cancelAll() noexcept;
  void stopCapture() noexcept;

  PipelineComponents comps_;
  PipelineConfig config_;

  BoundedQueue<FramePtr> rawQueue_;
  BoundedQueue<OutputItem> outputQueue_;

  StoppableThread captureThread_;
  StoppableThread processThread_;
  StoppableThread outputThread_;

  // 稳定取消源：独立于可移动的线程句柄，供 requestStop() 从任意线程安全请求
  StopSource captureCancel_;  /**< 仅停止采集（Drain）或全部中止 */
  StopSource workerCancel_;   /**< 中止处理与输出 */

  StateMachine<PipelineState> fsm_;

  std::shared_ptr<detail::StartupGate> gate_;
  std::mutex lifecycleMutex_;                /**< 只保护生命周期状态位，不持锁执行阻塞 I/O/join */
  std::condition_variable lifecycleCv_;      /**< 并发 start/stop 协调（等待对方完成阻塞阶段） */
  bool startInProgress_ = false;             /**< start() 阻塞阶段进行中（受 lifecycleMutex_ 保护） */
  bool stopInProgress_ = false;              /**< stop() 阻塞阶段进行中（受 lifecycleMutex_ 保护） */
  ThreadLauncher threadLauncher_;            /**< 默认为空（StoppableThread）；测试可注入失败 */
  std::atomic<bool> abortRequested_{false};  /**< requestStop/Abort 请求 */
  std::atomic<bool> drainRequested_{false};  /**< 已进入 Drain：输出侧不得开启新的无限恢复周期 */
  std::atomic<bool> faulted_{false};         /**< 是否已进入 Faulted */
  bool sourceStarted_ = false;               /**< 源已成功启动（只停止一次） */
  bool threadsStarted_ = false;              /**< 三个工作线程均已创建（用于完成标志等待） */
  std::atomic<bool> stopCompleted_{false};   /**< 已执行过回收（重复 stop 幂等，cleanupCompleted 查询） */
  std::optional<Error> stopFailure_;         /**< 本次停止的结果（Timeout/根因，受 lifecycleMutex_ 保护） */
  CompletionState completion_;

  mutable std::mutex errorMutex_;
  std::optional<Error> firstError_;

  // 端到端延迟：采集序号 → 入队时刻（稳态微秒），交付成功时取出并记录样本
  std::mutex latencyMutex_;
  std::unordered_map<std::uint64_t, std::int64_t> captureSteadyMicros_;
  LatencyTracker latency_;

  // 内部职责对象：处理侧（转换/叠加/编码/恢复/排空）与输出侧（分包/写出/重连/finish）
  std::unique_ptr<detail::FrameProcessor> processor_;
  std::unique_ptr<detail::StreamOutput> output_;

  // 统计计数（原子，供 stats() 并发读取）
  std::atomic<std::uint64_t> captured_{0};
  std::atomic<std::uint64_t> captureTimeouts_{0};
  std::atomic<std::uint64_t> droppedRaw_{0};
  std::atomic<std::uint64_t> droppedOutputQueue_{0}; /**< 输出队列 DropOldest 实际淘汰项数 */
  std::atomic<std::uint64_t> sourceRecoveries_{0};
};

}  // namespace camera_toolkit
