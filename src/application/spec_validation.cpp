/**
 * @file spec_validation.cpp
 * @brief 标准流水线配置的前置静态校验实现
 */
#include "spec_validation.h"

#include <cstdint>
#include <limits>
#include <string>

namespace camera_toolkit {
namespace detail {

namespace {

constexpr int kMaxDimension = 16384;
constexpr int kMaxPacketLength = 10 * 1024 - 14;  // RtpPacketizer 固定 10KB 输出缓冲扣除 FU-A 头
constexpr int kMaxRowPadding = 4096;              // 行尾对齐填充上限（调试/测试用）

Error invalid(const std::string& field, const std::string& reason) {
  return makeError(ErrorCode::InvalidArgument, field + ": " + reason);
}

bool isYuv420(PixelFormat f) { return f == PixelFormat::YUV420; }

bool isKnownPixelFormat(PixelFormat f) {
  switch (f) {
    case PixelFormat::YUYV:
    case PixelFormat::YUV420:
    case PixelFormat::RGB565:
    case PixelFormat::RGB24:
      return true;
    default:
      return false;
  }
}

/** @brief 校验一个图像格式的尺寸/奇偶约束，失败时通过 error 返回字段错误 */
bool checkFormat(const std::string& field, PixelFormat format, int width, int height, Error* error) {
  if (!isKnownPixelFormat(format)) {
    *error = invalid(field + ".pixelFormat", "unsupported pixel format");
    return false;
  }
  if (width <= 0 || height <= 0) {
    *error = invalid(field, "width/height must be positive");
    return false;
  }
  if (width > kMaxDimension || height > kMaxDimension) {
    *error = invalid(field, "width/height exceeds supported limit");
    return false;
  }
  // 校验宽高乘积与最宽格式（4 字节/像素上界）不溢出
  const uint64_t pixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
  if (pixels > std::numeric_limits<uint64_t>::max() / 4) {
    *error = invalid(field, "frame capacity calculation overflows");
    return false;
  }
  if (format == PixelFormat::YUYV && (width % 2) != 0) {
    *error = invalid(field + ".width", "YUYV requires even width");
    return false;
  }
  if (isYuv420(format) && ((width % 2) != 0 || (height % 2) != 0)) {
    *error = invalid(field, "YUV420 requires even width and height");
    return false;
  }
  return true;
}

bool parseIPv4(const std::string& s) {
  if (s.empty()) return false;
  int part = 0;
  int value = 0;
  int digits = 0;
  for (size_t i = 0; i <= s.size(); ++i) {
    if (i == s.size() || s[i] == '.') {
      if (digits == 0 || value > 255) return false;
      ++part;
      if (part > 4) return false;
      value = 0;
      digits = 0;
      continue;
    }
    const char c = s[i];
    if (c < '0' || c > '9') return false;
    value = value * 10 + (c - '0');
    ++digits;
    if (digits > 3) return false;
  }
  return part == 4;
}

}  // namespace

Result<void> validateStandardSpec(const PipelineSpec& spec) {
  Error err;

  // --- 采集源参数 ---
  if (spec.source.deviceName.empty()) {
    return invalid("source.deviceName", "device path must not be empty");
  }
  if (!checkFormat("source", spec.source.pixelFormat, spec.source.width, spec.source.height, &err)) {
    return err;
  }
  if (spec.source.frameRate <= 0) {
    return invalid("source.frameRate", "must be positive");
  }

  // --- 队列与容量 ---
  if (spec.pipeline.rawQueueDepth == 0) {
    return invalid("pipeline.rawQueueDepth", "must be greater than zero");
  }
  if (spec.pipeline.encodedQueueDepth == 0) {
    return invalid("pipeline.encodedQueueDepth", "must be greater than zero");
  }
  if (spec.pipeline.maxAccessUnitBytes == 0) {
    return invalid("pipeline.maxAccessUnitBytes", "must be greater than zero");
  }
  if (spec.pipeline.sourceStallTimeout.count() < 0) {
    return invalid("pipeline.sourceStallTimeout", "must not be negative");
  }

  const bool needYuv = spec.enableConvert || spec.enableEncode;

  // --- 目标尺寸 ---
  if (spec.targetSize) {
    if (!needYuv) {
      return invalid("targetSize", "requires enableConvert or enableEncode");
    }
    if (spec.targetSize->width <= 0 || spec.targetSize->height <= 0) {
      return invalid("targetSize", "width/height must be positive");
    }
    if (spec.targetSize->width > kMaxDimension || spec.targetSize->height > kMaxDimension) {
      return invalid("targetSize", "width/height exceeds supported limit");
    }
    if (needYuv && ((spec.targetSize->width % 2) != 0 || (spec.targetSize->height % 2) != 0)) {
      return invalid("targetSize", "YUV420 requires even width and height");
    }
  }

  // --- 转换参数 ---
  if (spec.converter.pad < 0 || spec.converter.pad > kMaxRowPadding) {
    return invalid("converter.pad", "must be in [0, " + std::to_string(kMaxRowPadding) + "]");
  }
  if (spec.enableConvert) {
    if (!checkFormat("converter", spec.converter.outPixelFormat, spec.converter.outWidth,
                     spec.converter.outHeight, &err)) {
      return err;
    }
    if (!checkFormat("converter.in", spec.converter.inPixelFormat, spec.converter.inWidth,
                     spec.converter.inHeight, &err)) {
      return err;
    }
  }

  // --- 编码参数 ---
  if (spec.enableEncode) {
    if (spec.encoder.fps <= 0) {
      return invalid("encoder.fps", "must be positive");
    }
    if (spec.encoder.bitrate < 0) {
      return invalid("encoder.bitrate", "must not be negative (unit: kbps)");
    }
    if (spec.encoder.gop < 0) {
      return invalid("encoder.gop", "must not be negative");
    }
    if (spec.encoder.srcWidth <= 0 || spec.encoder.srcHeight <= 0 || (spec.encoder.srcWidth % 2) != 0 ||
        (spec.encoder.srcHeight % 2) != 0) {
      return invalid("encoder.srcWidth/encoder.srcHeight", "must be positive even dimensions");
    }
    if (spec.encoder.encWidth <= 0 || spec.encoder.encHeight <= 0 || (spec.encoder.encWidth % 2) != 0 ||
        (spec.encoder.encHeight % 2) != 0) {
      return invalid("encoder.encWidth/encoder.encHeight", "must be positive even dimensions");
    }
  }

  // --- 叠加参数 ---
  if (spec.enableOverlay) {
    if (spec.overlay.startX < 0 || spec.overlay.startY < 0) {
      return invalid("overlay.startX/overlay.startY", "must not be negative");
    }
    if (spec.overlay.factor != 0 && spec.overlay.factor != 1) {
      return invalid("overlay.factor", "must be 0 (small) or 1 (big)");
    }
  }

  // --- 打包参数 ---
  if (spec.enablePacketize) {
    if (!spec.enableEncode) {
      return invalid("enablePacketize", "requires enableEncode (H.264 access units)");
    }
    if (spec.packetizer.maxPacketLength <= 0 ||
        spec.packetizer.maxPacketLength > kMaxPacketLength) {
      return invalid("packetizer.maxPacketLength",
                     "must be in [1, " + std::to_string(kMaxPacketLength) + "]");
    }
  }

  // --- 网络参数 ---
  if (spec.enableNetwork) {
    if (!parseIPv4(spec.transport.serverIP)) {
      return invalid("transport.serverIP", "must be a valid IPv4 address");
    }
    if (spec.transport.serverPort <= 0 || spec.transport.serverPort > 65535) {
      return invalid("transport.serverPort", "must be in [1, 65535]");
    }
    if (!spec.outputFile.empty()) {
      return invalid("outputFile", "mutually exclusive with enableNetwork");
    }
  }

  // --- 输出文件：仅检查与其它选项的组合 ---
  if (!spec.enableNetwork && spec.outputFile.empty() && !needYuv) {
    // 仅采集且无输出也是合法模式（丢弃），不视为错误
  }

  return ok();
}

}  // namespace detail
}  // namespace camera_toolkit
