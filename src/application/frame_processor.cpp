/**
 * @file frame_processor.cpp
 * @brief FrameProcessor 实现：单帧处理、编码器恢复与排空
 */
#include "frame_processor.h"

#include <chrono>
#include <string>

#include "camera_toolkit/core/logger.h"

namespace camera_toolkit {
namespace detail {

FrameProcessor::FrameProcessor(const PipelineConfig& config, IFrameConverter* converter,
                               IOverlay* overlay, IVideoEncoder* encoder, StopToken stopToken,
                               const std::atomic<bool>& abortRequested, EventSink emitEvent,
                               FaultSink fault)
    : config_(config),
      converter_(converter),
      overlay_(overlay),
      encoder_(encoder),
      stopToken_(std::move(stopToken)),
      abortRequested_(abortRequested),
      emitEvent_(std::move(emitEvent)),
      fault_(std::move(fault)),
      encBackoff_(config.encoderRetry) {}

FrameProcessor::~FrameProcessor() = default;

void FrameProcessor::requestKeyFrame() noexcept {
  keyFrameRequested_.store(true, std::memory_order_release);
}

FrameProcessorStats FrameProcessor::stats() const {
  FrameProcessorStats s;
  s.processedRaw = processedRaw_.load(std::memory_order_relaxed);
  s.droppedConvert = droppedConvert_.load(std::memory_order_relaxed);
  s.overlayFailures = overlayFailures_.load(std::memory_order_relaxed);
  s.encoded = encoded_.load(std::memory_order_relaxed);
  s.droppedAu = droppedAu_.load(std::memory_order_relaxed);
  s.encoderRecoveries = encoderRecoveries_.load(std::memory_order_relaxed);
  return s;
}

std::optional<Deadline> FrameProcessor::verificationDeadline() const noexcept {
  if (!encAwaitSync_) return std::nullopt;
  return encVerifyDeadline_;
}

bool FrameProcessor::stopped() const {
  return stopToken_.stop_requested() || abortRequested_.load(std::memory_order_acquire);
}

Result<void> FrameProcessor::emitAu(AccessUnit&& au, const EmitItem& emit) {
  if (au.annexB.size() > config_.maxAccessUnitBytes) {
    droppedAu_.fetch_add(1, std::memory_order_relaxed);
    const Error err = makeError(ErrorCode::AccessUnitTooLarge,
                                "access unit size " + std::to_string(au.annexB.size()) +
                                    " exceeds limit " + std::to_string(config_.maxAccessUnitBytes));
    log::error(err.message());
    return err;
  }
  if (encAwaitSync_) {
    // 验证期截止后到达的 AU 不得用于恢复；处理循环随后按验证超时消耗同一预算
    if (std::chrono::steady_clock::now() >= encVerifyDeadline_) {
      droppedAu_.fetch_add(1, std::memory_order_relaxed);
      return ok();
    }
    // 恢复交付条件：收到包含匹配 SPS/PPS 的 IDR；其他 AU 在验证期丢弃
    if (!(au.idr && au.selfContained)) {
      droppedAu_.fetch_add(1, std::memory_order_relaxed);
      return ok();
    }
    encAwaitSync_ = false;
    encoderRecoveries_.fetch_add(1, std::memory_order_relaxed);
    const int attempt = encBackoff_.attempt();
    emitEvent_(PipelineEventType::Recovered, PipelineStage::Encoder, encLastErr_, attempt);
    log::info("encoder recovered after " + std::to_string(attempt) + " attempt(s)");
    encBackoff_.reset();
    encFailing_ = false;
  }
  auto r = emit(OutputItem(std::move(au)));
  if (r) encoded_.fetch_add(1, std::memory_order_relaxed);
  return r;
}

Result<void> FrameProcessor::recoverEncoder(const Error& cause) {
  if (stopped()) {
    return makeError(ErrorCode::Cancelled, "stopped");
  }
  if (!encFailing_) {
    encFailing_ = true;
    encLastErr_ = cause;
    encBackoff_.reset();
    emitEvent_(PipelineEventType::StageError, PipelineStage::Encoder, cause, 0);
    log::warn("encoder error: " + cause.message() + ", entering recovery");
  } else {
    encLastErr_ = cause;
  }
  encAwaitSync_ = false;  // 验证期再次失败：继续消耗同一预算

  while (!stopped()) {
    auto delay = encBackoff_.next();
    if (!delay) {
      const int attempt = encBackoff_.attempt();
      emitEvent_(PipelineEventType::RecoveryExhausted, PipelineStage::Encoder, encLastErr_, attempt);
      log::error("encoder recovery exhausted after " + std::to_string(attempt) + " attempts");
      return encLastErr_;
    }
    if (!interruptibleSleep(stopToken_, *delay, abortRequested_)) {
      return makeError(ErrorCode::Cancelled, "stopped");
    }
    emitEvent_(PipelineEventType::RecoveryAttempt, PipelineStage::Encoder, encLastErr_,
               encBackoff_.attempt());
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

Result<void> FrameProcessor::handleVerificationTimeout() {
  auto rr = recoverEncoder(makeError(ErrorCode::Timeout, "encoder verification timed out"));
  if (!rr) {
    if (!stopped()) {
      fault_(PipelineStage::Encoder, rr.error());
    }
    return rr;
  }
  return ok();
}

Result<void> FrameProcessor::process(FramePtr frame, const EmitItem& emit) {
  if (!frame) return ok();
  processedRaw_.fetch_add(1, std::memory_order_relaxed);

  FramePtr working = std::move(frame);
  if (converter_) {
    auto r = converter_->convert(working->view());
    if (!r) {
      if (stopped()) return makeError(ErrorCode::Cancelled, "stopped");
      const Error& err = r.error();
      if (severityOf(err.code) == ErrorSeverity::Transient &&
          (err.code == ErrorCode::OutOfBuffers || err.code == ErrorCode::Timeout ||
           err.code == ErrorCode::Again)) {
        droppedConvert_.fetch_add(1, std::memory_order_relaxed);
        return ok();  // 暂时池空：丢弃当前帧（计数）
      }
      fault_(PipelineStage::Converter, err);
      return err;
    }
    working = std::move(r).value();
  }

  if (overlay_) {
    auto r = overlay_->apply(*working);
    if (!r) {
      overlayFailures_.fetch_add(1, std::memory_order_relaxed);
      const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count();
      if (overlayFailures_.load(std::memory_order_relaxed) == 1 ||
          nowMs - lastOverlayWarnMs_ >= 1000) {
        lastOverlayWarnMs_ = nowMs;
        log::warn("overlay failed, frame dropped: " + r.error().message());
      }
      // 失败可能已部分写坏像素，丢弃该帧，避免污染主链路
      return ok();
    }
  }

  if (!encoder_) {
    // 不编码：直接移交帧所有权，避免像素拷贝
    return emit(OutputItem(std::move(working)));
  }

  // 输出侧的关键帧请求只经原子标志传入，在处理线程消费
  if (keyFrameRequested_.exchange(false, std::memory_order_acq_rel)) {
    encoder_->requestKeyFrame();
  }

  const EmitAu emitAuFn = [this, &emit](AccessUnit&& au) { return emitAu(std::move(au), emit); };
  auto er = encoder_->encode(working->view(), emitAuFn);
  if (!er) {
    const Error err = er.error();
    if (stopped()) return makeError(ErrorCode::Cancelled, "stopped");
    if (err.code == ErrorCode::Cancelled) return err;  // 下游队列因停止关闭
    const ErrorSeverity sev = severityOf(err.code);
    if (sev == ErrorSeverity::Fatal) {
      fault_(PipelineStage::Encoder, err);
      return err;
    }
    if (sev == ErrorSeverity::Transient) {
      if (err.code == ErrorCode::Again || err.code == ErrorCode::OutOfBuffers ||
          err.code == ErrorCode::Timeout) {
        return ok();
      }
      fault_(PipelineStage::Encoder, err);
      return err;
    }
    auto rr = recoverEncoder(err);
    if (!rr) {
      if (!stopped()) {
        fault_(PipelineStage::Encoder, rr.error());
      }
      return rr;
    }
    return ok();  // 当前帧丢弃，后续帧在验证期继续编码
  }

  if (encAwaitSync_ && std::chrono::steady_clock::now() >= encVerifyDeadline_) {
    auto rr = recoverEncoder(makeError(ErrorCode::Timeout, "encoder verification timed out"));
    if (!rr) {
      if (!stopped()) {
        fault_(PipelineStage::Encoder, rr.error());
      }
      return rr;
    }
  }
  return ok();
}

Result<void> FrameProcessor::drain(const EmitItem& emit) {
  if (!encoder_ || stopped()) return ok();
  const EmitAu emitAuFn = [this, &emit](AccessUnit&& au) { return emitAu(std::move(au), emit); };
  auto dr = encoder_->drain(emitAuFn);
  if (!dr) {
    if (!stopped() && dr.error().code != ErrorCode::Cancelled) {
      fault_(PipelineStage::Encoder, dr.error());
    }
    return dr;
  }
  return ok();
}

}  // namespace detail
}  // namespace camera_toolkit
