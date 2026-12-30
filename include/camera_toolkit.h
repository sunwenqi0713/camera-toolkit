/**
 * @file camera_toolkit.h
 * @brief Camera Toolkit 主头文件（一次性引入全部公共 API）
 */
#pragma once

// 核心基础设施
#include "camera_toolkit/core/error.h"
#include "camera_toolkit/core/frame.h"
#include "camera_toolkit/core/latency.h"
#include "camera_toolkit/core/logger.h"
#include "camera_toolkit/core/retry.h"

// 领域层
#include "camera_toolkit/config.h"
#include "camera_toolkit/domain/interfaces.h"
#include "camera_toolkit/domain/types.h"

// 基础设施实现
#include "camera_toolkit/infra/bitmap_overlay.h"
#include "camera_toolkit/infra/ffmpeg_h264_encoder.h"
#include "camera_toolkit/infra/file_sink.h"
#include "camera_toolkit/infra/rtp_packetizer.h"
#include "camera_toolkit/infra/socket_transport.h"
#include "camera_toolkit/infra/swscale_converter.h"
#include "camera_toolkit/infra/system_clock.h"
#include "camera_toolkit/infra/v4l2_source.h"

// 应用层
#include "camera_toolkit/application/pipeline.h"
#include "camera_toolkit/application/pipeline_factory.h"
