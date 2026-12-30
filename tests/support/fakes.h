/**
 * @file fakes.h
 * @brief 测试替身：无需真实摄像头/FFmpeg/网络即可验证流水线契约
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "camera_toolkit/domain/interfaces.h"

namespace camera_toolkit {
namespace test {

/**
 * @brief 可控时钟
 */
class FakeClock : public IClock {
 public:
  int64_t nowMillis() const override { return millis_.load(); }
  void set(int64_t ms) { millis_.store(ms); }
  void advance(int64_t ms) { millis_.fetch_add(ms); }

 private:
  std::atomic<int64_t> millis_{0};
};

/**
 * @brief 假视频源：产出固定数量的 YUV420 帧后持续返回 Timeout
 *
 * 支持：启动失败、帧错误注入、reset 失败、reset 后持续失败（A8）、取消唤醒。
 */
class FakeSource : public IVideoSource {
 public:
  FakeSource(int width, int height, int frameCount, Duration frameInterval = Duration{0})
      : format_{PixelFormat::YUV420, width, height},
        frameBytes_(bytesForFrame(format_)),
        remaining_(frameCount),
        frameInterval_(frameInterval),
        pool_(FramePool::create(frameBytes_, 6)) {}

  Result<void> start() override {
    starts_.fetch_add(1);
    if (blockInStart_) {
      blockedInStart_.store(true);
      std::unique_lock<std::mutex> lk(blockMutex_);
      blockCv_.wait(lk, [&] { return cancelled_.load(); });
      blockedInStart_.store(false);
      return ok();  // 取消后仍“完成”启动，交由启动门/回滚判定取消
    }
    if (failStarts_.fetch_sub(1) > 0) {
      return makeError(ErrorCode::DeviceNotFound, "injected start failure");
    }
    cancelled_.store(false);
    return ok();
  }

  Result<void> stop() override {
    stops_.fetch_add(1);
    return ok();
  }

