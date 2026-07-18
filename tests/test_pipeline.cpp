/**
 * @file test_pipeline.cpp
 * @brief Pipeline 集成测试（全 fake 注入）——验证新架构的可测试性
 *
 * 无需真实摄像头 / FFmpeg / 网络，纯依赖注入即可端到端验证编排逻辑。
 */
#include <gtest/gtest.h>

#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

#include "camera_toolkit/application/pipeline.h"
#include "camera_toolkit/infra/file_sink.h"
#include "support/fakes.h"

using namespace camera_toolkit;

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
  PipelineEventCallback callback() {
    return [this](const PipelineEvent& e) {
      std::lock_guard<std::mutex> lk(mutex_);
      events_.push_back(e);
    };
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

 private:
  mutable std::mutex mutex_;
  std::vector<PipelineEvent> events_;
};

/** @brief 快速退避策略（测试用：毫秒级等待） */
RetryPolicy fastRetry(int maxAttempts) {
  return RetryPolicy{maxAttempts, std::chrono::milliseconds(5), std::chrono::milliseconds(20), 2.0};
}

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
  PipelineComponents comps;
  comps.clock = std::make_shared<test::FakeClock>();
  comps.source = std::move(source);
  comps.sink = std::make_shared<NullSink>();

  Pipeline pipeline(std::move(comps), PipelineConfig{});
  ASSERT_TRUE(pipeline.start().has_value());
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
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
