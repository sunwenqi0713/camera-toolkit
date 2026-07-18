/**
 * @file types.h
 * @brief 领域层值类型：枚举、参数结构体、编码帧/RTP 包等
 *
 * 领域层零三方依赖，仅依赖 core。
 */
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "camera_toolkit/core/frame.h"
#include "camera_toolkit/core/time.h"

namespace camera_toolkit {

/**
 * @brief H264 NAL 单元类别（含参数集 SPS/PPS 与图像帧 I/P/B）
 */
enum class NalType { None = -1, SPS, PPS, I, P, B };

/**
 * @brief 传输协议类型
 */
enum class TransportType { UDP = 0, TCP };

/**
 * @brief 摄像头图像控制项（ISP：从采集职责中拆出）
 */
enum class CameraControlId { Brightness, Contrast, Saturation };

/**
 * @brief 网络连接状态
 */
enum class ConnectionState { Disconnected, Connecting, Connected, Failed };

/**
 * @brief 流水线生命周期状态
 */
enum class PipelineState { Configured, Running, Draining, Stopped, Faulted };

/**
 * @brief 图像控制参数范围
 */
struct ControlRange {
  int min = 0;
  int max = 0;
  int step = 0;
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
  Duration acquireTimeout{1000}; /**< 输出帧池获取超时：耗尽即返回 OutOfBuffers（背压，不阻塞处理线程） */
};

struct EncoderParams {
  int srcWidth = 640;
  int srcHeight = 480;
  int encWidth = 640;
  int encHeight = 480;
  int fps = 15;
  int bitrate = 1000;  /**< kbps，0 表示不做码率控制 */
  int gop = 12;
  bool chromaInterleave = false;
};

struct PacketizerParams {
  int maxPacketLength = 1400; /**< 应小于 MTU 1500 */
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
 * @brief 编码后的帧（拥有数据，可安全入队/跨线程）
 */
struct EncodedFrame {
  std::vector<uint8_t> data;
  NalType type = NalType::None;
  int64_t pts = 0;

  bool empty() const noexcept { return data.empty(); }
};

/**
 * @brief RTP 包（拥有数据）
 */
struct Packet {
  std::vector<uint8_t> data;
  bool marker = false; /**< RTP marker 位（一帧末包） */

  bool empty() const noexcept { return data.empty(); }
};

}  // namespace camera_toolkit