  Result<FramePtr> nextFrame(Duration timeout) override {
    frameCalls_.fetch_add(1);
    if (blockInNextFrame_) {
      blockedInNextFrame_.store(true);
      std::unique_lock<std::mutex> lk(blockMutex_);
      blockCv_.wait(lk, [&] { return cancelled_.load(); });
      blockedInNextFrame_.store(false);
      return makeError(ErrorCode::Cancelled, "cancelled");
    }
    if (cancelled_.load()) {
      return makeError(ErrorCode::Cancelled, "cancelled");
    }
    if (persistentError_.has_value()) {
      return makeError(*persistentError_, "injected persistent source error");
    }
    if (injectedErrors_.fetch_sub(1) > 0) {
      return makeError(injectedCode_, "injected source error");
    }
    if (remaining_.fetch_sub(1) <= 0) {
      if (frameInterval_.count() > 0) {
        std::this_thread::sleep_for(std::min(frameInterval_, std::chrono::milliseconds(2)));
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
      return makeError(ErrorCode::Timeout, "no more frames");
    }
    if (frameInterval_.count() > 0) {
      // 分片睡眠便于取消及时生效
      auto remain = frameInterval_;
      while (remain.count() > 0 && !cancelled_.load()) {
        auto step = std::min(remain, Duration{2});
        std::this_thread::sleep_for(step);
        remain -= step;
      }
    }
    if (cancelled_.load()) {
      return makeError(ErrorCode::Cancelled, "cancelled");
    }
    FramePtr f = pool_->acquireFor(timeout);
    if (!f) return makeError(ErrorCode::OutOfBuffers, "pool exhausted");
    std::memset(f->data(), 0x80, frameBytes_);
    f->setFormat(format_);
    f->setSize(frameBytes_);
    f->setTime(MediaTime{pts_++, 1, 30});
    produced_.fetch_add(1);
    return f;
  }

  Result<void> reset(Deadline /*deadline*/) override {
    resets_.fetch_add(1);
    if (blockInReset_) {
      blockedInReset_.store(true);
      std::unique_lock<std::mutex> lk(blockMutex_);
      blockCv_.wait(lk, [&] { return cancelled_.load(); });
      blockedInReset_.store(false);
      return makeError(ErrorCode::DeviceNotFound, "reset aborted by cancel");
    }
    if (failResets_.fetch_sub(1) > 0) {
      return makeError(ErrorCode::DeviceNotFound, "injected reset failure");
    }
    injectedErrors_.store(0);
    cancelled_.store(false);
    const int refill = framesAfterReset_.exchange(0);
    if (refill > 0) remaining_.store(refill);
    return ok();
  }

  void cancel() noexcept override {
    cancelled_.store(true);
    blockCv_.notify_all();
  }

  FrameFormat format() const override { return format_; }

  int produced() const { return produced_.load(); }
  int frameCalls() const { return frameCalls_.load(); }
  bool isBlockedInNextFrame() const { return blockedInNextFrame_.load(); }
  bool isBlockedInReset() const { return blockedInReset_.load(); }
  bool isBlockedInStart() const { return blockedInStart_.load(); }
  int inFlightFrames() const { return static_cast<int>(pool_->count() - pool_->available()); }
  int resets() const { return resets_.load(); }
  int starts() const { return starts_.load(); }
  int stops() const { return stops_.load(); }

  void failStart(int n = 1) { failStarts_.store(n); }
  void failNextFrames(int n, ErrorCode code = ErrorCode::DeviceError) {
    persistentError_.reset();
    injectedCode_ = code;
    injectedErrors_.store(n);
  }
  void failResets(int n) { failResets_.store(n); }

  /** @brief A8：reset 成功但取帧持续失败（reset 不清除该注入） */
  void failPersistently(ErrorCode code = ErrorCode::DeviceError) { persistentError_ = code; }
  void clearPersistentError() { persistentError_.reset(); }

  /** @brief 恢复阶段（下一次 reset 成功后）重新产出指定数量帧，用于验证失帧升级后的恢复交付 */
  void produceFramesAfterReset(int n) { framesAfterReset_.store(n); }

  /** @brief 让 nextFrame 阻塞直到 cancel()（A7/A9 取消测试） */
  void blockInNextFrame(bool block) { blockInNextFrame_ = block; }

  /** @brief 让 reset 阻塞直到 cancel()，随后返回失败（取消边角测试） */
  void blockInReset(bool block) { blockInReset_ = block; }

  /** @brief 让 start 阻塞直到 cancel()（并发 stop/start 生命周期测试） */
  void blockInStart(bool block) { blockInStart_ = block; }

 private:
  FrameFormat format_;
  std::size_t frameBytes_;
  std::atomic<int> remaining_;
  Duration frameInterval_;
  std::atomic<int> produced_{0};
  std::atomic<int> resets_{0};
  std::atomic<int> starts_{0};
  std::atomic<int> stops_{0};
  std::atomic<int> failStarts_{0};
  std::atomic<int> frameCalls_{0};
  std::atomic<bool> blockedInNextFrame_{false};
  std::atomic<bool> blockedInReset_{false};
  std::atomic<bool> blockedInStart_{false};
  std::atomic<int> injectedErrors_{0};
  std::atomic<int> failResets_{0};
  std::atomic<int> framesAfterReset_{0};
  ErrorCode injectedCode_ = ErrorCode::DeviceError;
  std::optional<ErrorCode> persistentError_;
  std::atomic<bool> cancelled_{false};
  bool blockInNextFrame_ = false;
  bool blockInReset_ = false;
  bool blockInStart_ = false;
  std::mutex blockMutex_;
  std::condition_variable blockCv_;
  int64_t pts_ = 0;
  std::shared_ptr<FramePool> pool_;
};

/**
 * @brief 假转换器：模拟缩放/格式转换，输出新尺寸与平面布局
 */
class FakeConverter : public IFrameConverter {
 public:
  FakeConverter(FrameFormat outputFormat, std::shared_ptr<FramePool> pool)
      : format_(outputFormat), pool_(std::move(pool)) {}

  Result<FramePtr> convert(const VideoFrameView& input) override {
    converted_.fetch_add(1);
    FramePtr out = pool_->tryAcquire();
    if (!out) return makeError(ErrorCode::OutOfBuffers, "converter pool empty");
    out->setFormat(format_);
    const std::size_t bytes = bytesForFrame(format_);
    out->setSize(bytes);
    if (bytes > 0) std::memset(out->data(), 0x40, bytes);
    out->setTime(input.time);
    out->setCaptureSequence(input.captureSequence);
    return out;
  }

  FrameFormat outputFormat() const override { return format_; }
  int converted() const { return converted_.load(); }

