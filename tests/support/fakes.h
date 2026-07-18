/**
 * @file fakes.h
 * @brief 测试替身：无需真实摄像头/FFmpeg/网络即可对流水线做单元测试
 *
 * 这些 fake 实现证明了新架构的核心可测试性收益——面向接口 + 依赖注入。
 */
#pragma once

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "camera_toolkit/domain/interfaces.h"

namespace camera_toolkit {
namespace test {

/**
 * @brief 可控时钟：nowMillis 由测试推进，使时间相关逻辑可确定性验证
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
 * 支持故障注入：failNextFrames 使接下来的 nextFrame 返回错误，
 * failResets 使接下来的 reset() 失败——用于验证 Pipeline 的恢复编排。
 */
class FakeSource : public IVideoSource {
 public:
  FakeSource(int width, int height, int frameCount, Duration frameInterval = Duration{0})
      : format_{PixelFormat::YUV420, width, height},
        frameBytes_(static_cast<size_t>(width) * height * 3 / 2),
        remaining_(frameCount),
        frameInterval_(frameInterval),
        pool_(FramePool::create(frameBytes_, 6)) {}

  Result<void> start() override { return ok(); }
  Result<void> stop() override { return ok(); }

  Result<FramePtr> nextFrame(Duration timeout) override {
    if (injectedErrors_.fetch_sub(1) > 0) {
      return makeError(injectedCode_, "injected source error");
    }
    if (remaining_.fetch_sub(1) <= 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));  // 避免 busy loop
      return makeError(ErrorCode::Timeout, "no more frames");
    }
    if (frameInterval_.count() > 0) std::this_thread::sleep_for(frameInterval_);
    FramePtr f = pool_->acquireFor(timeout);
    if (!f) return makeError(ErrorCode::OutOfBuffers, "pool exhausted");
    std::memset(f->data(), 0x80, frameBytes_);
    f->setSize(frameBytes_);
    f->setFormat(format_);
    f->setPts(pts_++);
    produced_.fetch_add(1);
    return f;
  }

  /** @brief 恢复契约：清除注入的采集故障；failResets 期间恢复本身也失败 */
  Result<void> reset() override {
    resets_.fetch_add(1);
    if (failResets_.fetch_sub(1) > 0) {
      return makeError(ErrorCode::DeviceNotFound, "injected reset failure");
    }
    injectedErrors_.store(0);
    return ok();
  }

  FrameFormat format() const override { return format_; }
  int produced() const { return produced_.load(); }
  int resets() const { return resets_.load(); }

  /** @brief 注入：接下来 n 次 nextFrame 返回 code */
  void failNextFrames(int n, ErrorCode code = ErrorCode::DeviceError) {
    injectedCode_ = code;
    injectedErrors_.store(n);
  }
  /** @brief 注入：接下来 n 次 reset 失败 */
  void failResets(int n) { failResets_.store(n); }

 private:
  FrameFormat format_;
  size_t frameBytes_;
  std::atomic<int> remaining_;
  Duration frameInterval_;
  std::atomic<int> produced_{0};
  std::atomic<int> resets_{0};
  std::atomic<int> injectedErrors_{0};
  std::atomic<int> failResets_{0};
  ErrorCode injectedCode_ = ErrorCode::DeviceError;
  int64_t pts_ = 0;
  std::shared_ptr<FramePool> pool_;
};

/**
 * @brief 假编码器：为每帧产出一个带起始码的伪 NAL，记录调用次数
 */
class FakeEncoder : public IVideoEncoder {
 public:
  Result<EncodedFrame> encode(const FrameView& input) override {
    count_.fetch_add(1);
    if (failEncodes_.fetch_sub(1) > 0) {
      return makeError(ErrorCode::EncodeFailed, "injected encode failure");
    }
    EncodedFrame f;
    f.data = {0x00, 0x00, 0x00, 0x01, 0x65, 0x11, 0x22, 0x33};  // FU 起始码 + NAL(type=5,IDR)
    f.type = NalType::I;
    f.pts = input.pts;
    return f;
  }
  Result<void> reconfigure(const EncoderParams&) override { return ok(); }
  void requestKeyFrame() override { keyFrameRequested_.fetch_add(1); }

  /** @brief 恢复契约：清除注入的编码故障 */
  Result<void> reset() override {
    resets_.fetch_add(1);
    failEncodes_.store(0);
    return ok();
  }

  int count() const { return count_.load(); }
  int keyFrameRequests() const { return keyFrameRequested_.load(); }
  int resets() const { return resets_.load(); }

  /** @brief 注入：接下来 n 次 encode 返回 EncodeFailed */
  void failNextEncodes(int n) { failEncodes_.store(n); }

 private:
  std::atomic<int> count_{0};
  std::atomic<int> keyFrameRequested_{0};
  std::atomic<int> resets_{0};
  std::atomic<int> failEncodes_{0};
};

/**
 * @brief 假传输：记录发送的每个包，断言输出内容
 */
class FakeTransport : public ITransport {
 public:
  Result<size_t> send(const Packet& packet) override {
    if (failSends_.fetch_sub(1) > 0) {
      connected_.store(false);
      return makeError(ErrorCode::SendFailed, "injected send failure");
    }
    std::lock_guard<std::mutex> lk(mutex_);
    sent_.push_back(packet.data);
    return packet.data.size();
  }
  ConnectionState state() const override {
    return connected_.load() ? ConnectionState::Connected : ConnectionState::Disconnected;
  }

  /** @brief 恢复契约：failReconnects 期间失败，之后恢复连接 */
  Result<void> reconnect() override {
    reconnects_.fetch_add(1);
    if (failReconnects_.fetch_sub(1) > 0) {
      return makeError(ErrorCode::ConnectionFailed, "injected reconnect failure");
    }
    connected_.store(true);
    return ok();
  }

  size_t packetCount() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return sent_.size();
  }
  std::vector<std::vector<uint8_t>> packets() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return sent_;
  }
  int reconnects() const { return reconnects_.load(); }

  /** @brief 注入：接下来 n 次 send 返回 SendFailed */
  void failNextSends(int n) { failSends_.store(n); }
  /** @brief 注入：接下来 n 次 reconnect 失败 */
  void failReconnects(int n) { failReconnects_.store(n); }

 private:
  mutable std::mutex mutex_;
  std::vector<std::vector<uint8_t>> sent_;
  std::atomic<bool> connected_{true};
  std::atomic<int> failSends_{0};
  std::atomic<int> failReconnects_{0};
  std::atomic<int> reconnects_{0};
};

}  // namespace test
}  // namespace camera_toolkit
