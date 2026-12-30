/**
 * @file test_pipeline.cpp
 * @brief Pipeline 集成测试（全 fake 注入）——验证新架构的可测试性
 *
 * 无需真实摄像头 / FFmpeg / 网络，纯依赖注入即可端到端验证编排逻辑。
 */
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <string>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

#include "camera_toolkit/application/pipeline.h"
#include "camera_toolkit/infra/file_sink.h"
#include "camera_toolkit/infra/rtp_packetizer.h"
#include "application/stream_output.h"
#include "support/fakes.h"

using namespace camera_toolkit;

namespace camera_toolkit {
namespace detail {
/** @brief 测试访问点：注入线程创建失败 / 检查活跃线程（非公开 API） */
class PipelineTestAccess {
 public:
  static void setThreadLauncher(Pipeline& p, std::function<StoppableThread(std::function<void(const StopToken&)>)> launcher) {
    p.threadLauncher_ = std::move(launcher);
  }
  static bool hasActiveThreads(const Pipeline& p) {
    return p.captureThread_.joinable() || p.processThread_.joinable() || p.outputThread_.joinable();
  }
};
}  // namespace detail
}  // namespace camera_toolkit

namespace {

template <class Pred>
bool waitFor(Pred pred, int maxMillis = 2000) {
  for (int i = 0; i < maxMillis / 10; ++i) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return pred();
}

/** @brief 线程安全的事件收集器（onEvent 在工作线程上被调用） */
class EventRecorder {
 public:
  void record(const PipelineEvent& e) {
    std::lock_guard<std::mutex> lk(mutex_);
    events_.push_back(e);
  }
  PipelineEventCallback callback() {
    return [this](const PipelineEvent& e) { record(e); };
  }
  std::vector<PipelineEvent> events() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return events_;
  }
  bool contains(PipelineEventType type, PipelineStage stage) const {
    std::lock_guard<std::mutex> lk(mutex_);
    for (const auto& e : events_) {
      if (e.type == type && e.stage == stage) return true;
    }
    return false;
  }
  int count(PipelineEventType type) const {
    std::lock_guard<std::mutex> lk(mutex_);
    int n = 0;
    for (const auto& e : events_) {
      if (e.type == type) ++n;
    }
    return n;
  }
  std::optional<PipelineEvent> first(PipelineEventType type) const {
    std::lock_guard<std::mutex> lk(mutex_);
    for (const auto& e : events_) {
      if (e.type == type) return e;
    }
    return std::nullopt;
  }

 private:
  mutable std::mutex mutex_;
  std::vector<PipelineEvent> events_;
};

/** @brief 快速退避策略（测试用：毫秒级等待） */
RetryPolicy fastRetry(int maxAttempts) {
  return RetryPolicy{maxAttempts, std::chrono::milliseconds(5), std::chrono::milliseconds(20), 2.0};
}

/** @brief 记录写入次数/字节与 finish 顺序的 sink */
class RecordingSink : public IByteSink {
 public:
  Result<void> write(const uint8_t* data, size_t size) override {
    std::lock_guard<std::mutex> lk(mutex_);
    if (finished_) wroteAfterFinish_ = true;
    writes_.emplace_back(data, data + size);
    bytes_ += size;
    return ok();
  }
  Result<void> finish() override {
    std::lock_guard<std::mutex> lk(mutex_);
    ++finishCount_;
    finished_ = true;
    return ok();
  }
  size_t writeCount() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return writes_.size();
  }
  size_t bytes() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return bytes_;
  }
  int finishCount() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return finishCount_;
  }
  bool wroteAfterFinish() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return wroteAfterFinish_;
  }
  std::vector<std::vector<uint8_t>> writes() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return writes_;
  }

 private:
  mutable std::mutex mutex_;
  std::vector<std::vector<uint8_t>> writes_;
  size_t bytes_ = 0;
  int finishCount_ = 0;
  bool finished_ = false;
  bool wroteAfterFinish_ = false;
};

/** @brief 写操作阻塞直到 open() 的 sink（用于填满队列/帧池） */
class GateSink : public IByteSink {
 public:
  Result<void> write(const uint8_t*, size_t size) override {
    {
      std::unique_lock<std::mutex> lk(mutex_);
      ++startedWrites_;
      cv_.wait(lk, [&] { return open_; });
      ++writeCalls_;
      bytes_ += size;
    }
    return ok();
  }
  Result<void> finish() override {
    std::lock_guard<std::mutex> lk(mutex_);
    ++finishCalls_;
    return ok();
  }
  void open() {
    {
      std::lock_guard<std::mutex> lk(mutex_);
      open_ = true;
    }
    cv_.notify_all();
  }
  size_t writeCalls() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return writeCalls_;
  }
  size_t startedWrites() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return startedWrites_;
  }
  size_t bytes() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return bytes_;
  }
  int finishCalls() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return finishCalls_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  bool open_ = false;
  size_t startedWrites_ = 0;
  size_t writeCalls_ = 0;
  size_t bytes_ = 0;
  int finishCalls_ = 0;
};

/** @brief 可控写入/收尾失败的 sink */
class FailingSink : public IByteSink {
 public:
  explicit FailingSink(int failWriteFromCall = 0, bool failFinish = false)
      : failWriteFromCall_(failWriteFromCall), failFinish_(failFinish) {}

  Result<void> write(const uint8_t*, size_t) override {
    std::lock_guard<std::mutex> lk(mutex_);
    ++writeCalls_;
    if (failWriteFromCall_ > 0 && writeCalls_ >= failWriteFromCall_) {
      return makeError(ErrorCode::WriteFailed, "injected write failure");
    }
    return ok();
  }
  Result<void> finish() override {
    std::lock_guard<std::mutex> lk(mutex_);
    ++finishCalls_;
    if (failFinish_) return makeError(ErrorCode::WriteFailed, "injected finish failure");
    return ok();
  }
  int writeCalls() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return writeCalls_;
  }
  int finishCalls() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return finishCalls_;
  }

 private:
  mutable std::mutex mutex_;
  int failWriteFromCall_ = 0;
  bool failFinish_ = false;
  int writeCalls_ = 0;
  int finishCalls_ = 0;
};

}  // namespace

TEST(PipelineTest, EncodesAndTransmitsEveryFrame) {
  auto source = std::make_unique<test::FakeSource>(640, 480, 5);
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto transport = std::make_unique<test::FakeTransport>();
  auto* srcPtr = source.get();
  auto* encPtr = encoder.get();
  auto* txPtr = transport.get();

  PipelineComponents comps;
  comps.clock = std::make_shared<test::FakeClock>();
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.transport = std::move(transport);  // 无 packetizer：每个编码帧包成一个包发送
  comps.sink = std::make_shared<NullSink>();

  PipelineConfig cfg;
  cfg.frameTimeout = Duration{50};
  cfg.rawQueueDepth = 8;
  cfg.rawPolicy = OverflowPolicy::Block;  // 测试确定性：不丢帧
  cfg.encodedPolicy = OverflowPolicy::Block;

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());

  EXPECT_TRUE(waitFor([&] { return txPtr->packetCount() >= 5; }));
  pipeline.stop();

  EXPECT_EQ(srcPtr->produced(), 5);
  EXPECT_EQ(encPtr->count(), 5);
  EXPECT_EQ(txPtr->packetCount(), 5u);
  EXPECT_NE(pipeline.state(), PipelineState::Faulted);
}

TEST(PipelineTest, StopsCleanlyWhenNoFrames) {
  auto source = std::make_unique<test::FakeSource>(640, 480, 0);  // 立即 Timeout
  auto* srcPtr = source.get();
  PipelineComponents comps;
  comps.clock = std::make_shared<test::FakeClock>();
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();

  Pipeline pipeline(std::move(comps), PipelineConfig{});
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return srcPtr->frameCalls() >= 2; }));
  // 默认失帧阈值禁用：偶发/持续超时仅累计计数并继续等待，不升级为源故障
  EXPECT_EQ(pipeline.state(), PipelineState::Running);
  EXPECT_GT(pipeline.stats().captureTimeouts, 0u);
  pipeline.stop();

  EXPECT_EQ(pipeline.state(), PipelineState::Stopped);
}

TEST(PipelineTest, StartFailsWithoutSource) {
  PipelineComponents comps;
  comps.clock = std::make_shared<test::FakeClock>();
  comps.sink = std::make_shared<NullSink>();
  Pipeline pipeline(std::move(comps), PipelineConfig{});
  auto r = pipeline.start();
  EXPECT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, ErrorCode::InvalidState);
}

// ---------------------------------------------------------------------------
// 错误恢复
// ---------------------------------------------------------------------------

