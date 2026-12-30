/**
 * @file spec_validation.h
 * @brief 标准流水线配置的前置静态校验（内部接口，不安装）
 *
 * 仅检查不依赖设备/文件系统即可判定的配置约束；必须在创建帧池、打开设备、
 * 连接网络或创建输出文件之前调用，保证非法配置没有外部副作用。
 */
#pragma once

#include "camera_toolkit/application/pipeline_factory.h"
#include "camera_toolkit/core/error.h"

namespace camera_toolkit {
namespace detail {

/** @brief 校验标准流水线配置；失败返回 InvalidArgument 且 detail 指明冲突字段 */
Result<void> validateStandardSpec(const PipelineSpec& spec);

}  // namespace detail
}  // namespace camera_toolkit
