/**
 * @file stream_output.cpp
 * @brief StreamOutput 实现：输出循环、传输恢复与 sink 收尾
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

StreamOutput::StreamOutput(const PipelineConfig& config, BoundedQueue<OutputItem>& outputQueue,
                           ITransport* transport, IPacketizer* packetizer, IByteSink* sink,
                           const std::atomic<bool>& abortRequested, EventSink emitEvent,
                           FaultSink fault, RequestKeyFrame requestKeyFrame)
    : config_(config),
      outputQueue_(outputQueue),
      transport_(transport),
      packetizer_(packetizer),
      sink_(sink),
      abortRequested_(abortRequested),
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

bool StreamOutput::isStopped(const StopToken& st) const {
  return st.stop_requested() || abortRequested_.load(std::memory_order_acquire);
}

StreamOutput::AuSendOutcome StreamOutput::sendAuToTransport(const AccessUnit& au) {
  AuSendOutcome outcome;
  auto emitPacket = [&](const Packet& p) -> Result<void> {
    auto sr = transport_->send(p, std::chrono::steady_clock::now() + config_.transportTimeout);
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

Result<void> StreamOutput::writeAuToSink(const AccessUnit& au) {
  bool sinkFailed = false;
  Error sinkErr;
  auto emitPacket = [&](const Packet& p) -> Result<void> {
    auto wr = sink_->write(p.data.data(), p.data.size());
    if (!wr) {
      sinkFailed = true;
      sinkErr = wr.error();
      return wr.error();
    }
    sentPackets_.fetch_add(1, std::memory_order_relaxed);
    sentBytes_.fetch_add(p.data.size(), std::memory_order_relaxed);
    return ok();
  };
  if (packetizer_) {
    auto pr = packetizer_->packetize(au, emitPacket);
    if (sinkFailed) return sinkErr;
    if (!pr) return pr.error();
    return ok();
  }
  auto wr = sink_->write(au.annexB.data(), au.annexB.size());
  if (!wr) return wr.error();
  sentPackets_.fetch_add(1, std::memory_order_relaxed);
  sentBytes_.fetch_add(au.annexB.size(), std::memory_order_relaxed);
  return ok();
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

void StreamOutput::run(const StopToken& st) {
  tx_ = TransportRecovery(config_.transportRetry);
  bool stopLoop = false;

  while (!stopLoop) {
    auto item = outputQueue_.pop(st);
    if (!item) break;
    OutputItem& outItem = *item;

    // --- 原始帧直通输出 ---
    if (std::holds_alternative<FramePtr>(outItem)) {
      FramePtr frame = std::move(std::get<FramePtr>(outItem));
      if (!frame) continue;
      if (transport_) {
        // 原始帧直通输出同样支持传输恢复：降级期间按退避重连，重连成功后发送的完整原始帧即算恢复
        if (tx_.degraded) {
          if (!tx_.reconnected) {
            if (steadyMillis() < tx_.nextAttemptAtMs) {
              continue;  // 退避期内丢弃当前帧
            }
            emitEvent_(PipelineEventType::RecoveryAttempt, PipelineStage::Transport,
                       tx_.lastError, tx_.attempt);
            auto rr = transport_->reconnect(std::chrono::steady_clock::now() + config_.transportTimeout);
            if (!rr) {
              if (rr.error().code == ErrorCode::Cancelled || isStopped(st)) {
                stopLoop = true;
                continue;
              }
              tx_.lastError = rr.error();
              if (!scheduleNextAttempt(steadyMillis())) {
                emitEvent_(PipelineEventType::RecoveryExhausted, PipelineStage::Transport,
                           tx_.lastError, tx_.backoff.attempt());
                fault_(PipelineStage::Transport, tx_.lastError);
                stopLoop = true;
              }
              continue;
            }
            tx_.reconnected = true;
          }
        }

        Packet p = rawFramePacket(*frame);
        auto sr = transport_->send(p, std::chrono::steady_clock::now() + config_.transportTimeout);
        if (!sr) {
          const Error err = sr.error();
          if (err.code == ErrorCode::Cancelled || isStopped(st)) {
            stopLoop = true;
            continue;
          }
          if (!enterDegraded(err, 0)) stopLoop = true;
          continue;
        }
        sentPackets_.fetch_add(1, std::memory_order_relaxed);
        sentBytes_.fetch_add(p.data.size(), std::memory_order_relaxed);
        if (tx_.degraded && tx_.reconnected) {
          transportRecoveries_.fetch_add(1, std::memory_order_relaxed);
          emitEvent_(PipelineEventType::Recovered, PipelineStage::Transport, tx_.lastError,
                     tx_.backoff.attempt());
          log::info("transport recovered after " + std::to_string(tx_.backoff.attempt()) +
                    " attempt(s)");
          tx_.degraded = false;
          tx_.reconnected = false;
          tx_.backoff.reset();
        }
      } else if (sink_) {
        auto wr = writeRawFrame(*sink_, *frame);
        if (!wr) {
          fault_(PipelineStage::Sink, wr.error());
          stopLoop = true;
          continue;
        }
        sentPackets_.fetch_add(1, std::memory_order_relaxed);
        sentBytes_.fetch_add(wr.value(), std::memory_order_relaxed);
      }
      continue;
    }

    // --- 编码访问单元输出 ---
    AccessUnit& au = std::get<AccessUnit>(outItem);

    if (transport_) {
      if (tx_.degraded) {
        // 过滤重连前/重连时刻已存在的旧 AU（按采集序号边界）
        if (au.captureSequence <= tx_.watermark) {
          droppedAu_.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        if (!tx_.reconnected) {
          if (steadyMillis() < tx_.nextAttemptAtMs) {
            droppedAu_.fetch_add(1, std::memory_order_relaxed);
            continue;
          }
          emitEvent_(PipelineEventType::RecoveryAttempt, PipelineStage::Transport,
                     tx_.lastError, tx_.attempt);
          auto rr =
              transport_->reconnect(std::chrono::steady_clock::now() + config_.transportTimeout);
          if (!rr) {
            if (rr.error().code == ErrorCode::Cancelled || isStopped(st)) {
              stopLoop = true;
              continue;
            }
            tx_.lastError = rr.error();
            droppedAu_.fetch_add(1, std::memory_order_relaxed);
            if (!scheduleNextAttempt(steadyMillis())) {
              emitEvent_(PipelineEventType::RecoveryExhausted, PipelineStage::Transport,
                         tx_.lastError, tx_.backoff.attempt());
              fault_(PipelineStage::Transport, tx_.lastError);
              stopLoop = true;
            }
            continue;
          }
          // 重连成功：请求处理侧下一帧为 IDR；当前已排队 AU 丢弃，等待新同步 AU 验证
          tx_.reconnected = true;
          if (requestKeyFrame_) requestKeyFrame_();
          droppedAu_.fetch_add(1, std::memory_order_relaxed);
          continue;
        }

        // 重连后验证期：只接受采集序号在边界之后、包含匹配 SPS/PPS 的 IDR 完整 AU
        if (!(au.idr && au.selfContained)) {
          droppedAu_.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        AuSendOutcome oc = sendAuToTransport(au);
        if (oc.kind == AuSendOutcome::Ok) {
          transportRecoveries_.fetch_add(1, std::memory_order_relaxed);
          emitEvent_(PipelineEventType::Recovered, PipelineStage::Transport, tx_.lastError,
                     tx_.backoff.attempt());
          log::info("transport recovered after " + std::to_string(tx_.backoff.attempt()) +
                    " attempt(s)");
          tx_.degraded = false;
          tx_.reconnected = false;
          tx_.backoff.reset();
          continue;
        }
        if (oc.kind == AuSendOutcome::PacketizeFailed) {
          fault_(PipelineStage::Packetizer, oc.error);
          stopLoop = true;
          continue;
        }
        // 验证 AU 发送失败：整 AU 放弃，继续同一预算；停止取消不算故障
        if (oc.error.code == ErrorCode::Cancelled || isStopped(st)) {
          stopLoop = true;
          continue;
        }
        tx_.lastError = oc.error;
        tx_.reconnected = false;
        droppedAu_.fetch_add(1, std::memory_order_relaxed);
        if (!scheduleNextAttempt(steadyMillis())) {
          emitEvent_(PipelineEventType::RecoveryExhausted, PipelineStage::Transport,
                     tx_.lastError, tx_.backoff.attempt());
          fault_(PipelineStage::Transport, tx_.lastError);
          stopLoop = true;
        }
        continue;
      }

      // 正常路径：发送完整 AU
      AuSendOutcome oc = sendAuToTransport(au);
      if (oc.kind == AuSendOutcome::Ok) continue;
      if (oc.kind == AuSendOutcome::PacketizeFailed) {
        fault_(PipelineStage::Packetizer, oc.error);
        stopLoop = true;
        continue;
      }
      if (oc.error.code == ErrorCode::Cancelled || isStopped(st)) {
        stopLoop = true;
        continue;
      }
      droppedAu_.fetch_add(1, std::memory_order_relaxed);
      if (!enterDegraded(oc.error, au.captureSequence)) stopLoop = true;
      continue;
    }

    // 无传输：写入 sink
    if (sink_) {
      auto wr = writeAuToSink(au);
      if (!wr) {
        // 区分 sink 写失败与打包失败（打包失败已由上面流程返回错误）
        if (wr.error().code == ErrorCode::WriteFailed) {
          fault_(PipelineStage::Sink, wr.error());
        } else {
          fault_(PipelineStage::Packetizer, wr.error());
        }
        stopLoop = true;
        continue;
      }
    }
  }

  // 无论正常排空还是中止，都执行必要收尾（flush/close）；失败时保留首个根因
  if (sink_) {
    auto fr = sink_->finish();
    if (!fr) {
      fault_(PipelineStage::Sink, fr.error());
    }
  }
}

}  // namespace detail
}  // namespace camera_toolkit
