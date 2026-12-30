/**
 * @file pixfmt.h
 * @brief 内部像素格式映射：camera_toolkit ↔ V4L2 ↔ FFmpeg
 *
 * 仅供基础设施层 .cpp 使用（拉入 FFmpeg / V4L2 头，不对外暴露）。
 */
#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <linux/videodev2.h>

#include "camera_toolkit/core/frame.h"

namespace camera_toolkit {

/** @brief camera_toolkit → V4L2 fourcc */
inline uint32_t toV4L2Format(PixelFormat format) {
  switch (format) {
    case PixelFormat::YUYV: return V4L2_PIX_FMT_YUYV;
    case PixelFormat::YUV420: return V4L2_PIX_FMT_YUV420;
    case PixelFormat::RGB565: return V4L2_PIX_FMT_RGB565;
    case PixelFormat::RGB24: return V4L2_PIX_FMT_RGB24;
    default: return V4L2_PIX_FMT_YUYV;
  }
}

/** @brief V4L2 fourcc → camera_toolkit；不支持返回 PixelFormat::Unknown */
inline PixelFormat fromV4L2Format(uint32_t fourcc) {
  switch (fourcc) {
    case V4L2_PIX_FMT_YUYV: return PixelFormat::YUYV;
    case V4L2_PIX_FMT_YUV420: return PixelFormat::YUV420;
    case V4L2_PIX_FMT_RGB565: return PixelFormat::RGB565;
    case V4L2_PIX_FMT_RGB24: return PixelFormat::RGB24;
    default: return PixelFormat::Unknown;
  }
}

/** @brief camera_toolkit → FFmpeg AVPixelFormat；不支持返回 AV_PIX_FMT_NONE */
inline AVPixelFormat toAVPixelFormat(PixelFormat format) {
  switch (format) {
    case PixelFormat::YUV420: return AV_PIX_FMT_YUV420P;
    case PixelFormat::YUYV: return AV_PIX_FMT_YUYV422;
    case PixelFormat::RGB565: return AV_PIX_FMT_RGB565LE;
    case PixelFormat::RGB24: return AV_PIX_FMT_RGB24;
    default: return AV_PIX_FMT_NONE;
  }
}

}  // namespace camera_toolkit
