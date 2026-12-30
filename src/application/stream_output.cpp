/**
 * @file stream_output.cpp
 * @brief StreamOutput 实现：单项写出、传输恢复与 sink 收尾
 */
#include "stream_output.h"

#include <chrono>
#include <string>

#include "camera_toolkit/core/logger.h"

namespace camera_toolkit {
namespace detail {

namespace {

/** @brief 将原始帧各平面按行写出（不写行尾对齐填充） */
Result<std::size_t> writeRawFrame(IByteSink& sink, const FrameBuffer& frame) {
  const FrameFormat& fmt = frame.format();
  std::size_t total = 0;
  for (std::size_t i = 0; i < frame.planeCount(); ++i) {
    const std::size_t rowBytes = planeRowBytes(fmt.pixelFormat, fmt.width, i);
    const std::size_t rows = planeRows(fmt.pixelFormat, fmt.height, i);
    const PlaneLayout& pl = frame.planeLayout(i);
    for (std::size_t r = 0; r < rows; ++r) {
      auto wr = sink.write(frame.data() + pl.offset + r * pl.stride, rowBytes);
      if (!wr) return wr.error();
      total += rowBytes;
    }
  }
  return total;
}

/** @brief 将原始帧打包为单个拥有型 Packet（用于无打包器的自定义传输） */
Packet rawFramePacket(const FrameBuffer& frame) {
  Packet p;
  p.marker = true;
  const FrameFormat& fmt = frame.format();
  for (std::size_t i = 0; i < frame.planeCount(); ++i) {
    const std::size_t rowBytes = planeRowBytes(fmt.pixelFormat, fmt.width, i);
    const std::size_t rows = planeRows(fmt.pixelFormat, fmt.height, i);
    const PlaneLayout& pl = frame.planeLayout(i);
    for (std::size_t r = 0; r < rows; ++r) {
      const uint8_t* row = frame.data() + pl.offset + r * pl.stride;
      p.data.insert(p.data.end(), row, row + rowBytes);
    }
  }
  return p;
}

}  // namespace

StreamOutput::StreamOutput(const PipelineConfig& config, ITransport* transport,
                           IPacketizer* packetizer, IByteSink* sink, StopToken stopToken,
                           const std::atomic<bool>& abortRequested,
                           const std::atomic<bool>& drainRequested, EventSink emitEvent,
                           FaultSink fault, RequestKeyFrame requestKeyFrame)
    : config_(config),
      transport_(transport),
      packetizer_(packetizer),
      sink_(sink),
      stopToken_(std::move(stopToken)),
      abortRequested_(abortRequested),
      drainRequested_(drainRequested),
      emitEvent_(std::move(emitEvent)),
      fault_(std::move(fault)),
      requestKeyFrame_(std::move(requestKeyFrame)),
      tx_(config.transportRetry) {}

StreamOutput::~StreamOutput() = default;

StreamOutputStats StreamOutput::stats() const {
  StreamOutputStats s;
  s.sentPackets = sentPackets_.load(std::memory_order_relaxed);
  s.sentBytes = sentBytes_.load(std::memory_order_relaxed);
  s.droppedAu = droppedAu_.load(std::memory_order_relaxed);
  s.transportRecoveries = transportRecoveries_.load(std::memory_order_relaxed);
  return s;
}

std::int64_t StreamOutput::steadyMillis() const {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::int64_t StreamOutput::verifyTimeoutMillis() const {
  const auto ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(config_.recoveryVerifyTimeout).count();
  return ms > 0 ? ms : 0;
}

void StreamOutput::beginVerification(std::int64_t nowMs) noexcept {
  tx_.reconnected = true;
  tx_.verifyDeadlineMs = nowMs + verifyTimeoutMillis();
}

bool StreamOutput::failVerification(std::int64_t nowMs) {
  const Error err = makeError(ErrorCode::Timeout, "transport verification timed out");
  tx_.lastError = err;
  tx_.reconnected = false;
  tx_.verifyDeadlineMs = 0;
  log::warn("transport verification timed out");
  if (!scheduleNextAttempt(nowMs)) {
    emitEvent_(PipelineEventType::RecoveryExhausted, PipelineStage::Transport, err,
               tx_.backoff.attempt());
    fault_(PipelineStage::Transport, err);
    return false;
  }
  return true;
}

bool StreamOutput::stopped() const {
  return stopToken_.stop_requested() || cancelled_.load(std::memory_order_acquire) ||
         abortRequested_.load(std::memory_order_acquire);
}

void StreamOutput::cancel() noexcept {
  cancelled_.store(true, std::memory_order_release);
}

bool StreamOutput::consumeQueueFlushRequest() noexcept {
  if (!flushQueuedRequested_) return false;
  flushQueuedRequested_ = false;
  return true;
}

void StreamOutput::noteQueuedItemDropped(const OutputItem& item) noexcept {
  if (const auto* au = std::get_if<AccessUnit>(&item)) {
    if (au->captureSequence > tx_.watermark) tx_.watermark = au->captureSequence;
  }
  // 原始帧直通：元素析构即归还帧池引用；两类输出项均计入输出丢弃统计
  droppedAu_.fetch_add(1, std::memory_order_relaxed);
}

StreamOutput::AuSendOutcome StreamOutput::sendAuToTransport(const AccessUnit& au, Deadline end) {
  AuSendOutcome outcome;
  auto emitPacket = [&](const Packet& p) -> Result<void> {
    auto sr = transport_->send(p, end);
    if (!sr) {
      outcome.kind = AuSendOutcome::SendFailed;
      outcome.error = sr.error();
      return sr.error();
    }
    sentPackets_.fetch_add(1, std::memory_order_relaxed);
    sentBytes_.fetch_add(p.data.size(), std::memory_order_relaxed);
    return ok();
  };
  if (packetizer_) {
    auto pr = packetizer_->packetize(au, emitPacket);
    if (outcome.kind == AuSendOutcome::SendFailed) return outcome;
    if (!pr) {
      outcome.kind = AuSendOutcome::PacketizeFailed;
      outcome.error = pr.error();
    }
    return outcome;
  }
  Packet p;
  p.data = au.annexB;
  p.marker = true;
  (void)emitPacket(p);
  return outcome;
}

StreamOutput::AuWriteOutcome StreamOutput::writeAuToSink(const AccessUnit& au) {
  AuWriteOutcome outcome;
  auto emitPacket = [&](const Packet& p) -> Result<void> {
    auto wr = sink_->write(p.data.data(), p.data.size());
    if (!wr) {
      outcome.kind = AuWriteOutcome::SinkFailed;
      outcome.error = wr.error();
      return wr.error();
    }
    sentPackets_.fetch_add(1, std::memory_order_relaxed);
    sentBytes_.fetch_add(p.data.size(), std::memory_order_relaxed);
    return ok();
  };
  if (packetizer_) {
    auto pr = packetizer_->packetize(au, emitPacket);
    if (outcome.kind == AuWriteOutcome::SinkFailed) return outcome;
    if (!pr) {
      outcome.kind = AuWriteOutcome::PacketizeFailed;
      outcome.error = pr.error();
    }
    return outcome;
  }
  auto wr = sink_->write(au.annexB.data(), au.annexB.size());
  if (!wr) {
    outcome.kind = AuWriteOutcome::SinkFailed;
    outcome.error = wr.error();
    return outcome;
  }
  sentPackets_.fetch_add(1, std::memory_order_relaxed);
  sentBytes_.fetch_add(au.annexB.size(), std::memory_order_relaxed);
  return outcome;
}

bool StreamOutput::scheduleNextAttempt(std::int64_t nowMs) {
  auto delay = tx_.backoff.next();
  if (!delay) return false;
  tx_.attempt = tx_.backoff.attempt();
  tx_.nextAttemptAtMs = nowMs + delay->count();
  return true;
}

bool StreamOutput::enterDegraded(const Error& err, std::uint64_t watermark) {
  // 返回 false 表示预算耗尽/致命错误，已 fault，调用方应停止
  if (severityOf(err.code) == ErrorSeverity::Fatal || err.code == ErrorCode::Cancelled) {
    fault_(PipelineStage::Transport, err);
    return false;
  }
  tx_.degraded = true;
  tx_.reconnected = false;
  tx_.verifyDeadlineMs = 0;
  tx_.watermark = watermark;
  tx_.lastError = err;
  tx_.backoff.reset();
  log::warn("transport send failed: " + err.message() + ", entering degraded mode");
  emitEvent_(PipelineEventType::StageError, PipelineStage::Transport, err, 0);
  if (!scheduleNextAttempt(steadyMillis())) {
    emitEvent_(PipelineEventType::RecoveryExhausted, PipelineStage::Transport, err,
               tx_.backoff.attempt());
    fault_(PipelineStage::Transport, err);
    return false;
  }
  return true;
}

Result<void> StreamOutput::write(const OutputItem& item, Deadline end, bool* delivered) {
  if (delivered) *delivered = false;
  auto draining = [this]() { return drainRequested_.load(std::memory_order_acquire); };

  // --- 原始帧直通输出 ---
  if (const auto* framePtr = std::get_if<FramePtr>(&item)) {
    const FramePtr& frame = *framePtr;
    if (!frame) return ok();
    if (transport_) {
      // 原始帧直通输出同样支持传输恢复：降级期间按退避重连，重连成功后发送的完整原始帧即算恢复
      if (tx_.degraded) {
        if (draining()) {
          // 降级期间 Drain：不重连、不开启新的恢复周期，丢弃未输出帧并记录未完成
          if (tx_.reconnected && steadyMillis() >= tx_.verifyDeadlineMs) {
            tx_.lastError = makeError(ErrorCode::Timeout, "transport verification timed out");
          }
          incompleteDuringDrain_ = true;
          droppedAu_.fetch_add(1, std::memory_order_relaxed);
          return ok();
        }
        const std::int64_t nowMs = steadyMillis();
        if (tx_.reconnected && nowMs >= tx_.verifyDeadlineMs) {
          if (stopped()) return makeError(ErrorCode::Cancelled, "stopped");
          droppedAu_.fetch_add(1, std::memory_order_relaxed);
          if (!failVerification(nowMs)) return tx_.lastError;
          return ok();
        }
        if (!tx_.reconnected) {
          if (nowMs < tx_.nextAttemptAtMs) {
            droppedAu_.fetch_add(1, std::memory_order_relaxed);
            return ok();  // 退避期内丢弃当前帧
          }
          emitEvent_(PipelineEventType::RecoveryAttempt, PipelineStage::Transport,
                     tx_.lastError, tx_.attempt);
          auto rr = transport_->reconnect(end);
          if (!rr) {
            if (rr.error().code == ErrorCode::Cancelled || stopped()) {
              return makeError(ErrorCode::Cancelled, "stopped");
            }
            tx_.lastError = rr.error();
            if (!scheduleNextAttempt(steadyMillis())) {
              emitEvent_(PipelineEventType::RecoveryExhausted, PipelineStage::Transport,
                         tx_.lastError, tx_.backoff.attempt());
              fault_(PipelineStage::Transport, tx_.lastError);
              return tx_.lastError;
            }
            return ok();
          }
          beginVerification(steadyMillis());
          flushQueuedRequested_ = true;  // 由 Pipeline 清空重连前积压的旧项
        }
      }

      Packet p = rawFramePacket(*frame);
      auto sr = transport_->send(p, end);
      if (!sr) {
        const Error err = sr.error();
        if (err.code == ErrorCode::Cancelled || stopped()) {
          return makeError(ErrorCode::Cancelled, "stopped");
        }
        droppedAu_.fetch_add(1, std::memory_order_relaxed);
        if (draining()) {
          // Drain 中传输失败：不开启新的无限恢复周期，保留根因并在结束时报告未完成输出
          tx_.degraded = true;
          tx_.reconnected = false;
          tx_.verifyDeadlineMs = 0;
          tx_.lastError = err;
          incompleteDuringDrain_ = true;
          return ok();
        }
        if (tx_.degraded) {
          // 恢复期内发送再次失败：继续消耗同一预算，不重置退避
          tx_.lastError = err;
          tx_.reconnected = false;
          tx_.verifyDeadlineMs = 0;
          if (!scheduleNextAttempt(steadyMillis())) {
            emitEvent_(PipelineEventType::RecoveryExhausted, PipelineStage::Transport,
                       tx_.lastError, tx_.backoff.attempt());
            fault_(PipelineStage::Transport, tx_.lastError);
            return tx_.lastError;
          }
          return ok();
        }
        if (!enterDegraded(err, 0)) return err;
        return ok();
      }
      sentPackets_.fetch_add(1, std::memory_order_relaxed);
      sentBytes_.fetch_add(p.data.size(), std::memory_order_relaxed);
      if (delivered) *delivered = true;
      if (tx_.degraded && tx_.reconnected) {
        transportRecoveries_.fetch_add(1, std::memory_order_relaxed);
        emitEvent_(PipelineEventType::Recovered, PipelineStage::Transport, tx_.lastError,
                   tx_.backoff.attempt());
        log::info("transport recovered after " + std::to_string(tx_.backoff.attempt()) +
                  " attempt(s)");
        tx_.degraded = false;
        tx_.reconnected = false;
        tx_.verifyDeadlineMs = 0;
        tx_.backoff.reset();
      }
      return ok();
    }
    if (sink_) {
      auto wr = writeRawFrame(*sink_, *frame);
      if (!wr) {
        fault_(PipelineStage::Sink, wr.error());
        return wr.error();
      }
      sentPackets_.fetch_add(1, std::memory_order_relaxed);
      sentBytes_.fetch_add(wr.value(), std::memory_order_relaxed);
      if (delivered) *delivered = true;
    }
    return ok();
  }

  // --- 编码访问单元输出 ---
  const AccessUnit& au = std::get<AccessUnit>(item);

  if (transport_) {
    if (tx_.degraded) {
      if (draining()) {
        // 降级期间 Drain：不重连，丢弃剩余 AU 并推进水位
        if (tx_.reconnected && steadyMillis() >= tx_.verifyDeadlineMs) {
          tx_.lastError = makeError(ErrorCode::Timeout, "transport verification timed out");
        }
        if (au.captureSequence > tx_.watermark) tx_.watermark = au.captureSequence;
        droppedAu_.fetch_add(1, std::memory_order_relaxed);
        incompleteDuringDrain_ = true;
        return ok();
      }
      const std::int64_t nowMs = steadyMillis();
      if (tx_.reconnected && nowMs >= tx_.verifyDeadlineMs) {
        if (stopped()) return makeError(ErrorCode::Cancelled, "stopped");
        if (au.captureSequence > tx_.watermark) tx_.watermark = au.captureSequence;
        droppedAu_.fetch_add(1, std::memory_order_relaxed);
        if (!failVerification(nowMs)) return tx_.lastError;
        return ok();
      }
      // 过滤重连前/重连时刻已存在的旧 AU（按采集序号边界）
      if (au.captureSequence <= tx_.watermark) {
        droppedAu_.fetch_add(1, std::memory_order_relaxed);
        return ok();
      }
      if (!tx_.reconnected) {
        if (steadyMillis() < tx_.nextAttemptAtMs) {
          if (au.captureSequence > tx_.watermark) tx_.watermark = au.captureSequence;
          droppedAu_.fetch_add(1, std::memory_order_relaxed);
          return ok();
        }
        emitEvent_(PipelineEventType::RecoveryAttempt, PipelineStage::Transport, tx_.lastError,
                   tx_.attempt);
        auto rr = transport_->reconnect(end);
        if (!rr) {
          if (rr.error().code == ErrorCode::Cancelled || stopped()) {
            return makeError(ErrorCode::Cancelled, "stopped");
          }
          tx_.lastError = rr.error();
          if (au.captureSequence > tx_.watermark) tx_.watermark = au.captureSequence;
          droppedAu_.fetch_add(1, std::memory_order_relaxed);
          if (!scheduleNextAttempt(steadyMillis())) {
            emitEvent_(PipelineEventType::RecoveryExhausted, PipelineStage::Transport,
                       tx_.lastError, tx_.backoff.attempt());
            fault_(PipelineStage::Transport, tx_.lastError);
            return tx_.lastError;
          }
          return ok();
        }
        // 重连成功：推进边界并请求 Pipeline 清空旧队列，再请求新关键帧；
        // 当前已取出的旧 AU 一并丢弃，避免旧 IDR 误触发恢复。
        beginVerification(steadyMillis());
        if (au.captureSequence > tx_.watermark) tx_.watermark = au.captureSequence;
        flushQueuedRequested_ = true;
        if (requestKeyFrame_) requestKeyFrame_();
        droppedAu_.fetch_add(1, std::memory_order_relaxed);
        return ok();
      }

      // 重连后验证期：只接受采集序号在边界之后、包含匹配 SPS/PPS 的 IDR 完整 AU
      if (!(au.idr && au.selfContained)) {
        if (au.captureSequence > tx_.watermark) tx_.watermark = au.captureSequence;
        droppedAu_.fetch_add(1, std::memory_order_relaxed);
        return ok();
      }
      AuSendOutcome oc = sendAuToTransport(au, end);
      if (oc.kind == AuSendOutcome::Ok) {
        transportRecoveries_.fetch_add(1, std::memory_order_relaxed);
        emitEvent_(PipelineEventType::Recovered, PipelineStage::Transport, tx_.lastError,
                   tx_.backoff.attempt());
        log::info("transport recovered after " + std::to_string(tx_.backoff.attempt()) +
                  " attempt(s)");
        tx_.degraded = false;
        tx_.reconnected = false;
        tx_.verifyDeadlineMs = 0;
        tx_.backoff.reset();
        if (delivered) *delivered = true;
        return ok();
      }
      if (oc.kind == AuSendOutcome::PacketizeFailed) {
        fault_(PipelineStage::Packetizer, oc.error);
        return oc.error;
      }
      // 验证 AU 发送失败：整 AU 放弃，继续同一预算；停止取消不算故障
      if (oc.error.code == ErrorCode::Cancelled || stopped()) {
        return makeError(ErrorCode::Cancelled, "stopped");
      }
      tx_.lastError = oc.error;
      tx_.reconnected = false;
      tx_.verifyDeadlineMs = 0;
      if (au.captureSequence > tx_.watermark) tx_.watermark = au.captureSequence;
      droppedAu_.fetch_add(1, std::memory_order_relaxed);
      if (draining()) {
        tx_.degraded = true;
        incompleteDuringDrain_ = true;
        return ok();
      }
      if (!scheduleNextAttempt(steadyMillis())) {
        emitEvent_(PipelineEventType::RecoveryExhausted, PipelineStage::Transport, tx_.lastError,
                   tx_.backoff.attempt());
        fault_(PipelineStage::Transport, tx_.lastError);
        return tx_.lastError;
      }
      return ok();
    }

    // 正常路径：发送完整 AU
    AuSendOutcome oc = sendAuToTransport(au, end);
    if (oc.kind == AuSendOutcome::Ok) {
      if (delivered) *delivered = true;
      return ok();
    }
    if (oc.kind == AuSendOutcome::PacketizeFailed) {
      fault_(PipelineStage::Packetizer, oc.error);
      return oc.error;
    }
    if (oc.error.code == ErrorCode::Cancelled || stopped()) {
      return makeError(ErrorCode::Cancelled, "stopped");
    }
    droppedAu_.fetch_add(1, std::memory_order_relaxed);
    if (draining()) {
      // Drain 不开启新的恢复周期：保留错误并判定输出未完成
      tx_.degraded = true;
      tx_.reconnected = false;
      tx_.verifyDeadlineMs = 0;
      if (au.captureSequence > tx_.watermark) tx_.watermark = au.captureSequence;
      tx_.lastError = oc.error;
      incompleteDuringDrain_ = true;
      return ok();
    }
    if (!enterDegraded(oc.error, au.captureSequence)) return oc.error;
    return ok();
  }

  // 无传输：写入 sink
  if (sink_) {
    auto wr = writeAuToSink(au);
    if (wr.kind == AuWriteOutcome::SinkFailed) {
      fault_(PipelineStage::Sink, wr.error);
      return wr.error;
    }
    if (wr.kind == AuWriteOutcome::PacketizeFailed) {
      fault_(PipelineStage::Packetizer, wr.error);
      return wr.error;
    }
    if (delivered) *delivered = true;
  }
  return ok();
}

Result<void> StreamOutput::finish(Deadline /*end*/) {
  Result<void> result = ok();
  // 无论正常排空还是中止，都执行必要收尾（flush/close）；失败时保留首个根因
  if (sink_) {
    auto fr = sink_->finish();
    if (!fr) {
      fault_(PipelineStage::Sink, fr.error());
      result = fr.error();
    }
  }

  // Drain 期间处于传输降级：未完成输出应返回错误并保留舍弃统计
  if (transport_ && drainRequested_.load(std::memory_order_acquire) &&
      (tx_.degraded || incompleteDuringDrain_)) {
    if (tx_.degraded && tx_.reconnected && steadyMillis() >= tx_.verifyDeadlineMs) {
      tx_.lastError = makeError(ErrorCode::Timeout, "transport verification timed out");
    }
    Error err = tx_.lastError;
    if (err.code == ErrorCode::Unknown && err.detail.empty()) {
      err = makeError(ErrorCode::SendFailed, "output incomplete: transport degraded during drain");
    }
    fault_(PipelineStage::Transport, err);
    if (result) result = err;
  }
  return result;
}

}  // namespace detail
}  // namespace camera_toolkit