TEST(PipelineRecoveryTest, SourceRecoversFromDeviceError) {
  auto source = std::make_unique<test::FakeSource>(640, 480, 5);
  auto transport = std::make_unique<test::FakeTransport>();
  auto* srcPtr = source.get();
  auto* txPtr = transport.get();
  source->failNextFrames(1, ErrorCode::DeviceError);  // 首次采集即设备错误

  EventRecorder recorder;
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.transport = std::move(transport);
  comps.sink = std::make_shared<NullSink>();

  PipelineConfig cfg;
  cfg.frameTimeout = Duration{50};
  cfg.rawPolicy = OverflowPolicy::Block;
  cfg.sourceRetry = fastRetry(5);
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());

  EXPECT_TRUE(waitFor([&] { return txPtr->packetCount() >= 5; }));
  pipeline.stop();

  EXPECT_EQ(srcPtr->resets(), 1);
  EXPECT_EQ(srcPtr->produced(), 5);
  EXPECT_NE(pipeline.state(), PipelineState::Faulted);
  EXPECT_TRUE(recorder.contains(PipelineEventType::StageError, PipelineStage::Source));
  EXPECT_TRUE(recorder.contains(PipelineEventType::Recovered, PipelineStage::Source));
}

TEST(PipelineRecoveryTest, SourceRecoveryRetriesWithBackoff) {
  auto source = std::make_unique<test::FakeSource>(640, 480, 3);
  auto* srcPtr = source.get();
  source->failNextFrames(1, ErrorCode::DeviceError);
  source->failResets(2);  // 前两次重开设备也失败（如 USB 尚未回插）

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();

  PipelineConfig cfg;
  cfg.frameTimeout = Duration{50};
  cfg.sourceRetry = fastRetry(5);

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());

  EXPECT_TRUE(waitFor([&] { return srcPtr->produced() >= 3; }));
  pipeline.stop();

  EXPECT_EQ(srcPtr->resets(), 3);  // 2 次失败 + 1 次成功
  EXPECT_NE(pipeline.state(), PipelineState::Faulted);
}

TEST(PipelineRecoveryTest, FaultsWhenSourceRecoveryExhausted) {
  auto source = std::make_unique<test::FakeSource>(640, 480, 3);
  source->failNextFrames(1, ErrorCode::DeviceError);
  source->failResets(100);  // 恢复永远失败

  EventRecorder recorder;
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();

  PipelineConfig cfg;
  cfg.frameTimeout = Duration{50};
  cfg.sourceRetry = fastRetry(2);  // 预算 2 次
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());

  EXPECT_TRUE(waitFor([&] { return pipeline.state() == PipelineState::Faulted; }));
  pipeline.stop();

  EXPECT_EQ(pipeline.state(), PipelineState::Faulted);
  EXPECT_TRUE(recorder.contains(PipelineEventType::RecoveryExhausted, PipelineStage::Source));
  EXPECT_TRUE(recorder.contains(PipelineEventType::Faulted, PipelineStage::Source));
}

TEST(PipelineRecoveryTest, EncoderResetsAndRequestsKeyframe) {
  auto source = std::make_unique<test::FakeSource>(640, 480, 6);
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto transport = std::make_unique<test::FakeTransport>();
  auto* encPtr = encoder.get();
  auto* txPtr = transport.get();
  encoder->failNextEncodes(1);  // 首帧编码失败，触发重建

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.transport = std::move(transport);
  comps.sink = std::make_shared<NullSink>();

  PipelineConfig cfg;
  cfg.frameTimeout = Duration{50};
  cfg.rawPolicy = OverflowPolicy::Block;
  cfg.encoderRetry = fastRetry(3);

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());

  // 首帧被丢弃，其余 5 帧应全部送达
  EXPECT_TRUE(waitFor([&] { return txPtr->packetCount() >= 5; }));
  pipeline.stop();

  EXPECT_EQ(encPtr->resets(), 1);
  EXPECT_GE(encPtr->keyFrameRequests(), 1);  // 恢复后请求关键帧
  EXPECT_NE(pipeline.state(), PipelineState::Faulted);
}

TEST(PipelineRecoveryTest, TransportReconnectsAndRequestsKeyframe) {
  // 持续产帧（1ms 间隔），保证降级窗口之后仍有包到达以触发重连
  auto source = std::make_unique<test::FakeSource>(640, 480, 500, Duration{1});
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto transport = std::make_unique<test::FakeTransport>();
  auto* encPtr = encoder.get();
  auto* txPtr = transport.get();
  transport->failNextSends(1);  // 首包发送失败 → 降级

  EventRecorder recorder;
  PipelineComponents comps;
  // 注意：不注入 FakeClock —— 传输重连的退避节奏依赖时钟推进
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.transport = std::move(transport);
  comps.sink = std::make_shared<NullSink>();

  PipelineConfig cfg;
  cfg.frameTimeout = Duration{50};
  cfg.transportRetry = fastRetry(-1);  // 无限重试
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());

  EXPECT_TRUE(waitFor([&] { return txPtr->reconnects() >= 1 && txPtr->packetCount() >= 1; }));
  pipeline.stop();

  EXPECT_GE(txPtr->reconnects(), 1);
  EXPECT_GE(encPtr->keyFrameRequests(), 1);  // 重连成功后请求关键帧
  EXPECT_NE(pipeline.state(), PipelineState::Faulted);
  EXPECT_TRUE(recorder.contains(PipelineEventType::Recovered, PipelineStage::Transport));
}

TEST(PipelineRecoveryTest, FaultsWhenTransportRecoveryExhausted) {
  auto source = std::make_unique<test::FakeSource>(640, 480, 500, Duration{1});
  auto transport = std::make_unique<test::FakeTransport>();
  transport->failNextSends(1);
  transport->failReconnects(100);  // 重连永远失败

  EventRecorder recorder;
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.transport = std::move(transport);
  comps.sink = std::make_shared<NullSink>();

  PipelineConfig cfg;
  cfg.frameTimeout = Duration{50};
  cfg.transportRetry = fastRetry(2);  // 预算 2 次
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());

  EXPECT_TRUE(waitFor([&] { return pipeline.state() == PipelineState::Faulted; }));
  pipeline.stop();

  EXPECT_EQ(pipeline.state(), PipelineState::Faulted);
  EXPECT_TRUE(recorder.contains(PipelineEventType::RecoveryExhausted, PipelineStage::Transport));
}


// ---------------------------------------------------------------------------
// A6：启动回滚、首帧故障与幂等清理
// ---------------------------------------------------------------------------

TEST(PipelineStartupTest, SourceStartFailureRollsBackWithoutThreads) {
  auto source = std::make_unique<test::FakeSource>(640, 480, 1);
  auto* srcPtr = source.get();
  source->failStart(1);

  EventRecorder recorder;
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  auto r = pipeline.start();
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, ErrorCode::DeviceNotFound);

  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
  EXPECT_EQ(srcPtr->starts(), 1);
  EXPECT_EQ(srcPtr->stops(), 0);  // 未成功启动的源不应被 stop
  EXPECT_EQ(pipeline.state(), PipelineState::Faulted);
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 1);

  pipeline.stop();
  pipeline.stop();
  EXPECT_EQ(srcPtr->stops(), 0);
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}

TEST(PipelineStartupTest, SecondThreadCreationFailureRollsBackCreatedThreads) {
  auto source = std::make_unique<test::FakeSource>(640, 480, 1);
  auto* srcPtr = source.get();

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();
  Pipeline pipeline(std::move(comps), PipelineConfig{});

  int launches = 0;
  detail::PipelineTestAccess::setThreadLauncher(
      pipeline, [&launches](std::function<void(const StopToken&)> body) -> StoppableThread {
        ++launches;
        if (launches == 2) throw std::runtime_error("injected thread creation failure");
        return StoppableThread(std::move(body));
      });

  auto r = pipeline.start();
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, ErrorCode::Unknown);
  EXPECT_NE(r.error().detail.find("thread"), std::string::npos);
  EXPECT_EQ(launches, 2);

  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
  EXPECT_EQ(srcPtr->starts(), 1);
  EXPECT_EQ(srcPtr->stops(), 1);  // 已启动的源只停止一次

  pipeline.stop();
  pipeline.stop();
  EXPECT_EQ(srcPtr->stops(), 1);
  EXPECT_EQ(pipeline.state(), PipelineState::Faulted);
}

