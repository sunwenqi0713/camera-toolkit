/**
 * @file plan_resolution.cpp
 * @brief 执行计划推导实现
 */
#include "plan_resolution.h"

#include <string>

namespace camera_toolkit {
namespace detail {

Result<PipelinePlan> resolvePipelinePlan(const FrameFormat& actualSourceFormat, const PipelineSpec& spec) {
  if (!isValidFormat(actualSourceFormat)) {
    return makeError(ErrorCode::InvalidArgument, "source format: invalid negotiated format");
  }

  PipelinePlan plan;
  plan.input = actualSourceFormat;
  plan.needYuv = spec.enableEncode || spec.enableConvert;
  plan.encode = spec.enableEncode;
  plan.packetize = spec.enablePacketize;
  plan.network = spec.enableNetwork;
  plan.directFrameOutput = !spec.enableEncode;

  if (!plan.needYuv) {
    // 仅采集/原始输出：保持源格式与尺寸，不隐式叠加
    plan.output = actualSourceFormat;
    plan.convert = false;
    plan.overlay = false;
    return plan;
  }

  FrameFormat target{PixelFormat::YUV420, actualSourceFormat.width, actualSourceFormat.height};
  if (spec.targetSize) {
    if (spec.targetSize->width <= 0 || spec.targetSize->height <= 0) {
      return makeError(ErrorCode::InvalidArgument, "targetSize: width/height must be positive");
    }
    if ((spec.targetSize->width % 2) != 0 || (spec.targetSize->height % 2) != 0) {
      return makeError(ErrorCode::InvalidArgument, "targetSize: YUV420 requires even width and height");
    }
    target.width = spec.targetSize->width;
    target.height = spec.targetSize->height;
  }
  if (!isValidFormat(target)) {
    return makeError(ErrorCode::InvalidArgument, "targetSize: invalid target format");
  }

  plan.output = target;
  // 同格式但尺寸变化（如 YUV420P 1080p -> 720p）也必须缩放
  plan.convert = actualSourceFormat != target;
  plan.overlay = spec.enableOverlay;
  return plan;
}

}  // namespace detail
}  // namespace camera_toolkit
