/**
 * @file pipeline_factory.cpp
 * @brief 组合根实现：装配具体基础设施组件
 */
#include "camera_toolkit/application/pipeline_factory.h"

#include <algorithm>

#include "camera_toolkit/core/logger.h"
#include "camera_toolkit/infra/bitmap_overlay.h"
#include "camera_toolkit/infra/ffmpeg_h264_encoder.h"
#include "camera_toolkit/infra/file_sink.h"
#include "camera_toolkit/infra/rtp_packetizer.h"
#include "camera_toolkit/infra/socket_transport.h"
#include "camera_toolkit/infra/swscale_converter.h"
#include "camera_toolkit/infra/system_clock.h"
#include "camera_toolkit/infra/v4l2_source.h"

namespace camera_toolkit {

namespace {

/** @brief 源帧内存上界：w*h*4 可覆盖 YUYV/RGB24 及常见对齐填充 */
size_t sourceFrameBytes(const SourceParams& p) {
  return static_cast<size_t>(p.width) * static_cast<size_t>(p.height) * 4;
}

}  // namespace

Result<std::unique_ptr<Pipeline>> buildStandardPipeline(const PipelineSpec& config) {
  PipelineComponents comps;
  comps.clock = std::make_shared<SystemClock>();

  const bool needYuv = config.enableEncode || config.enableConvert;
  const bool sourceIsYuv420 = config.source.pixelFormat == PixelFormat::YUV420;
  const bool attachConverter = needYuv && !sourceIsYuv420;
  const bool attachOverlay = needYuv && config.enableOverlay;

  // --- 采集源 + 源帧池 ---
  auto srcPool = FramePool::create(sourceFrameBytes(config.source),
                                   config.pipeline.rawQueueDepth + 3);
  comps.pools.push_back(srcPool);

  auto srcRes = V4l2Source::create(config.source, srcPool);
  if (!srcRes) return srcRes.error();
  comps.source = std::move(srcRes).value();

  // --- 色彩转换 + 转换帧池（仅在需要 YUV 且源非 YUV420 时） ---
  if (attachConverter) {
    ConverterParams cvt = config.converter;
    cvt.inPixelFormat = config.source.pixelFormat;
    cvt.inWidth = config.source.width;
    cvt.inHeight = config.source.height;
    cvt.outPixelFormat = PixelFormat::YUV420;

    const size_t convBytes = std::max<size_t>(bytesForFrame({cvt.outPixelFormat, cvt.outWidth, cvt.outHeight}),
                                              static_cast<size_t>(cvt.outWidth) * cvt.outHeight * 2);
    auto convPool = FramePool::create(convBytes, 4);
    comps.pools.push_back(convPool);

    auto cvtRes = SwscaleConverter::create(cvt, convPool);
    if (!cvtRes) return cvtRes.error();
    comps.converter = std::move(cvtRes).value();
  }

  // --- 时间戳叠加 ---
  if (attachOverlay) {
    // 关键：videoWidth 必须等于叠加时帧的实际宽度（否则行跨距错误 → 错位甚至越界写）。
    // 叠加作用在转换后的帧上：有转换时为 outWidth，否则为源宽度。
    OverlayParams ov = config.overlay;
    ov.videoWidth = attachConverter ? config.converter.outWidth : config.source.width;
    comps.overlay = std::make_unique<BitmapOverlay>(ov, comps.clock);
  }

  // --- 编码器 ---
  if (config.enableEncode) {
    auto encRes = FfmpegH264Encoder::create(config.encoder);
    if (!encRes) return encRes.error();
    comps.encoder = std::move(encRes).value();
  }

  // --- RTP 打包器 ---
  if (config.enablePacketize) {
    comps.packetizer = std::make_unique<RtpPacketizer>(config.packetizer, comps.clock);
  }

  // --- 网络传输 ---
  if (config.enableNetwork) {
    auto txRes = SocketTransport::create(config.transport);
    if (!txRes) return txRes.error();
    comps.transport = std::move(txRes).value();
  }

  // --- 末级落地 sink ---
  if (!config.outputFile.empty()) {
    auto sinkRes = FileSink::create(config.outputFile);
    if (!sinkRes) return sinkRes.error();
    comps.sink = std::move(sinkRes).value();
  } else {
    comps.sink = std::make_shared<NullSink>();
  }

  log::info("Pipeline assembled (convert=" + std::to_string(attachConverter) + ", encode=" +
            std::to_string(config.enableEncode) + ", packetize=" + std::to_string(config.enablePacketize) +
            ", network=" + std::to_string(config.enableNetwork) + ")");

  return std::make_unique<Pipeline>(std::move(comps), config.pipeline);
}

}  // namespace camera_toolkit