TEST(PipelineStartupTest, ImmediateFatalFirstFrameReportsSingleFaultAndCleansUp) {
  auto source = std::make_unique<test::FakeSource>(640, 480, 5);
  auto* srcPtr = source.get();
  source->failNextFrames(1, ErrorCode::InvalidArgument);  // 首帧立即 Fatal

  EventRecorder recorder;
  PipelineComponents comps;
  source->failStart(0);
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  auto r = pipeline.start();
  ASSERT_TRUE(r.has_value());

  EXPECT_TRUE(waitFor([&] { return pipeline.state() == PipelineState::Faulted; }));
  EXPECT_FALSE(pipeline.cleanupCompleted());  // Faulted 仅确立根因，回收需 stop()
  pipeline.stop();
  pipeline.stop();

  EXPECT_EQ(pipeline.state(), PipelineState::Faulted);
  EXPECT_TRUE(pipeline.cleanupCompleted());
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 1);
  auto faultEvent = recorder.first(PipelineEventType::Faulted);
  ASSERT_TRUE(faultEvent.has_value());
  EXPECT_EQ(faultEvent->stage, PipelineStage::Source);
  EXPECT_EQ(faultEvent->error.code, ErrorCode::InvalidArgument);
  EXPECT_EQ(srcPtr->stops(), 1);
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}

TEST(PipelineStartupTest, RepeatedStopAfterNormalRunIsIdempotent) {
  auto source = std::make_unique<test::FakeSource>(640, 480, 2);
  auto* srcPtr = source.get();
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{10};
  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  EXPECT_FALSE(pipeline.cleanupCompleted());
  EXPECT_TRUE(waitFor([&] { return srcPtr->produced() >= 2; }));
  pipeline.stop();
  pipeline.stop();
  pipeline.stop();
  EXPECT_EQ(srcPtr->starts(), 1);
  EXPECT_EQ(srcPtr->stops(), 1);
  EXPECT_EQ(pipeline.state(), PipelineState::Stopped);
  EXPECT_TRUE(pipeline.cleanupCompleted());
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}

TEST(PipelineStartupTest, ConcurrentStopDuringSourceStartCancelsAndWaitsForCleanup) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 10);
  auto* srcPtr = source.get();
  srcPtr->blockInStart(true);  // start 阻塞在设备启动，直到 stop 发出取消
  EventRecorder recorder;

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);

  Result<void> startResult = ok();
  std::thread starter([&] { startResult = pipeline.start(); });
  ASSERT_TRUE(waitFor([&] { return srcPtr->isBlockedInStart(); }));

  // start 的阻塞阶段不持生命周期锁：并发 stop 发起取消并等待 start 收敛后完成回收
  std::atomic<bool> stopOk{false};
  std::thread stopper([&] {
    auto sr = pipeline.stop(StopMode::Abort, Duration{0});
    stopOk.store(sr.has_value());
  });
  starter.join();
  stopper.join();

  EXPECT_TRUE(stopOk.load());
  ASSERT_FALSE(startResult.has_value());
  EXPECT_EQ(startResult.error().code, ErrorCode::Cancelled);
  EXPECT_EQ(pipeline.state(), PipelineState::Stopped);
  EXPECT_TRUE(pipeline.cleanupCompleted());
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 0);
  EXPECT_EQ(srcPtr->starts(), 1);
  EXPECT_EQ(srcPtr->stops(), 1);  // 启动成功的源只停止一次
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}


// ---------------------------------------------------------------------------
// 第二阶段：排空、直通输出、取消、恢复判据与收尾错误
// ---------------------------------------------------------------------------

TEST(PipelineDrainTest, EncoderDrainDeliversTailFramesBeforeSinkFinish) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 5);
  auto encoder = std::make_unique<test::FakeEncoder>();
  encoder->setDelayFrames(2);
  auto sink = std::make_shared<RecordingSink>();
  auto* encPtr = encoder.get();
  auto* sinkPtr = sink.get();

  PipelineComponents comps;
  comps.clock = std::make_shared<test::FakeClock>();
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.sink = sink;

  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.rawPolicy = OverflowPolicy::Block;
  cfg.encodedPolicy = OverflowPolicy::Block;

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return encPtr->count() >= 5 && sinkPtr->writeCount() >= 3; }));
  EXPECT_EQ(sinkPtr->writeCount(), 3u);  // 2 帧仍在编码器内部延迟

  auto sr = pipeline.stop(StopMode::Drain, Duration{1000});
  ASSERT_TRUE(sr.has_value()) << (sr ? std::string() : sr.error().message());
  EXPECT_EQ(pipeline.state(), PipelineState::Stopped);
  EXPECT_EQ(encPtr->drainCalls(), 1);
  EXPECT_EQ(sinkPtr->writeCount(), 5u);
  EXPECT_EQ(sinkPtr->finishCount(), 1);
  EXPECT_FALSE(sinkPtr->wroteAfterFinish());
  for (const auto& w : sinkPtr->writes()) {
    EXPECT_FALSE(w.empty());
  }
  EXPECT_EQ(pipeline.stats().encoded, 5u);
}

TEST(PipelineDirectOutputTest, DirectFramesStayBoundedAndReturnToPool) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 500);
  auto* srcPtr = source.get();
  auto sink = std::make_shared<GateSink>();
  auto* sinkPtr = sink.get();

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.sink = sink;

  PipelineConfig cfg;
  cfg.frameTimeout = Duration{10};
  cfg.rawQueueDepth = 2;
  cfg.encodedQueueDepth = 2;
  cfg.rawPolicy = OverflowPolicy::DropOldest;
  cfg.encodedPolicy = OverflowPolicy::Block;

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] {
    const auto st = pipeline.stats();
    return st.outputDepth == 2 && srcPtr->inFlightFrames() == 6;
  }));
  // FakeSource 帧池共 6 槽：输出线程 1 + 输出队列 2 + 处理线程 1 + 原始队列 2
  // 在途帧达到池上限后，源无法再取得新帧（acquire 超时），内存保持有界
  EXPECT_EQ(srcPtr->inFlightFrames(), 6);
  EXPECT_GE(srcPtr->produced(), 6);
  EXPECT_LE(pipeline.stats().rawDepth, 2u);
  const int producedAtSaturation = srcPtr->produced();
  // 饱和后观察窗口内不应再产出新帧（以等待谓词形式，避免固定 sleep 制造时序）
  EXPECT_FALSE(waitFor([&] { return srcPtr->produced() > producedAtSaturation; }, 80));
  EXPECT_EQ(srcPtr->produced(), producedAtSaturation);
  EXPECT_EQ(srcPtr->inFlightFrames(), 6);

  sinkPtr->open();
  auto sr = pipeline.stop(StopMode::Drain, Duration{2000});
  ASSERT_TRUE(sr.has_value()) << (sr ? std::string() : sr.error().message());
  EXPECT_EQ(pipeline.state(), PipelineState::Stopped);
  EXPECT_EQ(srcPtr->inFlightFrames(), 0);  // 最终引用全部释放后归还帧池
  EXPECT_EQ(sinkPtr->finishCalls(), 1);
}

TEST(PipelineStatsTest, NoDropCountsMatchActualOutput) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 5);
  auto* srcPtr = source.get();
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto sink = std::make_shared<RecordingSink>();
  auto* sinkPtr = sink.get();

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.sink = sink;
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.rawPolicy = OverflowPolicy::Block;
  cfg.encodedPolicy = OverflowPolicy::Block;

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return sinkPtr->writeCount() >= 5; }));
  auto sr = pipeline.stop(StopMode::Drain, Duration{1000});
  ASSERT_TRUE(sr.has_value()) << (sr ? std::string() : sr.error().message());

  const auto st = pipeline.stats();
  EXPECT_EQ(st.captured, 5u);
  EXPECT_EQ(st.droppedRaw, 0u);
  EXPECT_EQ(st.encoded, 5u);
  EXPECT_EQ(st.droppedAu, 0u);
  EXPECT_EQ(st.sentPackets, sinkPtr->writeCount());
  EXPECT_EQ(st.sentPackets, 5u);
  EXPECT_EQ(st.sentBytes, sinkPtr->bytes());
  EXPECT_EQ(st.sourceRecoveries, 0u);
  EXPECT_EQ(st.encoderRecoveries, 0u);
  EXPECT_EQ(st.transportRecoveries, 0u);
  EXPECT_EQ(st.rawDepth, 0u);
  EXPECT_EQ(st.outputDepth, 0u);
  EXPECT_EQ(srcPtr->produced(), 5);
  EXPECT_EQ(srcPtr->inFlightFrames(), 0);
}

