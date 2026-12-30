/**
 * @file interfaces.h
 * @brief 领域层纯接口：视频源/转换/叠加/编码/打包/传输/字节汇聚
 *
 * 所有接口零三方依赖，基础设施层提供实现，应用层面向接口编排。
 * 输出统一使用同步 emit：后端不得保存回调，可调用零次、一次或多次；
 * 回调返回错误时立即停止生产并原样向上传递。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

#include "camera_toolkit/core/error.h"
#include "camera_toolkit/core/frame.h"
#include "camera_toolkit/core/time.h"
#include "camera_toolkit/domain/types.h"

namespace camera_toolkit {

/** @brief 编码器同步输出回调（拥有型 AU 以右值移交） */
using EmitAu = std::function<Result<void>(AccessUnit&&)>;
/** @brief 流水线输出队列提交回调（原始帧所有权或完整 AU） */
using EmitItem = std::function<Result<void>(OutputItem&&)>;
/** @brief 打包器同步输出回调（Packet 引用仅在回调内有效） */
using EmitPacket = std::function<Result<void>(const Packet&)>;

/**
 * @brief 时钟抽象（注入以使时间戳可确定性测试）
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
   * @brief 获取下一帧（拥有型）
   * @param timeout 等待超时
   * @return 成功返回 FramePtr；无数据返回 Timeout；错误返回对应码
   */
  virtual Result<FramePtr> nextFrame(Duration timeout) = 0;

  /** @brief 实际采集帧格式（打开设备后协商得到） */
  virtual FrameFormat format() const = 0;

  /**
   * @brief 故障恢复：释放并重新获取底层资源，成功后可直接继续 nextFrame
   * @param deadline 本次操作截止时间；超时返回 Timeout
   *
   * 调用成功只表示进入验证期，不代表已恢复交付；首个合法新帧才表示源恢复。
   */
  virtual Result<void> reset(Deadline deadline) = 0;

  /**
   * @brief 唤醒正在进行的 nextFrame/reset 等待（幂等、可从任意线程调用，不抛异常）
   *
   * 不关闭设备、不释放资源；调用后 nextFrame 返回 Cancelled/Timeout/DeviceError 之一。
   */
  virtual void cancel() noexcept = 0;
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
  /** @brief 按输入帧的平面布局转换，输出拥有型帧（保持时间与采集序号） */
  virtual Result<FramePtr> convert(const VideoFrameView& input) = 0;
  virtual FrameFormat outputFormat() const = 0;
};

/**
 * @brief 图像叠加（时间戳/水印），原地修改独占帧
 */
class IOverlay {
 public:
  virtual ~IOverlay() = default;
  virtual Result<void> apply(FrameBuffer& frame) = 0;
};

/**
 * @brief 视频编码器：同步 emit 输出完整访问单元，支持流结束排空
 */
class IVideoEncoder {
 public:
  virtual ~IVideoEncoder() = default;

  /**
   * @brief 送入一帧并输出零至多个完整 AU
   *
   * 后端内部处理 EAGAIN：先取尽可用输出再重送输入；无输出也是成功。
   * 已进入排空态后拒绝普通输入，直至显式 reset()。
   */
  virtual Result<void> encode(const VideoFrameView& frame, const EmitAu& emit) = 0;

  /**
   * @brief 流结束排空：送入空帧并取包直至 EOF，所有尾帧经 emit 输出
   */
  virtual Result<void> drain(const EmitAu& emit) = 0;

  /**
   * @brief 故障恢复：以当前参数重建编码器内部状态
   *
   * 重建成功只表示进入验证期；收到含有效参数集的 IDR 后才算恢复交付。
   */
  virtual Result<void> reset() = 0;

  /** @brief 请求下一帧为关键帧（线程安全：仅置原子标志） */
  virtual void requestKeyFrame() noexcept = 0;
};

/**
 * @brief 访问单元 → RTP 包打包器（同步 emit）
 */
class IPacketizer {
 public:
  virtual ~IPacketizer() = default;

  /**
   * @brief 打包一个完整访问单元；每个包经 emit 输出
   * @return 解析错误、容量不足或 emit 失败返回错误
   */
  virtual Result<void> packetize(const AccessUnit& au, const EmitPacket& emit) = 0;
};

/**
 * @brief 网络传输：带截止时间与取消
 */
class ITransport {
 public:
  virtual ~ITransport() = default;

  /** @brief 发送一个完整包；超时/取消/对端关闭返回错误 */
  virtual Result<void> send(const Packet& packet, Deadline end) = 0;

  /** @brief 在截止时间内重建到远端的连接 */
  virtual Result<void> reconnect(Deadline end) = 0;

  /** @brief 唤醒阻塞中的 connect/send（幂等，不关闭 fd、不抛异常） */
  virtual void cancel() noexcept = 0;

  virtual ConnectionState state() const = 0;
};

/**
 * @brief 末级字节汇聚端口：文件或丢弃
 */
class IByteSink {
 public:
  virtual ~IByteSink() = default;

  virtual Result<void> write(const std::uint8_t* data, std::size_t size) = 0;

  /** @brief 显式刷新并关闭；失败返回错误（析构仅兜底清理） */
  virtual Result<void> finish() = 0;
};

}  // namespace camera_toolkit
