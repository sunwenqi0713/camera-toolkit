/**
 * @file frame_processor.cpp
 * @brief FrameProcessor 实现：处理侧循环、编码器恢复与排空
 */
#include "frame_processor.h"

#include <chrono>
#include <string>

#include "camera_toolkit/core/logger.h"

namespace camera_toolkit {
namespace detail {

namespace {

/** @brief 处理线程退出时关闭输出队列，唤醒阻塞的输出线程 */
struct OutputCloseGuard {
  BoundedQueue<OutputItem>& q;
  ~OutputCloseGuard() { q.close(); }
};

}  // namespace

FrameProcessor::FrameProcessor(const PipelineConfig& config, BoundedQueue<FramePtr>& rawQueue,
                               BoundedQueue<OutputItem>& outputQueue, IFrameConverter* converter,
                               IOverlay* overlay, IVideoEncoder* encoder,
                               const std::atomic<bool>& abortRequested, EventSink emitEvent,
                               FaultSink fault)
    : config_(config),
      rawQueue_(rawQueue),
      outputQueue_(outputQueue),
      converter_(converter),
      overlay_(overlay),
      encoder_(encoder),
      abortRequested_(abortRequested),
      emitEvent_(std::move(emitEvent)),
      fault_(std::move(fault)) {}

FrameProcessor::~FrameProcessor() = default;

void FrameProcessor::requestKeyFrame() noexcept {
  keyFrameRequested_.store(true, std::memory_order_release);
}

FrameProcessorStats FrameProcessor::stats() const {
  FrameProcessorStats s;
  s.processedRaw = processedRaw_.load(std::memory_order_relaxed);
  s.encoded = encoded_.load(std::memory_order_relaxed);
  s.droppedAu = droppedAu_.load(std::memory_order_relaxed);
  s.encoderRecoveries = encoderRecoveries_.load(std::memory_order_relaxed);
  return s;
}

bool FrameProcessor::stopped(const StopToken& st) const {
  return st.stop_requested() || abortRequested_.load(std::memory_order_acquire);
}

Result<void> FrameProcessor::pushItem(OutputItem&& item, const StopToken& st) {
  bool dropped = false;
  if (!outputQueue_.push(std::move(item), st, &dropped)) {
    return makeError(ErrorCode::Cancelled, "output queue closed");
  }
  if (dropped) {
    droppedAu_.fetch_add(1, std::memory_order_relaxed);
    if (config_.debug) log::debug("output queue: dropped oldest item (backpressure)");
  }
  return ok();
}

Result<void> FrameProcessor::pushAu(AccessUnit&& au, const StopToken& st) {
  encoded_.fetch_add(1, std::memory_order_relaxed);
  return pushItem(OutputItem(std::move(au)), st);
}

Result<void> FrameProcessor::emitAu(AccessUnit&& au, const StopToken& st) {
  if (encAwaitSync_) {
    // 恢复交付条件：收到包含匹配 SPS/PPS 的 IDR；其他 AU 在验证期丢弃
    if (!(au.idr && au.selfContained)) {
      droppedAu_.fetch_add(1, std::memory_order_relaxed);
      return ok();
    }
    encAwaitSync_ = false;
    encoderRecoveries_.fetch_add(1, std::memory_order_relaxed);
    const int attempt = encBackoff_ ? encBackoff_->attempt() : 0;
    emitEvent_(PipelineEventType::Recovered, PipelineStage::Encoder, encLastErr_, attempt);
    log::info("encoder recovered after " + std::to_string(attempt) + " attempt(s)");
    if (encBackoff_) encBackoff_->reset();
    encFailing_ = false;
  }
  return pushAu(std::move(au), st);
}

Result<void> FrameProcessor::recoverEncoder(const StopToken& st, const Error& cause) {
  if (stopped(st)) {
    return makeError(ErrorCode::Cancelled, "stopped");
  }
  if (!encFailing_) {
    encFailing_ = true;
    encLastErr_ = cause;
    if (encBackoff_) encBackoff_->reset();
    emitEvent_(PipelineEventType::StageError, PipelineStage::Encoder, cause, 0);
    log::warn("encoder error: " + cause.message() + ", entering recovery");
  } else {
    encLastErr_ = cause;
  }
  encAwaitSync_ = false;  // 验证期再次失败：继续消耗同一预算

  while (!stopped(st)) {
    auto delay = encBackoff_ ? encBackoff_->next() : std::nullopt;
    if (!delay) {
      const int attempt = encBackoff_ ? encBackoff_->attempt() : 0;
      emitEvent_(PipelineEventType::RecoveryExhausted, PipelineStage::Encoder, encLastErr_, attempt);
      log::error("encoder recovery exhausted after " + std::to_string(attempt) + " attempts");
      return encLastErr_;
    }
    if (!interruptibleSleep(st, *delay, abortRequested_)) {
      return makeError(ErrorCode::Cancelled, "stopped");
    }
    emitEvent_(PipelineEventType::RecoveryAttempt, PipelineStage::Encoder, encLastErr_,
               encBackoff_->attempt());
    auto rr = encoder_->reset();
    if (!rr) {
      encLastErr_ = rr.error();
      continue;
    }
    encoder_->requestKeyFrame();
    encAwaitSync_ = true;
    encVerifyDeadline_ = std::chrono::steady_clock::now() + config_.recoveryVerifyTimeout;
    return ok();
  }
  return makeError(ErrorCode::Cancelled, "stopped");
}

void FrameProcessor::run(const StopToken& st) {
  OutputCloseGuard guard{outputQueue_};

  encBackoff_.emplace(config_.encoderRetry);
  encFailing_ = false;
  encAwaitSync_ = false;
  encLastErr_ = Error{};
  encVerifyDeadline_ = Deadline{};

  const EmitAu emitAuFn = [this, &st](AccessUnit&& au) { return emitAu(std::move(au), st); };

  while (true) {
    auto item = rawQueue_.pop(st);
    if (!item) break;
    FramePtr working = std::move(*item);
    processedRaw_.fetch_add(1, std::memory_order_relaxed);

    if (converter_) {
      auto r = converter_->convert(working->view());
      if (!r) {
        const Error& err = r.error();
        if (stopped(st)) return;
        if (severityOf(err.code) == ErrorSeverity::Transient) {
          if (err.code == ErrorCode::OutOfBuffers || err.code == ErrorCode::Timeout ||
              err.code == ErrorCode::Again) {
            continue;  // 暂时池空：丢弃当前帧
          }
        }
        fault_(PipelineStage::Converter, err);
        return;
      }
      working = std::move(r).value();
    }

    if (overlay_) {
      auto r = overlay_->apply(*working);
      if (!r) {
        log::warn("overlay: " + r.error().message());  // 叠加失败仅降级告警，不影响主链路
      }
    }

    if (!encoder_) {
      // 不编码：直接移交帧所有权，避免像素拷贝
      auto pr = pushItem(OutputItem(std::move(working)), st);
      if (!pr) return;  // 停止/取消
      continue;
    }

    // 输出侧的关键帧请求只经原子标志传入，在处理线程消费
    if (keyFrameRequested_.exchange(false, std::memory_order_acq_rel)) {
      encoder_->requestKeyFrame();
    }

    auto er = encoder_->encode(working->view(), emitAuFn);
    if (!er) {
      const Error err = er.error();
      if (stopped(st)) return;
      if (err.code == ErrorCode::Cancelled) return;  // 下游队列因停止关闭
      const ErrorSeverity sev = severityOf(err.code);
      if (sev == ErrorSeverity::Fatal) {
        fault_(PipelineStage::Encoder, err);
        return;
      }
      if (sev == ErrorSeverity::Transient) {
        if (err.code == ErrorCode::Again || err.code == ErrorCode::OutOfBuffers ||
            err.code == ErrorCode::Timeout) {
          continue;
        }
        fault_(PipelineStage::Encoder, err);
        return;
      }
      auto rr = recoverEncoder(st, err);
      if (!rr) {
        if (!stopped(st)) {
          fault_(PipelineStage::Encoder, rr.error());
        }
        return;
      }
      continue;  // 当前帧丢弃，下一帧在验证期继续编码
    }

    if (encAwaitSync_ && std::chrono::steady_clock::now() >= encVerifyDeadline_) {
      auto rr = recoverEncoder(st, makeError(ErrorCode::Timeout, "encoder verification timed out"));
      if (!rr) {
        if (!stopped(st)) {
          fault_(PipelineStage::Encoder, rr.error());
        }
        return;
      }
    }
  }

  // 原始队列关闭且已排空：排空编码器尾帧后再关闭输出队列
  if (encoder_ && !stopped(st)) {
    auto dr = encoder_->drain(emitAuFn);
    if (!dr) {
      if (!stopped(st) && dr.error().code != ErrorCode::Cancelled) {
        fault_(PipelineStage::Encoder, dr.error());
      }
      return;
    }
  }
}

}  // namespace detail
}  // namespace camera_toolkit