TEST(PipelineStatsTest, QueueBackpressureDropCountsMatchEvictions) {
  constexpr int kFrames = 8;
  auto source = std::make_unique<test::FakeSource>(64, 36, kFrames);
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto sink = std::make_shared<GateSink>();
  auto* sinkPtr = sink.get();

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.sink = sink;
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{10};
  cfg.rawQueueDepth = 2;
  cfg.encodedQueueDepth = 1;
  cfg.rawPolicy = OverflowPolicy::Block;
  cfg.encodedPolicy = OverflowPolicy::DropOldest;

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  // 输出线程取走首个 AU 并阻塞在 GateSink：其余 7 个 AU 依次入深度 1 的队列，淘汰 6 个
  ASSERT_TRUE(waitFor([&] {
    const auto st = pipeline.stats();
    return sinkPtr->startedWrites() == 1 && st.encoded == kFrames &&
           st.droppedAu == static_cast<std::uint64_t>(kFrames - 2);
  }));
  {
    const auto st = pipeline.stats();
    EXPECT_EQ(st.encoded, static_cast<std::uint64_t>(kFrames));
    EXPECT_EQ(st.droppedAu, static_cast<std::uint64_t>(kFrames - 2));  // 实际淘汰数
    EXPECT_EQ(st.outputDepth, 1u);
    EXPECT_EQ(st.droppedRaw, 0u);
  }
  sinkPtr->open();
  ASSERT_TRUE(waitFor([&] { return sinkPtr->writeCalls() >= 2; }));
  auto sr = pipeline.stop(StopMode::Drain, Duration{1000});
  ASSERT_TRUE(sr.has_value()) << (sr ? std::string() : sr.error().message());

  const auto st = pipeline.stats();
  EXPECT_EQ(st.captured, static_cast<std::uint64_t>(kFrames));
  EXPECT_EQ(st.droppedRaw, 0u);
  EXPECT_EQ(st.droppedAu, static_cast<std::uint64_t>(kFrames - 2));
  EXPECT_EQ(st.sentPackets, sinkPtr->writeCalls());
  EXPECT_EQ(st.sentPackets, 2u);  // 实际写出数 = 首个 + 队列保留下来的最新一个
  EXPECT_EQ(st.sentBytes, sinkPtr->bytes());
  EXPECT_EQ(st.outputDepth, 0u);
}

TEST(PipelineCancelTest, RequestStopFromEventCallbackDoesNotJoinOrFault) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 100);
  auto* srcPtr = source.get();
  source->failNextFrames(1, ErrorCode::DeviceError);

  EventRecorder recorder;
  Pipeline* pipelinePtr = nullptr;
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();

  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.sourceRetry = RetryPolicy{1, Duration{5000}, Duration{5000}, 2.0};  // 长退避等待被回调打断
  cfg.onEvent = [&](const PipelineEvent& e) {
    recorder.record(e);
    if (e.type == PipelineEventType::StageError && e.stage == PipelineStage::Source && pipelinePtr) {
      pipelinePtr->requestStop();  // 回调内仅请求，不 join
    }
  };

  Pipeline pipeline(std::move(comps), cfg);
  pipelinePtr = &pipeline;
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return recorder.count(PipelineEventType::StageError) >= 1; }));

  const auto t0 = std::chrono::steady_clock::now();
  auto sr = pipeline.stop(StopMode::Abort, Duration{0});
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t0)
                           .count();
  EXPECT_TRUE(sr.has_value());
  EXPECT_LT(elapsed, 1000);
  EXPECT_EQ(pipeline.state(), PipelineState::Stopped);
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 0);
  EXPECT_EQ(srcPtr->resets(), 0);  // 退避被取消打断，不进入恢复尝试
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}

TEST(PipelineCancelTest, AbortCancelsBlockedSourcePromptly) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 100);
  auto* srcPtr = source.get();
  source->blockInNextFrame(true);
  EventRecorder recorder;
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return srcPtr->isBlockedInNextFrame(); }));  // 采集线程已阻塞在 nextFrame

  const auto t0 = std::chrono::steady_clock::now();
  auto sr = pipeline.stop(StopMode::Abort, Duration{0});
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t0)
                           .count();
  EXPECT_TRUE(sr.has_value());
  EXPECT_LT(elapsed, 1000);
  EXPECT_EQ(pipeline.state(), PipelineState::Stopped);
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 0);
}

TEST(PipelineCancelTest, AbortCancelsBackoffWaitPromptly) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 100);
  auto* srcPtr = source.get();
  source->failNextFrames(1, ErrorCode::DeviceError);
  EventRecorder recorder;
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.sourceRetry = RetryPolicy{5, Duration{5000}, Duration{5000}, 2.0};
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] {
    return recorder.contains(PipelineEventType::StageError, PipelineStage::Source);
  }));

  const auto t0 = std::chrono::steady_clock::now();
  auto sr = pipeline.stop(StopMode::Abort, Duration{0});
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t0)
                           .count();
  EXPECT_TRUE(sr.has_value());
  EXPECT_LT(elapsed, 1000);
  EXPECT_EQ(pipeline.state(), PipelineState::Stopped);
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 0);
  EXPECT_EQ(srcPtr->resets(), 0);
}

TEST(PipelineCancelTest, CancelledResetFailureDoesNotExhaustBudgetOrFault) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 100);
  auto* srcPtr = source.get();
  srcPtr->failNextFrames(1, ErrorCode::DeviceError);
  srcPtr->blockInReset(true);  // reset 阻塞到取消，然后返回失败
  EventRecorder recorder;
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.sourceRetry = RetryPolicy{1, Duration{0}, Duration{0}, 1.0};  // 唯一一次恢复尝试
  cfg.recoveryVerifyTimeout = Duration{500};
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return srcPtr->isBlockedInReset(); }));

  // 在唯一一次恢复尝试的 reset 进行中取消：reset 返回失败不得被当作预算耗尽
  pipeline.requestStop();
  auto sr = pipeline.stop(StopMode::Abort, Duration{0});
  EXPECT_TRUE(sr.has_value());
  EXPECT_EQ(pipeline.state(), PipelineState::Stopped);
  EXPECT_EQ(recorder.count(PipelineEventType::RecoveryExhausted), 0);
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 0);
  EXPECT_EQ(srcPtr->resets(), 1);
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}

TEST(PipelineCancelTest, AbortCancelsBlockedTransportSendWithoutFault) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 100, Duration{1});
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto transport = std::make_unique<test::FakeTransport>();
  auto* txPtr = transport.get();
  txPtr->setBlockSend(true);
  EventRecorder recorder;

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.transport = std::move(transport);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return txPtr->isBlockedInSend(); }));

  const auto t0 = std::chrono::steady_clock::now();
  auto sr = pipeline.stop(StopMode::Abort, Duration{0});
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t0)
                           .count();
  EXPECT_TRUE(sr.has_value());
  EXPECT_LT(elapsed, 1000);
  EXPECT_EQ(pipeline.state(), PipelineState::Stopped);
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 0);
}

// A9 替身测试：发送阻塞时上游不卡死，按策略丢弃并产生有界背压；Abort 及时回收
TEST(PipelineCancelTest, BlockedTransportDoesNotStallCaptureAndAbortIsPrompt) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 400, Duration{1});
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto transport = std::make_unique<test::FakeTransport>();
  auto* txPtr = transport.get();
  txPtr->setBlockSend(true);
  EventRecorder recorder;

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.transport = std::move(transport);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.rawQueueDepth = 2;
  cfg.encodedQueueDepth = 1;
  cfg.rawPolicy = OverflowPolicy::DropOldest;
  cfg.encodedPolicy = OverflowPolicy::Block;
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return txPtr->isBlockedInSend(); }));

  // 输出阻塞在发送：处理线程阻塞在输出队列入队，采集仍继续并按 DropOldest 丢最旧帧
  ASSERT_TRUE(waitFor([&] {
    const auto cur = pipeline.stats();
    return cur.droppedRaw > 0 && cur.captured >= 20;
  }));
  const auto st = pipeline.stats();
  EXPECT_GE(st.captured, 20u);
  EXPECT_EQ(st.rawQueueHighWater, 2u);
  EXPECT_EQ(st.outputQueueHighWater, 1u);
  EXPECT_EQ(st.latency.samples, 0u);  // 尚无成功交付项

  const auto t0 = std::chrono::steady_clock::now();
  auto sr = pipeline.stop(StopMode::Abort, Duration{0});
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t0)
                           .count();
  EXPECT_TRUE(sr.has_value());
  EXPECT_LT(elapsed, 1000);
  EXPECT_EQ(pipeline.state(), PipelineState::Stopped);
  EXPECT_TRUE(pipeline.cleanupCompleted());
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 0);
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}

