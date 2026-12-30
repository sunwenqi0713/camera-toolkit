/**
 * @file types.h
 * @brief 领域层值类型：枚举、参数结构体、访问单元/RTP 包等
 *
 * 领域层零三方依赖，仅依赖 core。
 */
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "camera_toolkit/core/frame.h"
#include "camera_toolkit/core/time.h"

namespace camera_toolkit {

/**
 * @brief 传输协议类型
 */
enum class TransportType { UDP = 0, TCP };

/**
 * @brief 摄像头图像控制项
 */
enum class CameraControlId { Brightness, Contrast, Saturation };

/**
 * @brief 网络连接状态
 */
enum class ConnectionState { Disconnected, Connecting, Connected, Failed };

/**
 * @brief 流水线生命周期状态
 */
enum class PipelineState { Configured, Starting, Running, Draining, Stopping, Stopped, Faulted };

/**
 * @brief 图像控制参数范围
 */
struct ControlRange {
  int min = 0;
  int max = 0;
  int step = 0;
};

/** @brief 输出目标尺寸（缩放目标） */
struct OutputSize {
  int width = 0;
  int height = 0;

  bool operator==(const OutputSize& o) const { return width == o.width && height == o.height; }
  bool operator!=(const OutputSize& o) const { return !(*this == o); }
};

// ---------------------------------------------------------------------------
// 参数结构体
// ---------------------------------------------------------------------------

struct SourceParams {
  std::string deviceName = "/dev/video0";
  int width = 640;
  int height = 480;
  PixelFormat pixelFormat = PixelFormat::YUYV;
  int frameRate = 15;
};

struct ConverterParams {
  int inWidth = 640;
  int inHeight = 480;
  PixelFormat inPixelFormat = PixelFormat::YUYV;
  int outWidth = 640;
  int outHeight = 480;
  PixelFormat outPixelFormat = PixelFormat::YUV420;
  Duration acquireTimeout{1000};   /**< 输出帧池获取超时：耗尽返回 OutOfBuffers */
  bool overwrite = true;          /**< 兼容字段：标准工厂始终覆盖为推导结果 */
  int pad = 0;                    /**< 输出平面行尾对齐填充字节（0=紧凑；仅测试/调试用） */
};

struct EncoderParams {
  int srcWidth = 640;
  int srcHeight = 480;
  int encWidth = 640;
  int encHeight = 480;
  int fps = 15;
  int bitrate = 1000;        /**< kbps，0 表示不做码率控制 */
  int gop = 12;
  bool chromaInterleave = false;
  bool repeatParameterSets = true; /**< 每个 IDR 前输出匹配的 SPS/PPS */
  std::size_t maxAccessUnitBytes = 8 * 1024 * 1024; /**< 单 AU 字节上限（适配器累积/输出时检查） */
};

struct PacketizerParams {
  int maxPacketLength = 1400; /**< 单包有效载荷上限（字节，不含 RTP/FU 头），应小于 MTU 1500 */
  uint32_t ssrc = 1234;
};

struct TransportParams {
  TransportType type = TransportType::UDP;
  std::string serverIP;
  int serverPort = 0;
};

struct OverlayParams {
  int startX = 10;
  int startY = 10;
  int videoWidth = 640;
  int factor = 0; /**< 文字大小：0=小, 1=大 */
};

// ---------------------------------------------------------------------------
// 数据载体（拥有型，跨线程安全）
// ---------------------------------------------------------------------------

/**
 * @brief 一个完整的编码访问单元（Access Unit）：一张完整图像对应的 Annex B 码流
 *
 * 允许多个 NAL（如 SPS + PPS + IDR）。时间与采集序号随数据从采集侧传递到输出侧，
 * 用于媒体时间换算与网络恢复时过滤旧数据。
 */
struct AccessUnit {
  std::vector<std::uint8_t> annexB;
  MediaTime time{};
  std::uint64_t captureSequence = 0;
  std::optional<std::int64_t> dts;
  bool idr = false;
  bool selfContained = false; /**< 已包含匹配的 SPS/PPS + IDR，可独立开始解码 */

  bool empty() const noexcept { return annexB.empty(); }
};

/**
 * @brief 输出队列元素：原始帧所有权（直通输出）或完整编码访问单元
 */
using OutputItem = std::variant<FramePtr, AccessUnit>;

/**
 * @brief RTP 包（拥有数据）
 */
struct Packet {
  std::vector<std::uint8_t> data;
  bool marker = false; /**< RTP marker 位（一个 AU 的最后一个包） */

  bool empty() const noexcept { return data.empty(); }
};

}  // namespace camera_toolkit