 private:
  FrameFormat format_;
  std::shared_ptr<FramePool> pool_;
  std::atomic<int> converted_{0};
};

/**
 * @brief 假编码器：支持延迟输出、一次多输出、排空、关键帧请求与恢复同步验证
 */
class FakeEncoder : public IVideoEncoder {
 public:
  Result<void> encode(const VideoFrameView& frame, const EmitAu& emit) override {
    encodeCount_.fetch_add(1);
    if (failEncodes_.fetch_sub(1) > 0) {
      return makeError(ErrorCode::EncodeFailed, "injected encode failure");
    }
    if (persistentEncodeError_) {
      return makeError(ErrorCode::EncodeFailed, "injected persistent encode failure");
    }
    if (drained_) {
      return makeError(ErrorCode::InvalidState, "encoder drained; reset required");
    }

    bool idr = false;
    if (needIdr_.exchange(false)) {
      idr = true;
    } else if (keyFrameRequested_.exchange(false) && !ignoreKeyFrame_.load()) {
      idr = true;
    } else if (encodeCount_.load() == 1) {
      idr = true;
    }
    pending_.push_back(Pending{frame.time, frame.captureSequence, idr});

    // 延迟 delayFrames_ 帧：仅当缓冲中超过延迟窗口时输出队首
    while (pending_.size() > static_cast<std::size_t>(delayFrames_)) {
      auto pr = emitOne(emit);
      if (!pr) return pr.error();
    }
    return ok();
  }

  Result<void> drain(const EmitAu& emit) override {
    drainCalls_.fetch_add(1);
    if (failDrain_) return makeError(ErrorCode::EncodeFailed, "injected drain failure");
    drained_ = true;
    // 一次排空调用可连续输出多个 AU
    while (!pending_.empty()) {
      auto pr = emitOne(emit);
      if (!pr) return pr.error();
    }
    return ok();
  }

  Result<void> reset() override {
    resets_.fetch_add(1);
    if (failResets_.fetch_sub(1) > 0) {
      return makeError(ErrorCode::EncodeFailed, "injected encoder reset failure");
    }
    pending_.clear();
    drained_ = false;
    needIdr_.store(true);
    keyFrameRequested_.store(false);
    failEncodes_.store(0);
    return ok();
  }

  void requestKeyFrame() noexcept override {
    keyFrameRequests_.fetch_add(1);
    keyFrameRequested_.store(true);
  }

  int count() const { return encodeCount_.load(); }
  int keyFrameRequests() const { return keyFrameRequests_.load(); }
  int resets() const { return resets_.load(); }
  int emitted() const { return emitted_.load(); }
  int drainCalls() const { return drainCalls_.load(); }
  bool drained() const { return drained_; }

  void setDelayFrames(int n) { delayFrames_ = n; }
  void failNextEncodes(int n) { failEncodes_.store(n); }
  void failResets(int n) { failResets_.store(n); }
  void failPersistentlyEncode(bool on) { persistentEncodeError_ = on; }
  void failDrain(bool on) { failDrain_ = on; }
  /** @brief 忽略关键帧请求（模拟无法按请求产出 IDR 的后端） */
  void setIgnoreKeyFrame(bool on) { ignoreKeyFrame_.store(on); }
  /** @brief 在 AU 末尾追加填充字节（用于验证单 AU 大小上限） */
  void setPaddingBytes(std::size_t n) { paddingBytes_.store(n); }

 private:
  struct Pending {
    MediaTime time;
    std::uint64_t seq = 0;
    bool idr = false;
  };

  Result<void> emitOne(const EmitAu& emit) {
    Pending p = pending_.front();
    pending_.pop_front();
    AccessUnit au;
    au.time = p.time;
    au.captureSequence = p.seq;
    au.idr = p.idr;
    au.selfContained = p.idr;
    auto appendNal = [&](uint8_t header, uint8_t fill, std::size_t payload) {
      au.annexB.push_back(0);
      au.annexB.push_back(0);
      au.annexB.push_back(0);
      au.annexB.push_back(1);
      au.annexB.push_back(header);
      au.annexB.push_back(fill);
      for (std::size_t i = 0; i < payload; ++i) au.annexB.push_back(fill);
      // 末尾附带采集序号，便于测试识别某个 AU 的字节内容
      au.annexB.push_back(static_cast<uint8_t>(p.seq & 0xFF));
    };
    if (p.idr) {
      appendNal(0x67, 0x42, 4);  // SPS
      appendNal(0x68, 0xCE, 2);  // PPS
      appendNal(0x65, 0x88, 12); // IDR
    } else {
      appendNal(0x41, 0x9A, 12); // 非 IDR 图像
    }
    const std::size_t pad = paddingBytes_.load();
    if (pad > 0) au.annexB.resize(au.annexB.size() + pad, 0xFF);
    emitted_.fetch_add(1);
    return emit(std::move(au));
  }