TEST(PipelineCancelTest, DrainWithBlockedTransportTimesOutAndUpgradesToAbort) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 400, Duration{1});
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto transport = std::make_unique<test::FakeTransport>();
  auto* txPtr = transport.get();
  txPtr->setBlockSend(true);
  EventRecorder recorder;

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.transport = std::move(transport);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return txPtr->isBlockedInSend(); }));

  // 发送阻塞导致 Drain 预算耗尽：升级 Abort，取消唤醒发送，返回 Timeout 且有界
  const auto t0 = std::chrono::steady_clock::now();
  auto sr = pipeline.stop(StopMode::Drain, Duration{120});
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t0)
                           .count();
  ASSERT_FALSE(sr.has_value());
  EXPECT_EQ(sr.error().code, ErrorCode::Timeout);
  EXPECT_GE(elapsed, 100);
  EXPECT_LT(elapsed, 2000);
  EXPECT_EQ(pipeline.state(), PipelineState::Stopped);
  EXPECT_TRUE(pipeline.cleanupCompleted());
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 0);
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}

TEST(PipelineMetricsTest, ReportsQueueHighWaterAndDeliveryLatency) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 200, Duration{1});
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto transport = std::make_unique<test::FakeTransport>();
  auto* txPtr = transport.get();

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.transport = std::move(transport);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.rawQueueDepth = 4;
  cfg.encodedQueueDepth = 4;

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return pipeline.stats().latency.samples >= 3; }));
  auto sr = pipeline.stop(StopMode::Drain, Duration{1500});
  ASSERT_TRUE(sr.has_value());

  const auto st = pipeline.stats();
  EXPECT_GE(st.rawQueueHighWater, 1u);
  EXPECT_LE(st.rawQueueHighWater, 4u);
  EXPECT_GE(st.outputQueueHighWater, 1u);
  EXPECT_LE(st.outputQueueHighWater, 4u);
  EXPECT_GE(st.latency.samples, 3u);
  EXPECT_LE(st.latency.p50Micros, st.latency.p95Micros);
  EXPECT_LE(st.latency.p95Micros, st.latency.p99Micros);
  EXPECT_LE(st.latency.p99Micros, st.latency.maxMicros);
  EXPECT_GT(txPtr->packetCount(), 0u);
}

TEST(PipelineRecoveryTest, PersistentSourceFailureExhaustsBudgetWithoutFalseRecovery) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 20);
  auto* srcPtr = source.get();
  source->failPersistently(ErrorCode::DeviceError);  // reset 成功但首帧持续失败

  EventRecorder recorder;
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.sourceRetry = fastRetry(2);
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return pipeline.state() == PipelineState::Faulted; }));
  pipeline.stop();

  EXPECT_EQ(pipeline.state(), PipelineState::Faulted);
  EXPECT_EQ(srcPtr->resets(), 2);  // 每个 reset 均成功，但验证帧持续失败 → 同一预算耗尽
  EXPECT_EQ(pipeline.stats().sourceRecoveries, 0u);
  EXPECT_EQ(recorder.count(PipelineEventType::Recovered), 0);
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 1);
  EXPECT_TRUE(recorder.contains(PipelineEventType::RecoveryExhausted, PipelineStage::Source));
}

TEST(PipelineRecoveryTest, TransportRecoveryDropsStaleIdrAndSendsFreshSyncAu) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 200, Duration{1});
  auto encoder = std::make_unique<test::FakeEncoder>();
  encoder->setDelayFrames(2);
  encoder->requestKeyFrame();  // 第 2 帧也编码为 IDR，制造重连时残留的旧 IDR（seq=1）
  auto transport = std::make_unique<test::FakeTransport>();
  auto* encPtr = encoder.get();
  auto* txPtr = transport.get();
  // NAL 长度不含起始码：SPS(7B)/PPS(5B) 单包发出；旧 IDR(15B) 拆为 2 个 FU-A 分片。
  // 第 4 次 send（旧 IDR 第二个分片）失败 → 旧 IDR 首个 FU-A 已发出后断线。
  txPtr->failOnSendCall(4);

  PacketizerParams pp;
  pp.maxPacketLength = 8;  // 8 字节：SPS/PPS 单包，IDR NAL(15 字节) 拆为 2 个 FU-A 分片
  EventRecorder recorder;
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.packetizer = std::make_unique<RtpPacketizer>(pp);
  comps.transport = std::move(transport);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.rawPolicy = OverflowPolicy::Block;
  cfg.encodedPolicy = OverflowPolicy::Block;
  cfg.transportRetry = RetryPolicy{10, Duration{2}, Duration{10}, 2.0};
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return recorder.contains(PipelineEventType::Recovered, PipelineStage::Transport); }, 4000));
  pipeline.stop(StopMode::Abort, Duration{0});

  EXPECT_EQ(pipeline.state(), PipelineState::Stopped);
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 0);
  EXPECT_GE(txPtr->reconnects(), 1);
  EXPECT_GE(encPtr->keyFrameRequests(), 1);  // 重连成功后请求关键帧
  EXPECT_GE(pipeline.stats().transportRecoveries, 1u);
  EXPECT_GE(pipeline.stats().droppedAu, 1u);

  const auto packets = txPtr->packets();
  ASSERT_GE(packets.size(), 7u);  // 失败前 3 包 + 新同步 AU 至少 4 包（SPS/PPS/2×FU-A）
  // 失败前已发出 SPS、PPS 与旧 IDR 的首个 FU-A 分片
  EXPECT_EQ(static_cast<unsigned>(packets[0][12] & 0x1F), 7u);   // SPS 单 NAL 包
  EXPECT_EQ(static_cast<unsigned>(packets[1][12] & 0x1F), 8u);   // PPS 单 NAL 包
  EXPECT_EQ(static_cast<unsigned>(packets[2][12] & 0x1F), 28u);
  EXPECT_NE(static_cast<unsigned>(packets[2][13] & 0x80), 0u);
  EXPECT_EQ(static_cast<unsigned>(packets[2][13] & 0x40), 0u);
  // 断线后首个发出的包必须来自新同步 AU 的 SPS，而不是旧 AU 的续片或残留旧 IDR
  EXPECT_EQ(static_cast<unsigned>(packets[3][12] & 0x1F), 7u);  // SPS
  EXPECT_GT(static_cast<int>(packets[3].back()), 1);  // 序号标记 > 残留旧 IDR 的 seq=1
  // 重连后发出的所有包均来自新的同步 AU（旧 AU 标记 seq=1，新 AU 标记 > 1）
  for (size_t i = 3; i < packets.size(); ++i) {
    EXPECT_GT(static_cast<int>(packets[i].back()), 1);
  }
  // 新同步 AU 的首个 FU-A 分片必须是起始片（S=1），不能是旧分片的续片（S=0）
  bool sawFuA = false;
  for (size_t i = 3; i < packets.size(); ++i) {
    if ((packets[i][12] & 0x1F) == 28u) {
      EXPECT_NE(static_cast<unsigned>(packets[i][13] & 0x80), 0u);
      sawFuA = true;
      break;
    }
  }
  EXPECT_TRUE(sawFuA);
}

TEST(PipelineRecoveryTest, DirectOutputReconnectSuccessDoesNotResetSendFailureBudget) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 200, Duration{1});
  auto transport = std::make_unique<test::FakeTransport>();
  auto* txPtr = transport.get();
  txPtr->failNextSends(100000);  // 每次 send 都失败，但 reconnect 总是成功
  EventRecorder recorder;

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.transport = std::move(transport);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.transportRetry = RetryPolicy{2, Duration{2}, Duration{5}, 2.0};
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return pipeline.state() == PipelineState::Faulted; }, 3000));
  pipeline.stop();

  // 重连成功不等于恢复：发送持续失败必须消耗同一预算，耗尽后只 fault 一次
  EXPECT_EQ(txPtr->reconnects(), 2);
  EXPECT_EQ(recorder.count(PipelineEventType::StageError), 1);
  EXPECT_EQ(recorder.count(PipelineEventType::RecoveryExhausted), 1);
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 1);
  EXPECT_EQ(pipeline.stats().transportRecoveries, 0u);
  EXPECT_EQ(pipeline.stats().sentPackets, 0u);
}

