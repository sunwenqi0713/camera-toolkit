/**
 * @file pipeline.cpp
 * @brief Pipeline 编排器实现：三线程 + 有界队列 + 启动回滚 + Drain/Abort + 阶段恢复
 */
#include "camera_toolkit/application/pipeline.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <string>
#include <vector>

#include "camera_toolkit/core/logger.h"
#include "frame_processor.h"
#include "startup_gate.h"
#include "stream_output.h"

namespace camera_toolkit {

namespace {

/**
 * @brief Pipeline 状态转移守卫
 */
bool pipelineGuard(PipelineState from, PipelineState to) {
  switch (to) {
    case PipelineState::Starting:
      return from == PipelineState::Configured;
    case PipelineState::Running:
      return from == PipelineState::Starting;
    case PipelineState::Draining:
      return from == PipelineState::Running;
    case PipelineState::Stopping:
      return from == PipelineState::Configured || from == PipelineState::Running ||
             from == PipelineState::Draining || from == PipelineState::Starting;
    case PipelineState::Stopped:
      return from == PipelineState::Stopping;
    case PipelineState::Faulted:
      return from == PipelineState::Configured || from == PipelineState::Starting ||
             from == PipelineState::Running || from == PipelineState::Draining ||
             from == PipelineState::Stopping;
    default:
      return false;
  }
}

std::int64_t steadyMicros() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

const char* stageName(PipelineStage stage) {
  switch (stage) {
    case PipelineStage::Source: return "source";
    case PipelineStage::Converter: return "converter";
    case PipelineStage::Overlay: return "overlay";
    case PipelineStage::Encoder: return "encoder";
    case PipelineStage::Packetizer: return "packetizer";
    case PipelineStage::Transport: return "transport";
    case PipelineStage::Sink: return "sink";
  }
  return "unknown";
}

}  // namespace

// ---------------------------------------------------------------------------
// CompletionState
// ---------------------------------------------------------------------------

void Pipeline::CompletionState::mark(int index) {
  {
    std::lock_guard<std::mutex> lk(mutex);
    if (index >= 0 && index < 3) done[index] = true;
  }
  cv.notify_all();
}

bool Pipeline::CompletionState::allDone() const {
  return done[0] && done[1] && done[2];
}

bool Pipeline::CompletionState::waitAllUntil(Deadline deadline) {
  std::unique_lock<std::mutex> lk(mutex);
  return cv.wait_until(lk, deadline, [this] { return allDone(); });
}

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------

Pipeline::Pipeline(PipelineComponents components, PipelineConfig config)
    : comps_(std::move(components)),
      config_(std::move(config)),
      rawQueue_(config_.rawQueueDepth, config_.rawPolicy),
      outputQueue_(config_.encodedQueueDepth, config_.encodedPolicy),
      fsm_(PipelineState::Configured, pipelineGuard),
      gate_(std::make_shared<detail::StartupGate>()) {
  auto emitEventSink = [this](PipelineEventType type, PipelineStage stage, const Error& err,
                              int attempt) { emitEvent(type, stage, err, attempt); };
  auto faultSink = [this](PipelineStage stage, const Error& err) { fault(stage, err); };
  processor_ = std::make_unique<detail::FrameProcessor>(
      config_, comps_.converter.get(), comps_.overlay.get(), comps_.encoder.get(),
      workerCancel_.token(), abortRequested_, emitEventSink, faultSink);
  output_ = std::make_unique<detail::StreamOutput>(
      config_, comps_.transport.get(), comps_.packetizer.get(), comps_.sink.get(),
      workerCancel_.token(), abortRequested_, drainRequested_, std::move(emitEventSink),
      std::move(faultSink), [this] {
        if (processor_) processor_->requestKeyFrame();
      });
}

Pipeline::~Pipeline() noexcept {
  try {
    if (!stopCompleted_) {
      (void)stop(StopMode::Abort, Duration{0});
    }
  } catch (...) {
    // 析构不得抛出
  }
}

PipelineState Pipeline::state() const { return fsm_.state(); }

bool Pipeline::finished() const {
  const PipelineState s = fsm_.state();
  return s == PipelineState::Stopped || s == PipelineState::Faulted;
}

bool Pipeline::cleanupCompleted() const {
  return stopCompleted_.load(std::memory_order_acquire);
}

PipelineStats Pipeline::stats() const {
  PipelineStats s;
  const detail::FrameProcessorStats fp =
      processor_ ? processor_->stats() : detail::FrameProcessorStats{};
  const detail::StreamOutputStats so =
      output_ ? output_->stats() : detail::StreamOutputStats{};
  s.captured = captured_.load(std::memory_order_relaxed);
  s.captureTimeouts = captureTimeouts_.load(std::memory_order_relaxed);
  s.droppedRaw = droppedRaw_.load(std::memory_order_relaxed);
  s.droppedConvert = fp.droppedConvert;
  s.overlayFailures = fp.overlayFailures;
  s.encoded = fp.encoded;
  s.droppedAu = fp.droppedAu + so.droppedAu + droppedOutputQueue_.load(std::memory_order_relaxed);
  s.sentPackets = so.sentPackets;
  s.sentBytes = so.sentBytes;
  s.sourceRecoveries = sourceRecoveries_.load(std::memory_order_relaxed);
  s.encoderRecoveries = fp.encoderRecoveries;
  s.transportRecoveries = so.transportRecoveries;
  s.rawDepth = rawQueue_.size();
  s.outputDepth = outputQueue_.size();
  s.rawQueueHighWater = rawQueue_.peakSize();
  s.outputQueueHighWater = outputQueue_.peakSize();
  std::uint64_t poolPeak = 0;
  for (const auto& pool : comps_.pools) {
    if (pool) poolPeak += pool->peakInUse();
  }
  s.framePoolHighWater = poolPeak;
  s.latency = latency_.summary();
  return s;
}

std::optional<Error> Pipeline::lastError() const {
  std::lock_guard<std::mutex> lk(errorMutex_);
  return firstError_;
}

Result<void> Pipeline::start() {
  {
    std::lock_guard<std::mutex> lk(lifecycleMutex_);
    if (!comps_.source) {
      return makeError(ErrorCode::InvalidState, "pipeline has no video source");
    }
    if (fsm_.state() != PipelineState::Configured || startInProgress_ || stopInProgress_) {
      return makeError(ErrorCode::InvalidState, "pipeline cannot start from current state");
    }
    if (!fsm_.transition(PipelineState::Starting)) {
      return makeError(ErrorCode::InvalidState, "pipeline cannot enter Starting");
    }
    startInProgress_ = true;
  }

  // 阻塞阶段（设备启动、线程创建与回滚 join）不持有 lifecycleMutex_：
  // 并发的 stop() 通过 lifecycleCv_ 请求取消并等待本标志清除后再回收。
  struct StartScope {
    Pipeline* self;
    ~StartScope() {
      {
        std::lock_guard<std::mutex> lk(self->lifecycleMutex_);
        self->startInProgress_ = false;
      }
      self->lifecycleCv_.notify_all();
    }
  } startScope{this};

  auto finishCancelledStart = [this]() -> Result<void> {
    fsm_.transition(PipelineState::Stopping);
    fsm_.transition(PipelineState::Stopped);
    stopCompleted_ = true;
    return makeError(ErrorCode::Cancelled, "pipeline start cancelled");
  };

  // 请求在 start 之前到达：不打开源、不创建线程，直接 Stopping -> Stopped
  if (abortRequested_.load(std::memory_order_acquire)) {
    return finishCancelledStart();
  }

  // 1) 先启动源；失败时不创建任何工作线程，也不 stop 未成功启动的源
  {
    auto r = comps_.source->start();
    if (!r) {
      if (r.error().code == ErrorCode::Cancelled || abortRequested_.load(std::memory_order_acquire)) {
        return finishCancelledStart();
      }
      fault(PipelineStage::Source, r.error());
      return r.error();
    }
    sourceStarted_ = true;
  }

  ThreadLauncher launcher = threadLauncher_;
  if (!launcher) {
    launcher = [](ThreadBody body) { return StoppableThread(std::move(body)); };
  }

  auto wrap = [this](int index, PipelineStage stage, StopToken token, ThreadBody body) -> ThreadBody {
    auto gate = gate_;
    return [this, gate, index, stage, token = std::move(token), body = std::move(body)](
               const StopToken& /*threadLocalToken*/) {
      // 三个线程都在启动门后等待，防止句柄完成赋值前访问 this / fault
      if (!gate->wait(token)) {
        completion_.mark(index);
        return;
      }
      try {
        body(token);
      } catch (const std::exception& e) {
        fault(stage, makeError(ErrorCode::Unknown, std::string("worker thread exception: ") + e.what()));
      } catch (...) {
        fault(stage, makeError(ErrorCode::Unknown, "worker thread exception"));
      }
      completion_.mark(index);
    };
  };

  auto rollback = [&](PipelineStage stage, const Error& cause, bool cancelled) -> Result<void> {
    // 2) 回滚：先唤醒/停止已创建线程并等待退出，再停止已成功启动的源
    abortRequested_.store(true, std::memory_order_release);
    cancelAll();
    captureThread_.join();
    processThread_.join();
    outputThread_.join();
    threadsStarted_ = false;
    if (sourceStarted_) {
      comps_.source->stop();
      sourceStarted_ = false;
    }
    if (cancelled) {
      // 主动取消不是故障：Stopping -> Stopped，不发布 Faulted
      fsm_.transition(PipelineState::Stopping);
      fsm_.transition(PipelineState::Stopped);
      stopCompleted_ = true;
      return makeError(ErrorCode::Cancelled, "pipeline start cancelled");
    }
    fault(stage, cause);
    return cause;
  };

  // 3) 创建线程：输出 → 处理 → 采集；任一线程创建抛异常时已有线程仍在启动门后等待
  try {
    const ThreadBody outputBody = [this](const StopToken& st) { outputLoop(st); };
    outputThread_ = launcher(wrap(2, PipelineStage::Transport, workerCancel_.token(), outputBody));
    const ThreadBody processBody = [this](const StopToken& st) { processLoop(st); };
    processThread_ = launcher(wrap(1, PipelineStage::Encoder, workerCancel_.token(), processBody));
    const ThreadBody captureBody = [this](const StopToken& st) { captureLoop(st); };
    captureThread_ = launcher(wrap(0, PipelineStage::Source, captureCancel_.token(), captureBody));
  } catch (const std::exception& e) {
    return rollback(PipelineStage::Source,
                    makeError(ErrorCode::Unknown, std::string("failed to create worker thread: ") + e.what()),
                    abortRequested_.load(std::memory_order_acquire));
  } catch (...) {
    return rollback(PipelineStage::Source, makeError(ErrorCode::Unknown, "failed to create worker thread"),
                    abortRequested_.load(std::memory_order_acquire));
  }
  threadsStarted_ = true;

  // 4) 所有句柄保存完成后，在同一临界区复核取消、发布 Running 并打开启动门
  const bool opened = gate_->tryOpen([this] { fsm_.transition(PipelineState::Running); });
  if (!opened) {
    return rollback(PipelineStage::Source, makeError(ErrorCode::Cancelled, "pipeline start cancelled"), true);
  }

  log::info("Pipeline started");
  return ok();
}

void Pipeline::requestStop() noexcept {
  abortRequested_.store(true, std::memory_order_release);
  cancelAll();
}

void Pipeline::cancelAll() noexcept {
  abortRequested_.store(true, std::memory_order_release);
  if (gate_) gate_->cancel();
  for (auto& pool : comps_.pools) {
    if (pool) pool->close();
  }
  rawQueue_.cancel();
  outputQueue_.cancel();
  if (comps_.source) {
    try {
      comps_.source->cancel();
    } catch (...) {
    }
  }
  if (comps_.transport) {
    try {
      comps_.transport->cancel();
    } catch (...) {
    }
  }
  if (output_) output_->cancel();
  captureCancel_.request_stop();
  workerCancel_.request_stop();
}

void Pipeline::stopCapture() noexcept {
  captureCancel_.request_stop();
  if (comps_.source) {
    try {
      comps_.source->cancel();
    } catch (...) {
    }
  }
}

void Pipeline::stop() { (void)stop(StopMode::Drain, config_.drainBudget); }

Result<void> Pipeline::stop(StopMode mode, Duration drainBudget) {
  std::unique_lock<std::mutex> lk(lifecycleMutex_);
  for (;;) {
    if (stopInProgress_) {
      lifecycleCv_.wait(lk, [&] { return !stopInProgress_; });
      continue;
    }
    if (startInProgress_) {
      // 启动阶段被停止：先请求取消（不持锁），再等待启动流程自行收敛
      lk.unlock();
      abortRequested_.store(true, std::memory_order_release);
      cancelAll();
      lk.lock();
      lifecycleCv_.wait(lk, [&] { return !startInProgress_; });
      continue;
    }
    break;
  }
  if (stopCompleted_.load(std::memory_order_acquire)) {
    return stopFailure_ ? Result<void>(*stopFailure_) : ok();
  }

  const PipelineState current = fsm_.state();
  if (current == PipelineState::Configured) {
    fsm_.transition(PipelineState::Stopping);
    fsm_.transition(PipelineState::Stopped);
    stopCompleted_.store(true, std::memory_order_release);
    return ok();
  }
  if (current == PipelineState::Stopped) {
    stopCompleted_.store(true, std::memory_order_release);
    return ok();
  }

  // 进入阻塞回收阶段：释放 lifecycleMutex_，并发 stop 在 lifecycleCv_ 上等待结果
  stopInProgress_ = true;
  lk.unlock();

  Result<void> finalResult = ok();
  {
    const bool faulted = (current == PipelineState::Faulted) || faulted_.load();
    const bool threadsAlive = threadsStarted_;
    std::optional<Error> timeoutErr;

    if (current == PipelineState::Starting) {
      // 启动进行中被停止（防御路径）：直接取消（线程可能仍在启动门等待）
      fsm_.transition(PipelineState::Stopping);
      abortRequested_.store(true, std::memory_order_release);
      cancelAll();
      if (threadsAlive) {
        completion_.waitAllUntil(std::chrono::steady_clock::now() + std::chrono::seconds(10));
      }
    } else if (faulted) {
      // 故障回收：确保中止，等待已创建线程完成
      abortRequested_.store(true, std::memory_order_release);
      cancelAll();
      if (threadsAlive) {
        completion_.waitAllUntil(std::chrono::steady_clock::now() + std::chrono::seconds(10));
      }
    } else if (mode == StopMode::Abort || abortRequested_.load(std::memory_order_acquire)) {
      if (current == PipelineState::Running || current == PipelineState::Starting) {
        fsm_.transition(PipelineState::Stopping);
      }
      cancelAll();
      if (threadsAlive) {
        // Abort 忽略排空预算，但必须有界等待取消传播；超时后仍 join 等待底层调用返回
        completion_.waitAllUntil(std::chrono::steady_clock::now() + std::chrono::seconds(10));
      }
    } else {
      // Drain：停止采集但保持处理/输出运行以排空已入队数据与控制尾帧
      if (current == PipelineState::Running) {
        fsm_.transition(PipelineState::Draining);
      }
      const auto deadline = std::chrono::steady_clock::now() + drainBudget;
      drainRequested_.store(true, std::memory_order_release);
      stopCapture();
      bool allDone = true;
      if (threadsAlive) {
        allDone = completion_.waitAllUntil(deadline);
      }
      if (!allDone) {
        timeoutErr = makeError(ErrorCode::Timeout, "drain budget exhausted, upgraded to abort");
        abortRequested_.store(true, std::memory_order_release);
        if (fsm_.state() == PipelineState::Draining) {
          fsm_.transition(PipelineState::Stopping);
        }
        cancelAll();
        completion_.waitAllUntil(std::chrono::steady_clock::now() + std::chrono::seconds(10));
      }
    }

    // 线程完成标志已置位（或已中止），join 回收句柄
    captureThread_.join();
    processThread_.join();
    outputThread_.join();
    threadsStarted_ = false;

    // 成功启动过的源只停止一次
    if (sourceStarted_ && comps_.source) {
      comps_.source->stop();
      sourceStarted_ = false;
    }
    for (auto& pool : comps_.pools) {
      if (pool) pool->close();
    }

    if (fsm_.state() != PipelineState::Faulted) {
      if (fsm_.state() == PipelineState::Draining) fsm_.transition(PipelineState::Stopping);
      fsm_.transition(PipelineState::Stopped);
    }

    if (timeoutErr) {
      {
        std::lock_guard<std::mutex> lkErr(errorMutex_);
        if (!firstError_) firstError_ = *timeoutErr;
      }
      stopFailure_ = timeoutErr;
      finalResult = *timeoutErr;
    } else if (fsm_.state() == PipelineState::Faulted) {
      auto root = lastError();
      if (root) {
        stopFailure_ = root;
        finalResult = *root;
      }
    }
  }

  {
    std::lock_guard<std::mutex> guard(lifecycleMutex_);
    stopCompleted_.store(true, std::memory_order_release);
    stopInProgress_ = false;
  }
  lifecycleCv_.notify_all();
  return finalResult;
}

// ---------------------------------------------------------------------------
// 错误与事件
// ---------------------------------------------------------------------------

int64_t Pipeline::nowMillis() const {
  if (comps_.clock) return comps_.clock->nowMillis();
  return steadyMillis();
}

int64_t Pipeline::steadyMillis() const {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void Pipeline::recordCaptureTime(std::uint64_t seq) {
  const std::int64_t now = steadyMicros();
  std::lock_guard<std::mutex> lk(latencyMutex_);
  if (captureSteadyMicros_.size() >= 4096) {
    // 下游长期丢弃时清理过旧条目，保持映射有界（seq 单调递增）
    for (auto it = captureSteadyMicros_.begin(); it != captureSteadyMicros_.end();) {
      if (it->first < seq && seq - it->first > 1024) {
        it = captureSteadyMicros_.erase(it);
      } else {
        ++it;
      }
    }
  }
  captureSteadyMicros_[seq] = now;
}

void Pipeline::recordDeliveryTime(std::uint64_t seq) {
  const std::int64_t now = steadyMicros();
  std::int64_t capturedAt = 0;
  {
    std::lock_guard<std::mutex> lk(latencyMutex_);
    auto it = captureSteadyMicros_.find(seq);
    if (it == captureSteadyMicros_.end()) return;
    capturedAt = it->second;
    captureSteadyMicros_.erase(it);
  }
  latency_.add(now > capturedAt ? static_cast<std::uint64_t>(now - capturedAt) : 0);
}

void Pipeline::emitEvent(PipelineEventType type, PipelineStage stage, const Error& err, int attempt) noexcept {
  if (!config_.onEvent) return;
  try {
    config_.onEvent(PipelineEvent{type, stage, err, attempt});
  } catch (...) {
    try {
      log::warn("Pipeline event callback threw an exception (ignored)");
    } catch (...) {
    }
  }
}

void Pipeline::fault(PipelineStage stage, const Error& err) noexcept {
  // 并发保护：只有真正完成 → Faulted 转移的那一次才保存根因、唤醒阻塞点并上报事件
  if (!fsm_.transition(PipelineState::Faulted)) {
    // 其余并发故障作为补充记录，不覆盖首个根因、不重复上报 Faulted
    try {
      log::warn(std::string("additional fault at ") + stageName(stage) + ": " + err.message());
    } catch (...) {
    }
    return;
  }
  faulted_.store(true, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(errorMutex_);
    if (!firstError_) firstError_ = err;
  }
  try {
    log::error(std::string("Pipeline faulted at ") + stageName(stage) + ": " + err.message());
  } catch (...) {
  }
  // 先保存状态并唤醒阻塞点，再在锁外通知用户
  cancelAll();
  emitEvent(PipelineEventType::Faulted, stage, err);
}

// ---------------------------------------------------------------------------
// 处理线程：帧处理、编码器恢复验证等待与排空
// ---------------------------------------------------------------------------

void Pipeline::processLoop(const StopToken& st) {
  struct OutputCloseGuard {
    BoundedQueue<OutputItem>& q;
    ~OutputCloseGuard() { q.close(); }
  } guard{outputQueue_};

  auto emitItem = [this, &st](OutputItem&& item) -> Result<void> {
    bool dropped = false;
    if (!outputQueue_.push(std::move(item), st, &dropped)) {
      return makeError(ErrorCode::Cancelled, "output queue closed");
    }
    if (dropped) {
      droppedOutputQueue_.fetch_add(1, std::memory_order_relaxed);
      if (config_.debug) log::debug("output queue: dropped oldest item (backpressure)");
    }
    return ok();
  };

  bool abortProcessing = false;
  while (!st.stop_requested() && !abortRequested_.load(std::memory_order_acquire)) {
    std::optional<FramePtr> item;
    const auto verifyDeadline = processor_->verificationDeadline();
    if (verifyDeadline) {
      // 编码器恢复验证期：等待新帧必须有截止时间，防止源无帧时永远等不到 IDR
      const auto now = std::chrono::steady_clock::now();
      if (now >= *verifyDeadline) {
        auto rr = processor_->handleVerificationTimeout();
        if (!rr) {
          abortProcessing = true;
          break;
        }
        continue;
      }
      item = rawQueue_.popUntil(st, *verifyDeadline);
      if (!item) {
        if (st.stop_requested() || abortRequested_.load(std::memory_order_acquire) ||
            rawQueue_.closed()) {
          break;
        }
        continue;  // 到达验证截止时间，回到循环顶部按超时处理
      }
    } else {
      item = rawQueue_.pop(st);
      if (!item) break;
    }
    auto r = processor_->process(std::move(*item), emitItem);
    if (!r) {
      abortProcessing = true;
      break;
    }
  }

  // 原始队列关闭且已排空：排空编码器尾帧后再由 guard 关闭输出队列
  if (!abortProcessing && !st.stop_requested() && !abortRequested_.load(std::memory_order_acquire)) {
    (void)processor_->drain(emitItem);
  }
}

// ---------------------------------------------------------------------------
// 输出线程：逐项写出、重连清理队列与收尾
// ---------------------------------------------------------------------------

void Pipeline::outputLoop(const StopToken& st) {
  while (!st.stop_requested() && !abortRequested_.load(std::memory_order_acquire)) {
    auto item = outputQueue_.pop(st);
    if (!item) break;
    const auto end = std::chrono::steady_clock::now() + config_.transportTimeout;
    bool delivered = false;
    auto wr = output_->write(*item, end, &delivered);
    if (wr && delivered) {
      std::uint64_t seq = 0;
      if (const auto* frame = std::get_if<FramePtr>(&*item)) {
        if (*frame) seq = (*frame)->captureSequence();
      } else {
        seq = std::get<AccessUnit>(*item).captureSequence;
      }
      recordDeliveryTime(seq);
    }
    // 重连成功：清空队列中重连前积压的旧项，避免旧 IDR 误触发恢复
    if (output_->consumeQueueFlushRequest()) {
      while (auto old = outputQueue_.tryPop()) {
        output_->noteQueuedItemDropped(*old);
      }
    }
    if (!wr) break;
  }
  (void)output_->finish(std::chrono::steady_clock::now() + config_.transportTimeout);
}

// ---------------------------------------------------------------------------
// 采集线程：源恢复（验证期 + 同一预算）
// ---------------------------------------------------------------------------

void Pipeline::captureLoop(const StopToken& st) {
  struct RawCloseGuard {
    BoundedQueue<FramePtr>& q;
    ~RawCloseGuard() { q.close(); }
  } guard{rawQueue_};

  const FrameFormat baseline = comps_.source->format();
  std::uint64_t nextCaptureSeq = 0;
  Backoff srcBackoff(config_.sourceRetry);
  bool srcFailing = false;
  Error srcLastErr;
  auto lastFrameAt = std::chrono::steady_clock::now();  // 最近成功采集时刻（失帧阈值起点）

  auto pushFrame = [&](FramePtr frame) -> bool {
    const std::uint64_t seq = nextCaptureSeq++;
    frame->setCaptureSequence(seq);
    bool dropped = false;
    if (!rawQueue_.push(std::move(frame), st, &dropped)) return false;
    captured_.fetch_add(1, std::memory_order_relaxed);
    recordCaptureTime(seq);
    if (dropped) {
      droppedRaw_.fetch_add(1, std::memory_order_relaxed);
      if (config_.debug) log::debug("raw queue: dropped oldest frame (backpressure)");
    }
    return true;
  };

  while (!st.stop_requested() && !abortRequested_.load(std::memory_order_acquire)) {
    auto r = comps_.source->nextFrame(config_.frameTimeout);
    if (r) {
      if (st.stop_requested() || abortRequested_.load(std::memory_order_acquire)) return;
      FramePtr frame = std::move(r).value();
      if (!frame || !isValidFormat(frame->format()) ||
          frame->planeCount() != planeCountFor(frame->format().pixelFormat)) {
        fault(PipelineStage::Source, makeError(ErrorCode::InvalidArgument, "source returned invalid frame"));
        return;
      }
      if (frame->format() != baseline) {
        fault(PipelineStage::Source,
              makeError(ErrorCode::UnsupportedFormat, "source format differs from negotiated format"));
        return;
      }
      lastFrameAt = std::chrono::steady_clock::now();
      if (!pushFrame(std::move(frame))) return;
      continue;
    }

    Error err = r.error();
    if (st.stop_requested() || abortRequested_.load(std::memory_order_acquire)) return;
    if (err.code == ErrorCode::Cancelled) return;  // 取消请求：按停止处理，不进入恢复

    const ErrorSeverity sev = severityOf(err.code);
    if (sev == ErrorSeverity::Transient) {
      // 无数据/池空：记录计数与最近成功采集时刻；仅配置阈值且持续无帧时才升级为源故障
      captureTimeouts_.fetch_add(1, std::memory_order_relaxed);
      const auto now = std::chrono::steady_clock::now();
      if (config_.sourceStallTimeout.count() > 0 && now - lastFrameAt >= config_.sourceStallTimeout) {
        const auto stalledMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - lastFrameAt).count();
        err = makeError(ErrorCode::Timeout,
                        "source stalled: no frame for " + std::to_string(stalledMs) +
                            " ms (last error: " + err.message() + ")");
      } else {
        continue;  // 偶发超时继续等待
      }
    }
    if (sev == ErrorSeverity::Fatal) {
      fault(PipelineStage::Source, err);
      return;
    }

    // Recoverable：进入/继续同一故障周期的恢复，预算在验证成功后才清零
    if (!srcFailing) {
      srcFailing = true;
      srcLastErr = err;
      srcBackoff.reset();
      emitEvent(PipelineEventType::StageError, PipelineStage::Source, err);
      log::warn("source error: " + err.message() + ", entering recovery");
    } else {
      srcLastErr = err;
    }

    bool recovered = false;
    bool gaveUp = false;
    bool stopped = false;
    bool fatal = false;

    while (!recovered && !gaveUp && !stopped && !fatal) {
      auto delay = srcBackoff.next();
      if (!delay) {
        emitEvent(PipelineEventType::RecoveryExhausted, PipelineStage::Source, srcLastErr, srcBackoff.attempt());
        log::error("source recovery exhausted after " + std::to_string(srcBackoff.attempt()) + " attempts");
        gaveUp = true;
        break;
      }
      if (!interruptibleSleep(st, *delay, abortRequested_)) {
        stopped = true;
        break;
      }
      emitEvent(PipelineEventType::RecoveryAttempt, PipelineStage::Source, srcLastErr, srcBackoff.attempt());

      auto rr = comps_.source->reset(std::chrono::steady_clock::now() + config_.recoveryVerifyTimeout);
      if (!rr) {
        srcLastErr = rr.error();
        log::warn("source reset failed: " + srcLastErr.message());
        // reset 返回时可能恰好收到停止请求：主动取消不得误记为恢复预算耗尽
        if (st.stop_requested() || abortRequested_.load(std::memory_order_acquire)) {
          stopped = true;
          break;
        }
        continue;  // 同一预算继续下一次尝试
      }

      // reset 成功只进入验证期：需要首个布局合法的有效帧才 Recovered
      const auto verifyDeadline = std::chrono::steady_clock::now() + config_.recoveryVerifyTimeout;
      bool attemptFailed = false;
      while (!recovered && !attemptFailed && !stopped && !fatal) {
        if (st.stop_requested() || abortRequested_.load(std::memory_order_acquire)) {
          stopped = true;
          break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= verifyDeadline) {
          srcLastErr = makeError(ErrorCode::Timeout, "source verification timed out");
          attemptFailed = true;
          break;
        }
        auto remain = std::chrono::duration_cast<Duration>(verifyDeadline - now);
        Duration wait = std::min(config_.frameTimeout, remain);
        if (wait.count() <= 0) wait = Duration{1};

        auto fr = comps_.source->nextFrame(wait);
        if (fr) {
          if (st.stop_requested() || abortRequested_.load(std::memory_order_acquire)) {
            stopped = true;
            break;
          }
          FramePtr f = std::move(fr).value();
          if (!f || !isValidFormat(f->format()) || f->format() != baseline ||
              f->planeCount() != planeCountFor(baseline.pixelFormat)) {
            fault(PipelineStage::Source,
                  makeError(ErrorCode::UnsupportedFormat,
                            "source format changed after recovery; reassembly required"));
            fatal = true;
            break;
          }
          if (!pushFrame(std::move(f))) {
            stopped = true;
            break;
          }
          lastFrameAt = std::chrono::steady_clock::now();
          sourceRecoveries_.fetch_add(1, std::memory_order_relaxed);
          emitEvent(PipelineEventType::Recovered, PipelineStage::Source, srcLastErr, srcBackoff.attempt());
          log::info("source recovered after " + std::to_string(srcBackoff.attempt()) + " attempt(s)");
          srcBackoff.reset();
          srcFailing = false;
          recovered = true;
        } else {
          Error e = fr.error();
          if (severityOf(e.code) == ErrorSeverity::Fatal) {
            fault(PipelineStage::Source, e);
            fatal = true;
            break;
          }
          if (e.code == ErrorCode::Cancelled) {
            stopped = true;
            break;
          }
          if (severityOf(e.code) == ErrorSeverity::Recoverable) {
            srcLastErr = e;
            attemptFailed = true;  // 验证期失败：继续消耗同一预算
            break;
          }
          // Transient（Timeout/OutOfBuffers）：在验证截止时间内继续尝试
          captureTimeouts_.fetch_add(1, std::memory_order_relaxed);
        }
      }
    }

    if (stopped || fatal) return;
    if (gaveUp) {
      fault(PipelineStage::Source, srcLastErr);
      return;
    }
    // recovered: 继续采集循环
  }
}

}  // namespace camera_toolkit
