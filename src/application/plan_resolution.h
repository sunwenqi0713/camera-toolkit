/**
 * @file plan_resolution.h
 * @brief 根据实际采集格式与配置推导执行计划（内部接口，不安装）
 */
#pragma once

#include "camera_toolkit/application/pipeline_factory.h"
#include "camera_toolkit/core/error.h"

namespace camera_toolkit {
namespace detail {

struct PipelinePlan {
  FrameFormat input{};   /**< 源协商后的实际格式 */
  FrameFormat output{};  /**< 转换/编码后的目标格式（需要 YUV 时为 YUV420P） */
  bool needYuv = false;
  bool convert = false;   /**< 是否需要转换器：输入格式不同或任一尺寸不同 */
  bool overlay = false;   /**< 是否挂接叠加器 */
  bool encode = false;
  bool packetize = false;
  bool network = false;
  bool directFrameOutput = false; /**< 不编码：输出队列承载原始/转换帧所有权 */
};

/**
 * @brief 推导标准流水线执行计划
 *
 * 转换条件：输入格式与所需格式（YUV420P）不同，或任一尺寸不同。
 * 未指定 targetSize 时目标尺寸沿用实际输入尺寸。
 */
Result<PipelinePlan> resolvePipelinePlan(const FrameFormat& actualSourceFormat, const PipelineSpec& spec);

}  // namespace detail
}  // namespace camera_toolkit