TEST(PipelineRecoveryTest, EncodedOutputReconnectSuccessDoesNotResetSendFailureBudget) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 300, Duration{1});
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto transport = std::make_unique<test::FakeTransport>();
  auto* txPtr = transport.get();
  txPtr->failNextSends(100000);
  EventRecorder recorder;

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.transport = std::move(transport);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.rawPolicy = OverflowPolicy::Block;
  cfg.encodedPolicy = OverflowPolicy::Block;
  cfg.transportRetry = RetryPolicy{2, Duration{2}, Duration{5}, 2.0};
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return pipeline.state() == PipelineState::Faulted; }, 3000));
  pipeline.stop();

  EXPECT_EQ(txPtr->reconnects(), 2);
  EXPECT_EQ(recorder.count(PipelineEventType::StageError), 1);
  EXPECT_EQ(recorder.count(PipelineEventType::RecoveryAttempt), 2);
  EXPECT_EQ(recorder.count(PipelineEventType::RecoveryExhausted), 1);
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 1);
  EXPECT_EQ(pipeline.stats().transportRecoveries, 0u);
  EXPECT_EQ(pipeline.stats().sentPackets, 0u);
}

TEST(PipelineRecoveryTest, ReconnectDropsAllQueuedStaleSyncAusBeforeAcceptingFreshAu) {
  BoundedQueue<OutputItem> queue(16, OverflowPolicy::Block);
  StoppableThread tokenHolder([](const StopToken&) {});
  const StopToken pushTok = tokenHolder.get_stop_token();

  auto makeAu = [](std::uint64_t seq, bool idr) {
    AccessUnit au;
    au.time = MediaTime{static_cast<std::int64_t>(seq), 1, 30};
    au.captureSequence = seq;
    au.idr = idr;
    au.selfContained = idr;
    au.annexB = {0, 0, 0, 1, static_cast<std::uint8_t>(idr ? 0x65 : 0x41),
                 static_cast<std::uint8_t>(seq & 0xFF)};
    return au;
  };
  // seq=0 触发首次发送失败；seq=1 用于触发重连；seq=2/seq=4 为仍留在队列中的旧 IDR
  ASSERT_TRUE(queue.push(OutputItem(makeAu(0, true)), pushTok));
  ASSERT_TRUE(queue.push(OutputItem(makeAu(1, true)), pushTok));
  ASSERT_TRUE(queue.push(OutputItem(makeAu(2, true)), pushTok));
  ASSERT_TRUE(queue.push(OutputItem(makeAu(3, false)), pushTok));
  ASSERT_TRUE(queue.push(OutputItem(makeAu(4, true)), pushTok));

  test::FakeTransport transport;
  transport.failOnSendCall(1);
  EventRecorder recorder;
  std::atomic<bool> abort{false};
  std::atomic<bool> drain{false};
  int keyFrameRequests = 0;
  PipelineConfig cfg;
  cfg.transportRetry = RetryPolicy{4, Duration{0}, Duration{0}, 1.0};

  detail::StreamOutput out(
      cfg, &transport, nullptr, nullptr, pushTok, abort, drain,
      [&](PipelineEventType t, PipelineStage s, const Error& e, int a) {
        recorder.record(PipelineEvent{t, s, e, a});
      },
      [](PipelineStage, const Error&) {},
      [&] { ++keyFrameRequests; });

  // 模拟 Pipeline 输出循环：逐项 write；重连成功后清空队列中残留旧项
  auto pumpAll = [&]() -> bool {
    while (auto item = queue.tryPop()) {
      const auto end = std::chrono::steady_clock::now() + cfg.transportTimeout;
      auto wr = out.write(*item, end);
      if (out.consumeQueueFlushRequest()) {
        while (auto old = queue.tryPop()) out.noteQueuedItemDropped(*old);
      }
      if (!wr) return false;
    }
    return true;
  };

  // 首次失败后重连成功：当前项、队列中残留的两个旧 IDR（seq=2/4）与非 IDR 全部丢弃
  ASSERT_TRUE(pumpAll());
  EXPECT_EQ(transport.reconnects(), 1);
  EXPECT_EQ(keyFrameRequests, 1);
  EXPECT_EQ(out.stats().droppedAu, 5u);
  EXPECT_EQ(transport.packetCount(), 0u);
  EXPECT_EQ(recorder.count(PipelineEventType::Recovered), 0);
  EXPECT_EQ(out.stats().transportRecoveries, 0u);

  // 重连后新到的非同步 AU 仍不得输出
  ASSERT_TRUE(queue.push(OutputItem(makeAu(5, false)), pushTok));
  ASSERT_TRUE(pumpAll());
  EXPECT_EQ(out.stats().droppedAu, 6u);
  EXPECT_EQ(transport.packetCount(), 0u);
  EXPECT_EQ(recorder.count(PipelineEventType::Recovered), 0);

  // 只有重连后新产生的同步 AU 完整发送成功才恢复
  ASSERT_TRUE(queue.push(OutputItem(makeAu(6, true)), pushTok));
  ASSERT_TRUE(pumpAll());
  ASSERT_TRUE(recorder.contains(PipelineEventType::Recovered, PipelineStage::Transport));
  const auto packets = transport.packets();
  ASSERT_EQ(packets.size(), 1u);
  ASSERT_EQ(packets[0].size(), 6u);
  EXPECT_EQ(packets[0][4], 0x65);
  EXPECT_EQ(packets[0][5], 6);
  EXPECT_EQ(out.stats().transportRecoveries, 1u);
  EXPECT_EQ(keyFrameRequests, 1);
}

TEST(PipelineRecoveryTest, StreamOutputTransportVerificationTimesOutWithoutSyncAu) {
  BoundedQueue<OutputItem> queue(16, OverflowPolicy::Block);
  StoppableThread tokenHolder([](const StopToken&) {});
  const StopToken pushTok = tokenHolder.get_stop_token();

  auto makeAu = [](std::uint64_t seq, bool idr) {
    AccessUnit au;
    au.time = MediaTime{static_cast<std::int64_t>(seq), 1, 30};
    au.captureSequence = seq;
    au.idr = idr;
    au.selfContained = idr;
    au.annexB = {0, 0, 0, 1, static_cast<std::uint8_t>(idr ? 0x65 : 0x41),
                 static_cast<std::uint8_t>(seq & 0xFF)};
    return au;
  };

  test::FakeTransport transport;
  transport.failOnSendCall(1);  // 首次发送失败进入降级；之后 reconnect 均成功
  EventRecorder recorder;
  std::atomic<bool> abort{false};
  std::atomic<bool> drain{false};
  int keyFrameRequests = 0;
  PipelineConfig cfg;
  cfg.transportRetry = RetryPolicy{2, Duration{0}, Duration{0}, 1.0};
  cfg.recoveryVerifyTimeout = Duration{25};

  detail::StreamOutput out(
      cfg, &transport, nullptr, nullptr, pushTok, abort, drain,
      [&](PipelineEventType t, PipelineStage s, const Error& e, int a) {
        recorder.record(PipelineEvent{t, s, e, a});
      },
      [&](PipelineStage s, const Error& e) {
        recorder.record(PipelineEvent{PipelineEventType::Faulted, s, e, 0});
      },
      [&] { ++keyFrameRequests; });

  auto pumpAll = [&]() -> bool {
    while (auto item = queue.tryPop()) {
      const auto end = std::chrono::steady_clock::now() + cfg.transportTimeout;
      auto wr = out.write(*item, end);
      if (out.consumeQueueFlushRequest()) {
        while (auto old = queue.tryPop()) out.noteQueuedItemDropped(*old);
      }
      if (!wr) return false;
    }
    return true;
  };

  // 首次失败后重连成功进入验证期（seq=1 被丢弃），此后只到达同步 AU 也必须等待验证超时
  ASSERT_TRUE(queue.push(OutputItem(makeAu(0, true)), pushTok));
  ASSERT_TRUE(queue.push(OutputItem(makeAu(1, true)), pushTok));
  ASSERT_TRUE(pumpAll());
  EXPECT_EQ(transport.reconnects(), 1);
  EXPECT_EQ(keyFrameRequests, 1);
  EXPECT_EQ(recorder.count(PipelineEventType::Recovered), 0);

  std::this_thread::sleep_for(std::chrono::milliseconds(35));
  ASSERT_TRUE(queue.push(OutputItem(makeAu(2, true)), pushTok));
  ASSERT_TRUE(pumpAll());  // 验证超时：消耗同一预算，当前 AU 丢弃
  EXPECT_EQ(transport.packetCount(), 0u);
  EXPECT_EQ(recorder.count(PipelineEventType::Recovered), 0);

  ASSERT_TRUE(queue.push(OutputItem(makeAu(3, true)), pushTok));
  ASSERT_TRUE(pumpAll());  // 第二次重连成功，再次进入验证期
  EXPECT_EQ(transport.reconnects(), 2);
  EXPECT_EQ(keyFrameRequests, 2);

  std::this_thread::sleep_for(std::chrono::milliseconds(35));
  ASSERT_TRUE(queue.push(OutputItem(makeAu(4, true)), pushTok));
  EXPECT_FALSE(pumpAll());  // 再次超时且预算耗尽 → Faulted(Timeout)

  EXPECT_EQ(recorder.count(PipelineEventType::StageError), 1);
  EXPECT_EQ(recorder.count(PipelineEventType::RecoveryAttempt), 2);
  EXPECT_EQ(recorder.count(PipelineEventType::RecoveryExhausted), 1);
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 1);
  EXPECT_EQ(recorder.count(PipelineEventType::Recovered), 0);
  EXPECT_EQ(out.stats().transportRecoveries, 0u);
  EXPECT_EQ(out.stats().sentPackets, 0u);
  auto ev = recorder.first(PipelineEventType::Faulted);
  ASSERT_TRUE(ev.has_value());
  EXPECT_EQ(ev->stage, PipelineStage::Transport);
  EXPECT_EQ(ev->error.code, ErrorCode::Timeout);
}

