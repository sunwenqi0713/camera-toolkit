/**
 * @file pipeline.cpp
 * @brief Pipeline 编排器实现：三线程分级流水线 + 分级错误恢复
 *
 * 错误处理遵循 core/error.h 的三级分类：
 *  - Transient   → 原地重试（不重建组件、不上报事件）；
 *  - Recoverable → 在故障阶段所属线程内按 RetryPolicy 退避恢复
 *                  （source.reset / encoder.reset / transport.reconnect），
 *                  预算耗尽才进入 Faulted；
 *  - Fatal       → 立即 Faulted。
 * 恢复过程通过 PipelineEvent 回调结构化上报，测试与上层可观测。
 */
#include "camera_toolkit/application/pipeline.h"

#include <chrono>

#include "camera_toolkit/core/logger.h"

namespace camera_toolkit {

namespace {

/**
 * @brief Pipeline 状态转移守卫
 */
bool pipelineGuard(PipelineState from, PipelineState to) {
  switch (to) {
    case PipelineState::Running:
      return from == PipelineState::Configured;
    case PipelineState::Draining:
      return from == PipelineState::Running;
    case PipelineState::Stopped:
      return from == PipelineState::Draining || from == PipelineState::Faulted ||
             from == PipelineState::Configured;
    case PipelineState::Faulted:
      return from == PipelineState::Running || from == PipelineState::Configured ||
             from == PipelineState::Draining;
    default:
      return false;
  }
}

const char* stageName(PipelineStage stage) {
  switch (stage) {
    case PipelineStage::Source: return "source";
    case PipelineStage::Converter: return "converter";
    case PipelineStage::Overlay: return "overlay";
    case PipelineStage::Encoder: return "encoder";
    case PipelineStage::Packetizer: return "packetizer";
    case PipelineStage::Transport: return "transport";
  }
  return "unknown";
}

}  // namespace

Pipeline::Pipeline(PipelineComponents components, PipelineConfig config)
    : comps_(std::move(components)),
      config_(std::move(config)),
      rawQueue_(config_.rawQueueDepth, config_.rawPolicy),
      encodedQueue_(config_.encodedQueueDepth, config_.encodedPolicy),
      fsm_(PipelineState::Configured, pipelineGuard) {}

Pipeline::~Pipeline() { stop(); }

PipelineState Pipeline::state() const { return fsm_.state(); }

bool Pipeline::finished() const {
  PipelineState s = fsm_.state();
  return s == PipelineState::Stopped || s == PipelineState::Faulted;
}

Result<void> Pipeline::start() {
  if (!comps_.source) {
    return makeError(ErrorCode::InvalidState, "pipeline has no video source");
  }
  if (!fsm_.transition(PipelineState::Running)) {
    return makeError(ErrorCode::InvalidState, "pipeline cannot start from current state");
  }

  auto r = comps_.source->start();
  if (!r) {
    fault(PipelineStage::Source, r.error());
    return r.error();
  }

  captureThread_ = StoppableThread([this](const StopToken& st) { captureLoop(st); });
  processThread_ = StoppableThread([this](const StopToken& st) { processLoop(st); });
  outputThread_ = StoppableThread([this](const StopToken& st) { outputLoop(st); });

  log::info("Pipeline started");
  return ok();
}

void Pipeline::requestStop() {
  // 唤醒所有可能阻塞的调用：帧池 acquire / 队列 pop/push
  for (auto& pool : comps_.pools) {
    if (pool) pool->close();
  }
  rawQueue_.close();
  encodedQueue_.close();
  captureThread_.request_stop();
  processThread_.request_stop();
  outputThread_.request_stop();
}

void Pipeline::stop() {
  if (finished() && !captureThread_.joinable() && !processThread_.joinable() && !outputThread_.joinable()) {
    return;  // 已停止且线程已回收
  }

  const bool faulted = (fsm_.state() == PipelineState::Faulted);
  if (fsm_.state() == PipelineState::Running) {
    fsm_.transition(PipelineState::Draining);
  }

  // 先停止采集线程：不再产生新帧
  captureThread_.request_stop();

  if (faulted) {
    // 故障中止：唤醒所有阻塞点并丢弃在途数据
    requestStop();
  }
  captureThread_.join();

  // 优雅排空：按 采集 → 处理 → 输出 的顺序关闭队列，下游取尽已入队数据后自然退出。
  // （故障路径下队列已由 requestStop() 关闭且处理/输出线程已收到停止请求，pop 立即返回，等同丢弃。）
  rawQueue_.close();
  processThread_.join();
  encodedQueue_.close();
  outputThread_.join();

  if (comps_.source) comps_.source->stop();

  if (fsm_.state() != PipelineState::Faulted) {
    fsm_.transition(PipelineState::Stopped);
  }
  log::info("Pipeline stopped");
}

// ---------------------------------------------------------------------------
// 错误恢复
// ---------------------------------------------------------------------------

int64_t Pipeline::nowMillis() const {
  if (comps_.clock) return comps_.clock->nowMillis();
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void Pipeline::emitEvent(PipelineEventType type, PipelineStage stage, const Error& err, int attempt) {
  if (!config_.onEvent) return;
  try {
    config_.onEvent(PipelineEvent{type, stage, err, attempt});
  } catch (...) {
    log::warn("Pipeline event callback threw an exception (ignored)");
  }
}

void Pipeline::fault(PipelineStage stage, const Error& err) {
  // 并发保护：多个工作线程可能同时失败，只有真正完成 Running/Draining → Faulted
  // 转移的那一次才上报事件并请求停机，避免重复的 Faulted 事件与冗余唤醒。
  if (!fsm_.transition(PipelineState::Faulted)) return;
  log::error(std::string("Pipeline faulted at ") + stageName(stage) + ": " + err.message());
  emitEvent(PipelineEventType::Faulted, stage, err);
  requestStop();  // 通知其余线程退出（不在此 join，避免自 join 死锁）
}

bool Pipeline::recoverStage(const StopToken& st, PipelineStage stage, const Error& cause,
                            const RetryPolicy& policy, const std::function<Result<void>()>& recoverFn) {
  log::warn(std::string(stageName(stage)) + " error: " + cause.message() + ", entering recovery");
  emitEvent(PipelineEventType::StageError, stage, cause);

  Backoff backoff(policy);
  Error lastError = cause;
  while (!st.stop_requested()) {
    auto delay = backoff.next();
    if (!delay) {
      log::error(std::string(stageName(stage)) + " recovery exhausted after " +
                 std::to_string(backoff.attempt()) + " attempts");
      emitEvent(PipelineEventType::RecoveryExhausted, stage, lastError, backoff.attempt());
      return false;
    }
    if (!interruptibleSleep(st, *delay)) return false;  // 停机打断：由调用方判定，不 Faulted

    emitEvent(PipelineEventType::RecoveryAttempt, stage, lastError, backoff.attempt());
    auto r = recoverFn();
    if (r) {
      log::info(std::string(stageName(stage)) + " recovered after " + std::to_string(backoff.attempt()) +
                " attempt(s)");
      emitEvent(PipelineEventType::Recovered, stage, lastError, backoff.attempt());
      return true;
    }
    lastError = r.error();
    log::warn(std::string(stageName(stage)) + " recovery attempt " + std::to_string(backoff.attempt()) +
              " failed: " + lastError.message());
  }
  return false;
}

// ---------------------------------------------------------------------------
// 线程体
// ---------------------------------------------------------------------------

void Pipeline::captureLoop(const StopToken& st) {
  while (!st.stop_requested()) {
    auto r = comps_.source->nextFrame(config_.frameTimeout);
    if (!r) {
      const Error& err = r.error();
      switch (severityOf(err.code)) {
        case ErrorSeverity::Transient:
          continue;  // 无数据 / 下游繁忙：稍后重试（背压）
        case ErrorSeverity::Recoverable:
          // 设备错误（如 USB 拔插）：重开设备，成功后继续采集
          if (recoverStage(st, PipelineStage::Source, err, config_.sourceRetry,
                           [this] { return comps_.source->reset(); })) {
            continue;
          }
          if (!st.stop_requested()) fault(PipelineStage::Source, err);
          return;
        case ErrorSeverity::Fatal:
          fault(PipelineStage::Source, err);
          return;
      }
    }

    FramePtr frame = std::move(r).value();
    bool dropped = false;
    if (!rawQueue_.push(std::move(frame), st, &dropped)) {
      break;  // 队列关闭或收到停止
    }
    if (dropped && config_.debug) log::debug("raw queue: dropped oldest frame (backpressure)");
  }
}

void Pipeline::processLoop(const StopToken& st) {
  while (true) {
    auto item = rawQueue_.pop(st);
    if (!item) break;  // 停止或队列排空

    FramePtr working = std::move(*item);

    // 转换
    if (comps_.converter) {
      auto r = comps_.converter->convert(working->view());
      if (!r) {
        if (severityOf(r.error().code) == ErrorSeverity::Transient) continue;
        fault(PipelineStage::Converter, r.error());
        break;
      }
      working = std::move(r).value();
    }

    // 时间戳叠加（原地修改 Y 平面）：失败仅降级为告警，不影响主链路
    if (comps_.overlay) {
      auto r = comps_.overlay->apply(*working);
      if (!r) log::warn("overlay: " + r.error().message());
    }

    if (comps_.encoder) {
      auto r = comps_.encoder->encode(working->view());
      if (!r) {
        const Error& err = r.error();
        switch (severityOf(err.code)) {
          case ErrorSeverity::Transient:
            continue;  // Again：编码器延迟，等下一帧
          case ErrorSeverity::Recoverable:
            // 重建编码器；当前帧丢弃，恢复后请求关键帧让码流可重新解码
            if (recoverStage(st, PipelineStage::Encoder, err, config_.encoderRetry,
                             [this] { return comps_.encoder->reset(); })) {
              comps_.encoder->requestKeyFrame();
              continue;
            }
            if (!st.stop_requested()) fault(PipelineStage::Encoder, err);
            return;
          case ErrorSeverity::Fatal:
            fault(PipelineStage::Encoder, err);
            return;
        }
      }
      EncodedFrame enc = std::move(r).value();
      if (enc.empty()) continue;
      if (!encodedQueue_.push(std::move(enc), st)) break;
    } else {
      // 无编码器：末级即（转换后的）帧字节，包装为 EncodedFrame 交给输出线程
      EncodedFrame rawOut;
      rawOut.data.assign(working->data(), working->data() + working->size());
      rawOut.type = NalType::None;
      rawOut.pts = working->pts();
      if (!encodedQueue_.push(std::move(rawOut), st)) break;
    }
  }
}

void Pipeline::outputLoop(const StopToken& st) {
  TransportRecovery recovery(config_.transportRetry);
  while (true) {
    auto item = encodedQueue_.pop(st);
    if (!item) break;
    if (!emitEncoded(*item, recovery)) return;  // 传输重试预算耗尽 → 已 Faulted
  }
}

bool Pipeline::emitEncoded(const EncodedFrame& encoded, TransportRecovery& recovery) {
  if (comps_.packetizer) {
    comps_.packetizer->submit(encoded);
    while (auto pkt = comps_.packetizer->next()) {
      if (comps_.transport) {
        if (!sendPacket(*pkt, recovery)) return false;
      } else if (comps_.sink) {
        comps_.sink->write(pkt->data.data(), pkt->data.size());
      }
    }
  } else {
    // 无打包器：直接输出编码/原始字节
    if (comps_.transport) {
      Packet p;
      p.data = encoded.data;  // 拷贝为拥有型包
      p.marker = true;
      if (!sendPacket(p, recovery)) return false;
    } else if (comps_.sink) {
      comps_.sink->write(encoded.data.data(), encoded.data.size());
    }
  }
  return true;
}

bool Pipeline::sendPacket(const Packet& packet, TransportRecovery& recovery) {
  // 正常路径：直接发送；失败按严重级别处理
  if (!recovery.degraded) {
    auto r = comps_.transport->send(packet);
    if (r) return true;

    const Error& err = r.error();
    if (severityOf(err.code) == ErrorSeverity::Fatal) {
      fault(PipelineStage::Transport, err);
      return false;
    }

    // 进入降级：本包丢弃，按退避节奏安排首次重连（不阻塞输出线程，实时包过期即弃）
    recovery.degraded = true;
    recovery.lastError = err;
    recovery.backoff.reset();
    log::warn("transport send failed: " + err.message() + ", entering degraded mode");
    emitEvent(PipelineEventType::StageError, PipelineStage::Transport, err);

    auto delay = recovery.backoff.next();
    if (!delay) {
      emitEvent(PipelineEventType::RecoveryExhausted, PipelineStage::Transport, err);
      fault(PipelineStage::Transport, err);
      return false;
    }
    recovery.nextAttemptAtMs = nowMillis() + delay->count();
    return true;
  }

  // 降级路径：未到重连时点则丢弃本包
  if (nowMillis() < recovery.nextAttemptAtMs) return true;

  emitEvent(PipelineEventType::RecoveryAttempt, PipelineStage::Transport, recovery.lastError,
            recovery.backoff.attempt());
  auto rc = comps_.transport->reconnect();
  if (rc) {
    // 重连成功后先验证发送；成功才宣告恢复，并请求关键帧让解码端尽快恢复画面
    auto sr = comps_.transport->send(packet);
    if (sr) {
      log::info("transport reconnected after " + std::to_string(recovery.backoff.attempt()) + " attempt(s)");
      emitEvent(PipelineEventType::Recovered, PipelineStage::Transport, recovery.lastError,
                recovery.backoff.attempt());
      recovery.degraded = false;
      recovery.backoff.reset();
      if (comps_.encoder) comps_.encoder->requestKeyFrame();
      return true;
    }
    recovery.lastError = sr.error();
  } else {
    recovery.lastError = rc.error();
  }

  // 重连（或验证发送）失败：安排下一次尝试；预算耗尽 → Faulted
  auto delay = recovery.backoff.next();
  if (!delay) {
    log::error("transport recovery exhausted after " + std::to_string(recovery.backoff.attempt()) +
               " attempts");
    emitEvent(PipelineEventType::RecoveryExhausted, PipelineStage::Transport, recovery.lastError,
              recovery.backoff.attempt());
    fault(PipelineStage::Transport, recovery.lastError);
    return false;
  }
  recovery.nextAttemptAtMs = nowMillis() + delay->count();
  return true;
}

}  // namespace camera_toolkit
