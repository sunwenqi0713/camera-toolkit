/**
 * @file interfaces.h
 * @brief 领域层纯接口（SRP + ISP）——可测试性的基石
 *
 * 所有接口零三方依赖，基础设施层提供具体实现，应用层面向接口编排。
 * 单元测试可注入 fake/mock 替身，无需真实摄像头或链接 FFmpeg。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

#include "camera_toolkit/core/error.h"
#include "camera_toolkit/core/frame.h"
#include "camera_toolkit/core/time.h"
#include "camera_toolkit/domain/types.h"

namespace camera_toolkit {

/**
 * @brief 时钟抽象（注入以使时间戳可确定性测试，修正墙钟抖动问题）
 */
class IClock {
 public:
  virtual ~IClock() = default;
  /** @brief 单调递增的毫秒时刻 */
  virtual int64_t nowMillis() const = 0;
};

/**
 * @brief 视频源：采集职责
 */
class IVideoSource {
 public:
  virtual ~IVideoSource() = default;

  virtual Result<void> start() = 0;
  virtual Result<void> stop() = 0;

  /**
   * @brief 获取下一帧（拥有型，调用方可安全持有/入队）
   * @param timeout 等待超时
   * @return 成功返回 FramePtr；无数据返回 ErrorCode::Timeout；错误返回对应码
   */
  virtual Result<FramePtr> nextFrame(Duration timeout) = 0;

  /** @brief 采集帧格式 */
  virtual FrameFormat format() const = 0;

  /**
   * @brief 故障恢复：完全释放并重新获取底层资源，成功后可直接继续 nextFrame
   *
   * 当 nextFrame 返回 Recoverable 级错误（如设备 I/O 错误、USB 拔插）时由
   * 编排层按退避策略调用。默认实现为 stop() + start()，硬件源应覆写为
   * "关闭设备 → 重新打开并初始化 → 恢复采集流"。
   */
  virtual Result<void> reset() {
    stop();  // 尽力而为：设备可能已不可用，忽略失败
    return start();
  }
};

/**
 * @brief 摄像头图像控制（ISP：与采集分离，推流路径不必依赖它）
 */
class ICameraControl {
 public:
  virtual ~ICameraControl() = default;
  virtual std::optional<ControlRange> range(CameraControlId id) const = 0;
  virtual Result<int> get(CameraControlId id) const = 0;
  virtual Result<void> set(CameraControlId id, int value) = 0;
};

/**
 * @brief 色彩/分辨率转换
 */
class IFrameConverter {
 public:
  virtual ~IFrameConverter() = default;
  /** @brief 转换一帧，输出拥有型帧 */
  virtual Result<FramePtr> convert(const FrameView& input) = 0;
  virtual FrameFormat outputFormat() const = 0;
};

/**
 * @brief 图像叠加（时间戳/水印），原地修改帧
 */
class IOverlay {
 public:
  virtual ~IOverlay() = default;
  virtual Result<void> apply(FrameBuffer& frame) = 0;
};

/**
 * @brief 视频编码器
 */
class IVideoEncoder {
 public:
  virtual ~IVideoEncoder() = default;

  /**
   * @brief 编码一帧
   * @return 成功返回 EncodedFrame（可能为空表示编码器延迟 ErrorCode::Again）
   */
  virtual Result<EncodedFrame> encode(const FrameView& input) = 0;

  /** @brief 运行期重配置（取代旧的恒返回 true 的 setXxx） */
  virtual Result<void> reconfigure(const EncoderParams& params) = 0;

  /**
   * @brief 请求下一帧为关键帧
   * @note 必须线程安全：编排层可能从输出线程调用（如网络重连后请求 I 帧），
   *       而 encode() 运行在处理线程。实现应以原子标志承载请求。
   */
  virtual void requestKeyFrame() = 0;

  /**
   * @brief 故障恢复：以当前参数重建编码器内部状态
   *
   * encode() 返回 Recoverable 级错误（EncodeFailed）时由编排层调用。
   * 默认实现为无操作（无状态编码器无需恢复）；有状态实现应覆写为
   * 释放并重建底层编码上下文。恢复成功后编排层会请求关键帧。
   */
  virtual Result<void> reset() { return ok(); }
};

/**
 * @brief H264 NAL → RTP 打包器
 */
class IPacketizer {
 public:
  virtual ~IPacketizer() = default;
  /** @brief 提交一个编码帧（含一个或多个 NAL 单元） */
  virtual void submit(const EncodedFrame& frame) = 0;
  /** @brief 取出下一个 RTP 包，无更多时返回 nullopt */
  virtual std::optional<Packet> next() = 0;
};

/**
 * @brief 网络传输
 */
class ITransport {
 public:
  virtual ~ITransport() = default;
  virtual Result<size_t> send(const Packet& packet) = 0;
  virtual ConnectionState state() const = 0;

  /**
   * @brief 断线恢复：重建到远端的连接
   *
   * send() 返回 Recoverable 级错误（SendFailed/ConnectionFailed）后，
   * 编排层按退避策略调用；重连期间实时包被丢弃而非积压。
   * 默认实现返回 ConnectionFailed（不支持重连的传输将按重试预算耗尽处理）。
   */
  virtual Result<void> reconnect() {
    return makeError(ErrorCode::ConnectionFailed, "reconnect not supported by this transport");
  }
};

/**
 * @brief 末级字节汇聚端口：与 ITransport 平级的输出端口
 *
 * 未配置网络传输时，流水线末级字节（编码流 / RTP 包 / 原始帧）通过 IByteSink
 * 落地。具体实现（FileSink / NullSink）见 infra/file_sink.h。
 */
class IByteSink {
 public:
  virtual ~IByteSink() = default;
  virtual void write(const uint8_t* data, size_t size) = 0;
};

}  // namespace camera_toolkit