TEST(PipelineRecoveryTest, TransportVerificationTimesOutWithoutSyncAu) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 500, Duration{1});
  auto encoder = std::make_unique<test::FakeEncoder>();
  encoder->setIgnoreKeyFrame(true);  // 重连后请求关键帧也不产出 IDR
  auto transport = std::make_unique<test::FakeTransport>();
  auto* txPtr = transport.get();
  txPtr->failNextSends(1);  // 首包发送失败进入降级

  EventRecorder recorder;
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.transport = std::move(transport);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.rawPolicy = OverflowPolicy::Block;
  cfg.encodedPolicy = OverflowPolicy::Block;
  cfg.transportRetry = RetryPolicy{2, Duration{2}, Duration{5}, 2.0};
  cfg.recoveryVerifyTimeout = Duration{30};
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return pipeline.state() == PipelineState::Faulted; }, 3000));
  pipeline.stop();

  EXPECT_EQ(txPtr->reconnects(), 2);
  EXPECT_EQ(recorder.count(PipelineEventType::StageError), 1);
  EXPECT_EQ(recorder.count(PipelineEventType::RecoveryAttempt), 2);
  EXPECT_EQ(recorder.count(PipelineEventType::RecoveryExhausted), 1);
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 1);
  EXPECT_EQ(recorder.count(PipelineEventType::Recovered), 0);
  EXPECT_EQ(pipeline.stats().transportRecoveries, 0u);
  EXPECT_EQ(pipeline.stats().sentPackets, 0u);
  auto ev = recorder.first(PipelineEventType::Faulted);
  ASSERT_TRUE(ev.has_value());
  EXPECT_EQ(ev->stage, PipelineStage::Transport);
  EXPECT_EQ(ev->error.code, ErrorCode::Timeout);
}

TEST(PipelineRecoveryTest, OversizedAccessUnitFaultsBeforeOutputQueue) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 10, Duration{1});
  auto encoder = std::make_unique<test::FakeEncoder>();
  encoder->setPaddingBytes(200);  // 使 AU 超过 64 字节上限
  EventRecorder recorder;

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.maxAccessUnitBytes = 64;
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return pipeline.state() == PipelineState::Faulted; }, 1500));
  pipeline.stop();

  EXPECT_EQ(pipeline.stats().encoded, 0u);
  EXPECT_EQ(pipeline.stats().sentPackets, 0u);
  EXPECT_GE(pipeline.stats().droppedAu, 1u);
  auto ev = recorder.first(PipelineEventType::Faulted);
  ASSERT_TRUE(ev.has_value());
  EXPECT_EQ(ev->stage, PipelineStage::Encoder);
  EXPECT_EQ(ev->error.code, ErrorCode::AccessUnitTooLarge);
}

TEST(PipelineRecoveryTest, DrainDuringTransportVerificationReportsIncompleteOutput) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 500, Duration{1});
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto* encPtr = encoder.get();
  encoder->setIgnoreKeyFrame(true);
  auto transport = std::make_unique<test::FakeTransport>();
  auto* txPtr = transport.get();
  txPtr->failNextSends(1);
  EventRecorder recorder;

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.transport = std::move(transport);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.rawPolicy = OverflowPolicy::Block;
  cfg.encodedPolicy = OverflowPolicy::Block;
  cfg.transportRetry = RetryPolicy{2, Duration{2}, Duration{5}, 2.0};
  cfg.recoveryVerifyTimeout = Duration{1000};
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return txPtr->reconnects() >= 1 && encPtr->keyFrameRequests() >= 1; }, 2000));

  auto sr = pipeline.stop(StopMode::Drain, Duration{500});
  ASSERT_FALSE(sr.has_value());
  EXPECT_EQ(sr.error().code, ErrorCode::SendFailed);
  EXPECT_EQ(pipeline.state(), PipelineState::Faulted);
  EXPECT_EQ(txPtr->reconnects(), 1);  // 验证期 Drain 不得再发起重连
  auto ev = recorder.first(PipelineEventType::Faulted);
  ASSERT_TRUE(ev.has_value());
  EXPECT_EQ(ev->stage, PipelineStage::Transport);
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}

TEST(PipelineRecoveryTest, EncoderVerificationTimesOutWithoutNewFrames) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 1);
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto* encPtr = encoder.get();
  encoder->failNextEncodes(1);  // 首次编码失败 → 重建成功进入验证期，但此后不再有新帧
  EventRecorder recorder;

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.encoderRetry = RetryPolicy{2, Duration{5}, Duration{10}, 2.0};
  cfg.recoveryVerifyTimeout = Duration{40};
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return pipeline.state() == PipelineState::Faulted; }, 1500));
  pipeline.stop();

  EXPECT_EQ(pipeline.state(), PipelineState::Faulted);
  EXPECT_EQ(encPtr->resets(), 2);  // 两次 reset 均成功但验证窗口内无 IDR → 同一预算耗尽
  EXPECT_EQ(pipeline.stats().encoderRecoveries, 0u);
  EXPECT_EQ(recorder.count(PipelineEventType::Recovered), 0);
  EXPECT_EQ(recorder.count(PipelineEventType::RecoveryExhausted), 1);
  auto ev = recorder.first(PipelineEventType::Faulted);
  ASSERT_TRUE(ev.has_value());
  EXPECT_EQ(ev->stage, PipelineStage::Encoder);
  EXPECT_EQ(ev->error.code, ErrorCode::Timeout);
}

TEST(PipelineRecoveryTest, DrainWhileTransportDegradedReturnsIncompleteOutputError) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 30, Duration{2});
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto transport = std::make_unique<test::FakeTransport>();
  auto* txPtr = transport.get();
  txPtr->failNextSends(1);  // 首次发送失败进入降级
  EventRecorder recorder;

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.transport = std::move(transport);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.rawPolicy = OverflowPolicy::Block;
  cfg.encodedPolicy = OverflowPolicy::Block;
  cfg.transportRetry = RetryPolicy{-1, Duration{5000}, Duration{5000}, 2.0};  // 降级退避远未到期
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] {
    return recorder.contains(PipelineEventType::StageError, PipelineStage::Transport);
  }));

  // 降级期间 Drain：不发起重连，丢弃未输出数据并返回未完成输出错误
  auto sr = pipeline.stop(StopMode::Drain, Duration{1000});
  ASSERT_FALSE(sr.has_value());
  EXPECT_EQ(sr.error().code, ErrorCode::SendFailed);
  EXPECT_EQ(pipeline.state(), PipelineState::Faulted);
  EXPECT_EQ(txPtr->reconnects(), 0);
  EXPECT_GE(pipeline.stats().droppedAu, 1u);
  auto ev = recorder.first(PipelineEventType::Faulted);
  ASSERT_TRUE(ev.has_value());
  EXPECT_EQ(ev->stage, PipelineStage::Transport);
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}