  std::atomic<int> encodeCount_{0};
  std::atomic<int> keyFrameRequests_{0};
  std::atomic<int> resets_{0};
  std::atomic<int> emitted_{0};
  std::atomic<int> drainCalls_{0};
  std::atomic<int> failEncodes_{0};
  std::atomic<int> failResets_{0};
  std::atomic<bool> keyFrameRequested_{false};
  std::atomic<bool> ignoreKeyFrame_{false};
  std::atomic<std::size_t> paddingBytes_{0};
  std::atomic<bool> needIdr_{true};
  std::deque<Pending> pending_;
  int delayFrames_ = 0;
  bool drained_ = false;
  bool failDrain_ = false;
  bool persistentEncodeError_ = false;
  friend class FakeEncoderAccess;
};

/**
 * @brief 假传输：记录发送的每个包，支持发送/重连失败注入与阻塞取消
 */
class FakeTransport : public ITransport {
 public:
  Result<void> send(const Packet& packet, Deadline /*end*/) override {
    const int call = sendCalls_.fetch_add(1) + 1;
    if (blockSend_) {
      blockedSends_.fetch_add(1);
      std::unique_lock<std::mutex> lk(cancelMutex_);
      cancelCv_.wait(lk, [&] { return cancelled_.load(); });
      blockedSends_.fetch_sub(1);
      return makeError(ErrorCode::Cancelled, "cancelled while sending");
    }
    cancelsChecked_.fetch_add(1);
    if (cancelled_.load()) return makeError(ErrorCode::Cancelled, "cancelled");
    const int failAt = failOnCall_.load();
    if (failAt == call) {
      failOnCall_.store(-1);
      connected_.store(false);
      return makeError(ErrorCode::SendFailed, "injected send failure at call");
    }
    if (failSends_.fetch_sub(1) > 0) {
      connected_.store(false);
      return makeError(ErrorCode::SendFailed, "injected send failure");
    }
    std::lock_guard<std::mutex> lk(mutex_);
    sent_.push_back(packet.data);
    sentMarkers_.push_back(packet.marker);
    return ok();
  }

  Result<void> reconnect(Deadline /*end*/) override {
    reconnects_.fetch_add(1);
    if (failReconnects_.fetch_sub(1) > 0) {
      return makeError(ErrorCode::ConnectionFailed, "injected reconnect failure");
    }
    connected_.store(true);
    return ok();
  }

  void cancel() noexcept override {
    cancelled_.store(true);
    cancelCv_.notify_all();
  }

  ConnectionState state() const override {
    return connected_.load() ? ConnectionState::Connected : ConnectionState::Disconnected;
  }

  std::size_t packetCount() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return sent_.size();
  }
  std::vector<std::vector<uint8_t>> packets() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return sent_;
  }
  std::vector<bool> markers() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return sentMarkers_;
  }
  int reconnects() const { return reconnects_.load(); }
  int sendCalls() const { return sendCalls_.load(); }
  bool isBlockedInSend() const { return blockedSends_.load() > 0; }

  void failNextSends(int n) { failSends_.store(n); }
  /** @brief 第 oneBasedCall 次 send 调用失败一次（1 基） */
  void failOnSendCall(int oneBasedCall) { failOnCall_.store(oneBasedCall); }
  void failReconnects(int n) { failReconnects_.store(n); }
  void setBlockSend(bool on) { blockSend_ = on; }
  void resetCancel() {
    cancelled_.store(false);
  }

 private:
  mutable std::mutex mutex_;
  std::vector<std::vector<uint8_t>> sent_;
  std::vector<bool> sentMarkers_;
  std::atomic<bool> connected_{true};
  std::atomic<bool> cancelled_{false};
  std::atomic<bool> blockSend_{false};
  std::atomic<int> failSends_{0};
  std::atomic<int> failOnCall_{-1};
  std::atomic<int> sendCalls_{0};
  std::atomic<int> blockedSends_{0};
  std::atomic<int> failReconnects_{0};
  std::atomic<int> reconnects_{0};
  std::atomic<int> cancelsChecked_{0};
  std::mutex cancelMutex_;
  std::condition_variable cancelCv_;
};

}  // namespace test
}  // namespace camera_toolkit
