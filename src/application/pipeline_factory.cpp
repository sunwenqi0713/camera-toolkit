/**
 * @file pipeline_factory.cpp
 * @brief 组合根实现：装配具体基础设施组件
 *
 * 装配前先做无副作用静态校验；打开采集源后按实际协商格式再次推导执行计划，
 * 任一后续组件失败时不会创建/截断输出文件（outputFile 最后创建）。
 */
#include "camera_toolkit/application/pipeline_factory.h"

#include <algorithm>
#include <stdexcept>
#include <string>

#include "camera_toolkit/core/logger.h"
#include "camera_toolkit/infra/bitmap_overlay.h"
#include "camera_toolkit/infra/ffmpeg_h264_encoder.h"
#include "camera_toolkit/infra/file_sink.h"
#include "camera_toolkit/infra/rtp_packetizer.h"
#include "camera_toolkit/infra/socket_transport.h"
#include "camera_toolkit/infra/swscale_converter.h"
#include "camera_toolkit/infra/system_clock.h"
#include "camera_toolkit/infra/v4l2_source.h"
#include "plan_resolution.h"
#include "spec_validation.h"

namespace camera_toolkit {

namespace {

/** @brief 源帧内存上界：w*h*4 可覆盖 YUYV/RGB24 及常见对齐填充 */
size_t sourceFrameBytes(const SourceParams& p) {
  return static_cast<size_t>(p.width) * static_cast<size_t>(p.height) * 4;
}

}  // namespace

Result<std::unique_ptr<Pipeline>> buildStandardPipeline(const PipelineSpec& config) {
  // 第一层：先做无副作用的静态校验：非法配置不得创建帧池、打开设备/网络/文件或截断已有文件
  if (auto valid = detail::validateStandardSpec(config); !valid) {
    return valid.error();
  }

  PipelineComponents comps;
  comps.clock = std::make_shared<SystemClock>();

  const std::size_t rawDepth = config.pipeline.rawQueueDepth;
  const std::size_t outDepth = config.pipeline.encodedQueueDepth;
  const bool directFrameOutput = !config.enableEncode;

  // --- 采集源 + 源帧池 ---
  // 直通模式下输出队列持有帧所有权，池容量必须容纳队列中驻留的帧，保证内存有界
  const std::size_t srcCount = rawDepth + 3 + (directFrameOutput ? outDepth : 0);
  auto srcPool = FramePool::create(sourceFrameBytes(config.source), srcCount);
  comps.pools.push_back(srcPool);

  auto srcRes = V4l2Source::create(config.source, srcPool);
  if (!srcRes) return srcRes.error();
  comps.source = std::move(srcRes).value();

  // 第二层：按设备实际协商格式推导计划（转换/叠加/编码/打包/网络/池容量）
  const FrameFormat actualFormat = comps.source->format();
  auto planRes = detail::resolvePipelinePlan(actualFormat, config);
  if (!planRes) return planRes.error();
  const detail::PipelinePlan& plan = planRes.value();

  // --- 色彩转换 + 转换帧池（仅在需要 YUV 且输入格式或尺寸不同时） ---
  if (plan.convert) {
    ConverterParams cvt = config.converter;
    cvt.inWidth = plan.input.width;
    cvt.inHeight = plan.input.height;
    cvt.inPixelFormat = plan.input.pixelFormat;
    cvt.outWidth = plan.output.width;
    cvt.outHeight = plan.output.height;
    cvt.outPixelFormat = plan.output.pixelFormat;
    cvt.overwrite = true;  // 标准工厂始终按推导结果覆盖

    const size_t convBytes = bytesForFrameWithPad(plan.output, static_cast<size_t>(cvt.pad));
    if (convBytes == 0) {
      return makeError(ErrorCode::InvalidArgument, "converter: invalid output layout or padding");
    }
    const std::size_t convCount = 3 + (plan.directFrameOutput ? outDepth : 0);
    auto convPool = FramePool::create(convBytes, convCount);
    comps.pools.push_back(convPool);

    auto cvtRes = SwscaleConverter::create(cvt, convPool);
    if (!cvtRes) return cvtRes.error();
    comps.converter = std::move(cvtRes).value();
  }

  // --- 时间戳叠加（作用在最终 YUV 帧上：有转换时为输出尺寸，否则为实际尺寸） ---
  if (plan.overlay) {
    OverlayParams ov = config.overlay;
    ov.videoWidth = plan.output.width;
    comps.overlay = std::make_unique<BitmapOverlay>(ov, comps.clock);
  }

  // --- 编码器（输入尺寸跟随推导后的最终帧尺寸） ---
  if (plan.encode) {
    EncoderParams enc = config.encoder;
    enc.srcWidth = plan.output.width;
    enc.srcHeight = plan.output.height;
    enc.encWidth = plan.output.width;
    enc.encHeight = plan.output.height;
    auto encRes = FfmpegH264Encoder::create(enc);
    if (!encRes) return encRes.error();
    comps.encoder = std::move(encRes).value();
  }

  // --- RTP 打包器 ---
  if (plan.packetize) {
    try {
      comps.packetizer = std::make_unique<RtpPacketizer>(config.packetizer);
    } catch (const std::invalid_argument& e) {
      return makeError(ErrorCode::InvalidArgument, e.what());
    }
  }

  // --- 网络传输 ---
  if (plan.network) {
    auto txRes = SocketTransport::create(config.transport);
    if (!txRes) return txRes.error();
    comps.transport = std::move(txRes).value();
  }

  // --- 末级落地 sink（最后创建，避免前序失败时截断已有文件） ---
  if (!config.outputFile.empty()) {
    auto sinkRes = FileSink::create(config.outputFile);
    if (!sinkRes) return sinkRes.error();
    comps.sink = std::move(sinkRes).value();
  } else {
    comps.sink = std::make_shared<NullSink>();
  }

  log::info("Pipeline assembled (input=" + std::to_string(static_cast<int>(plan.input.pixelFormat)) + "x" +
            std::to_string(plan.input.width) + "x" + std::to_string(plan.input.height) + ", output=" +
            std::to_string(plan.output.width) + "x" + std::to_string(plan.output.height) +
            ", convert=" + std::to_string(plan.convert) + ", overlay=" + std::to_string(plan.overlay) +
            ", encode=" + std::to_string(plan.encode) + ", packetize=" + std::to_string(plan.packetize) +
            ", network=" + std::to_string(plan.network) + ")");

  return std::make_unique<Pipeline>(std::move(comps), config.pipeline);
}

}  // namespace camera_toolkit