TEST(PipelineStartupTest, RequestStopBetweenStartStepsCancelsToStoppedWithoutFault) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 10);
  auto* srcPtr = source.get();
  EventRecorder recorder;

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);

  // 线程启动器在首次创建线程前暂停，制造 start() 正在执行的窗口
  std::mutex gateMutex;
  std::condition_variable gateCv;
  bool entered = false;
  bool release = false;
  detail::PipelineTestAccess::setThreadLauncher(
      pipeline, [&](std::function<void(const StopToken&)> body) {
        {
          std::unique_lock<std::mutex> lk(gateMutex);
          if (!entered) {
            entered = true;
            gateCv.notify_all();
            gateCv.wait(lk, [&] { return release; });
          }
        }
        return StoppableThread(std::move(body));
      });

  Result<void> startResult = ok();
  std::thread starter([&] { startResult = pipeline.start(); });
  {
    std::unique_lock<std::mutex> lk(gateMutex);
    ASSERT_TRUE(gateCv.wait_for(lk, std::chrono::seconds(2), [&] { return entered; }));
  }
  pipeline.requestStop();
  {
    std::lock_guard<std::mutex> lk(gateMutex);
    release = true;
  }
  gateCv.notify_all();
  starter.join();

  // 启动阶段取消：转为 Stopping→Stopped，不发布 Faulted，资源已回收
  ASSERT_FALSE(startResult.has_value());
  EXPECT_EQ(startResult.error().code, ErrorCode::Cancelled);
  EXPECT_EQ(pipeline.state(), PipelineState::Stopped);
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 0);
  EXPECT_EQ(srcPtr->stops(), 1);  // 已成功启动的源只停止一次
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}

TEST(PipelineRecoveryTest, SourceStallEscalatesToFaultWhenNoFrames) {
  auto source = std::make_unique<test::FakeSource>(320, 240, 0);  // 立即且持续 Timeout
  auto* srcPtr = source.get();
  EventRecorder recorder;
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{5};
  cfg.sourceStallTimeout = Duration{25};
  cfg.recoveryVerifyTimeout = Duration{15};
  cfg.sourceRetry = RetryPolicy{2, Duration{2}, Duration{5}, 1.0};
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return pipeline.state() == PipelineState::Faulted; }));

  // 失帧计数与最近成功采集时刻驱动升级：仅在阈值到期后进入源故障恢复
  const auto stats = pipeline.stats();
  EXPECT_GT(stats.captureTimeouts, 0u);
  EXPECT_EQ(stats.captured, 0u);
  EXPECT_EQ(srcPtr->resets(), 2);  // sourceRetry 两次尝试（验证期超时继续消耗同一预算）
  const auto stageErr = recorder.first(PipelineEventType::StageError);
  ASSERT_TRUE(stageErr.has_value());
  EXPECT_EQ(stageErr->stage, PipelineStage::Source);
  EXPECT_EQ(stageErr->error.code, ErrorCode::Timeout);
  EXPECT_NE(stageErr->error.message().find("source stalled"), std::string::npos);
  EXPECT_EQ(recorder.count(PipelineEventType::RecoveryAttempt), 2);
  EXPECT_EQ(recorder.count(PipelineEventType::RecoveryExhausted), 1);
  EXPECT_EQ(recorder.count(PipelineEventType::Recovered), 0);
  const auto faulted = recorder.first(PipelineEventType::Faulted);
  ASSERT_TRUE(faulted.has_value());
  EXPECT_EQ(faulted->stage, PipelineStage::Source);
  EXPECT_EQ(faulted->error.code, ErrorCode::Timeout);

  pipeline.stop(StopMode::Abort, Duration{0});
  EXPECT_EQ(pipeline.state(), PipelineState::Faulted);
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}

TEST(PipelineRecoveryTest, SourceStallRecoveryAcceptsFreshFrame) {
  auto source = std::make_unique<test::FakeSource>(320, 240, 0);
  auto* srcPtr = source.get();
  source->produceFramesAfterReset(1);  // 重开设备后产出 1 帧用于验证
  EventRecorder recorder;
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{5};
  cfg.sourceStallTimeout = Duration{60};
  cfg.recoveryVerifyTimeout = Duration{200};
  cfg.sourceRetry = RetryPolicy{3, Duration{2}, Duration{5}, 1.0};
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] {
    return recorder.contains(PipelineEventType::Recovered, PipelineStage::Source) &&
           pipeline.stats().captured >= 1;
  }));

  EXPECT_GE(srcPtr->resets(), 1);
  EXPECT_EQ(recorder.count(PipelineEventType::RecoveryExhausted), 0);
  EXPECT_FALSE(recorder.contains(PipelineEventType::Faulted, PipelineStage::Source));
  const auto stageErr = recorder.first(PipelineEventType::StageError);
  ASSERT_TRUE(stageErr.has_value());
  EXPECT_NE(stageErr->error.message().find("source stalled"), std::string::npos);
  EXPECT_GE(pipeline.stats().captured, 1u);

  pipeline.stop(StopMode::Abort, Duration{0});
  EXPECT_EQ(pipeline.state(), PipelineState::Stopped);
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}

TEST(PipelineErrorTest, SinkWriteFailureRetainsRootCauseAndCleansUp) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 20);
  auto* srcPtr = source.get();
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto sink = std::make_shared<FailingSink>(/*failWriteFromCall*/ 2, /*failFinish*/ false);
  auto* sinkPtr = sink.get();

  EventRecorder recorder;
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.sink = sink;
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.rawPolicy = OverflowPolicy::Block;
  cfg.encodedPolicy = OverflowPolicy::Block;
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return pipeline.state() == PipelineState::Faulted; }));
  pipeline.stop();

  EXPECT_EQ(pipeline.state(), PipelineState::Faulted);
  auto err = pipeline.lastError();
  ASSERT_TRUE(err.has_value());
  EXPECT_EQ(err->code, ErrorCode::WriteFailed);
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 1);
  auto ev = recorder.first(PipelineEventType::Faulted);
  ASSERT_TRUE(ev.has_value());
  EXPECT_EQ(ev->stage, PipelineStage::Sink);
  EXPECT_EQ(ev->error.code, ErrorCode::WriteFailed);
  EXPECT_EQ(srcPtr->stops(), 1);
  EXPECT_EQ(sinkPtr->finishCalls(), 1);  // 失败后仍执行收尾（finish 幂等/安全）
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}

TEST(PipelineErrorTest, SinkFinishFailureIsReturnedFromDrainStop) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 5);
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto sink = std::make_shared<FailingSink>(0, /*failFinish*/ true);
  auto* sinkPtr = sink.get();

  EventRecorder recorder;
  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.sink = sink;
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.rawPolicy = OverflowPolicy::Block;
  cfg.encodedPolicy = OverflowPolicy::Block;
  cfg.onEvent = recorder.callback();

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return sinkPtr->writeCalls() >= 5; }));
  auto sr = pipeline.stop(StopMode::Drain, Duration{1000});
  ASSERT_FALSE(sr.has_value());
  EXPECT_EQ(sr.error().code, ErrorCode::WriteFailed);

  EXPECT_EQ(pipeline.state(), PipelineState::Faulted);
  auto err = pipeline.lastError();
  ASSERT_TRUE(err.has_value());
  EXPECT_EQ(err->code, ErrorCode::WriteFailed);
  EXPECT_EQ(sinkPtr->finishCalls(), 1);
  EXPECT_EQ(recorder.count(PipelineEventType::Faulted), 1);
  auto ev = recorder.first(PipelineEventType::Faulted);
  ASSERT_TRUE(ev.has_value());
  EXPECT_EQ(ev->stage, PipelineStage::Sink);
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}

TEST(PipelineErrorTest, ThrowingEventCallbackDoesNotOverrideSinkFailureOrHangCleanup) {
  auto source = std::make_unique<test::FakeSource>(64, 36, 5);
  auto encoder = std::make_unique<test::FakeEncoder>();
  auto sink = std::make_shared<FailingSink>(0, /*failFinish*/ true);
  auto* sinkPtr = sink.get();

  PipelineComponents comps;
  comps.source = std::move(source);
  comps.encoder = std::move(encoder);
  comps.sink = sink;
  PipelineConfig cfg;
  cfg.frameTimeout = Duration{20};
  cfg.rawPolicy = OverflowPolicy::Block;
  cfg.encodedPolicy = OverflowPolicy::Block;
  cfg.onEvent = [](const PipelineEvent&) { throw std::runtime_error("injected callback exception"); };

  Pipeline pipeline(std::move(comps), cfg);
  ASSERT_TRUE(pipeline.start().has_value());
  ASSERT_TRUE(waitFor([&] { return sinkPtr->writeCalls() >= 5; }));
  auto sr = pipeline.stop(StopMode::Drain, Duration{1000});
  ASSERT_FALSE(sr.has_value());
  EXPECT_EQ(sr.error().code, ErrorCode::WriteFailed);  // 回调异常不覆盖原始文件错误
  auto err = pipeline.lastError();
  ASSERT_TRUE(err.has_value());
  EXPECT_EQ(err->code, ErrorCode::WriteFailed);
  EXPECT_EQ(pipeline.state(), PipelineState::Faulted);
  EXPECT_EQ(sinkPtr->finishCalls(), 1);
  EXPECT_FALSE(detail::PipelineTestAccess::hasActiveThreads(pipeline));
}
