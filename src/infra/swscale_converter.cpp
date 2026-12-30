/**
 * @file swscale_converter.cpp
 * @brief SwscaleConverter 的 PIMPL 实现（基于 FFmpeg swscale）
 *
 * 输入直接按 VideoFrameView 的平面布局（offset/stride/有效字节）读取，不要求紧凑排列；
 * 输出写入帧池帧，并按 ConverterParams.pad 生成带行尾填充的平面布局。
 */
#include "camera_toolkit/infra/swscale_converter.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <string>

#include "camera_toolkit/core/logger.h"
#include "pixfmt.h"

namespace camera_toolkit {

namespace {

/** @brief 校验输入帧视图的平面布局（格式已匹配后调用） */
bool validateInputLayout(const VideoFrameView& input, FrameFormat expected) {
  if (input.format != expected) return false;
  const std::size_t count = planeCountFor(expected.pixelFormat);
  if (count == 0 || input.planeCount != count) return false;
  for (std::size_t i = 0; i < count; ++i) {
    const PlaneView& p = input.planes[i];
    if (p.data == nullptr) return false;
    if (p.stride > static_cast<std::size_t>(INT_MAX)) return false;
    const std::size_t rowBytes = planeRowBytes(expected.pixelFormat, expected.width, i);
    const std::size_t rows = planeRows(expected.pixelFormat, expected.height, i);
    if (rows == 0 || rowBytes == 0) return false;
    if (p.stride < rowBytes) return false;
    if ((rows - 1) * p.stride + rowBytes > p.bytes) return false;
  }
  return true;
}

}  // namespace

class SwscaleConverter::Impl {
 public:
  SwsContext* swsCtx_ = nullptr;
  AVPixelFormat inAVFormat_ = AV_PIX_FMT_NONE;
  AVPixelFormat outAVFormat_ = AV_PIX_FMT_NONE;
  ConverterParams params_;
  std::shared_ptr<FramePool> pool_;
  FrameFormat inFormat_{};
  FrameFormat outFormat_{};
  std::array<PlaneLayout, kMaxFramePlanes> outLayout_{};
  std::size_t outTotalBytes_ = 0;

  ~Impl() {
    if (swsCtx_) sws_freeContext(swsCtx_);
    log::info("SwscaleConverter closed");
  }
};

Result<std::unique_ptr<SwscaleConverter>> SwscaleConverter::create(const ConverterParams& params,
                                                                   std::shared_ptr<FramePool> pool) {
  const AVPixelFormat inAVFormat = toAVPixelFormat(params.inPixelFormat);
  const AVPixelFormat outAVFormat = toAVPixelFormat(params.outPixelFormat);
  if (inAVFormat == AV_PIX_FMT_NONE || outAVFormat == AV_PIX_FMT_NONE) {
    return makeError(ErrorCode::UnsupportedFormat, "unsupported pixel format for swscale conversion");
  }
  if (!pool) {
    return makeError(ErrorCode::InvalidArgument, "converter requires an output frame pool");
  }
  if (params.pad < 0) {
    return makeError(ErrorCode::InvalidArgument, "converter pad must not be negative");
  }

  const FrameFormat inFormat{params.inPixelFormat, params.inWidth, params.inHeight};
  const FrameFormat outFormat{params.outPixelFormat, params.outWidth, params.outHeight};
  if (!isValidFormat(inFormat) || !isValidFormat(outFormat)) {
    return makeError(ErrorCode::InvalidArgument, "converter input/output format is invalid");
  }

  std::array<PlaneLayout, kMaxFramePlanes> outLayout{};
  std::size_t outTotalBytes = 0;
  if (!makePaddedLayout(outFormat, static_cast<std::size_t>(params.pad), outLayout, &outTotalBytes)) {
    return makeError(ErrorCode::InvalidArgument, "converter output layout calculation overflow");
  }
  if (pool->capacityBytes() < outTotalBytes) {
    return makeError(ErrorCode::InvalidArgument, "frame pool capacity smaller than destination frame size");
  }

  auto impl = std::make_unique<Impl>();
  impl->params_ = params;
  impl->pool_ = std::move(pool);
  impl->inAVFormat_ = inAVFormat;
  impl->outAVFormat_ = outAVFormat;
  impl->inFormat_ = inFormat;
  impl->outFormat_ = outFormat;
  impl->outLayout_ = outLayout;
  impl->outTotalBytes_ = outTotalBytes;

  impl->swsCtx_ = sws_getContext(params.inWidth, params.inHeight, inAVFormat, params.outWidth, params.outHeight,
                                 outAVFormat, SWS_BILINEAR, nullptr, nullptr, nullptr);
  if (!impl->swsCtx_) {
    return makeError(ErrorCode::ConvertFailed, "failed to create scale context");
  }

  log::info("SwscaleConverter opened");
  return std::unique_ptr<SwscaleConverter>(new SwscaleConverter(std::move(impl)));
}

SwscaleConverter::SwscaleConverter(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

SwscaleConverter::~SwscaleConverter() = default;

Result<FramePtr> SwscaleConverter::convert(const VideoFrameView& input) {
  Impl& d = *impl_;
  if (input.format != d.inFormat_) {
    return makeError(ErrorCode::InvalidArgument, "input frame format does not match converter input");
  }
  if (!validateInputLayout(input, d.inFormat_)) {
    return makeError(ErrorCode::InvalidArgument, "input frame plane layout is invalid");
  }

  FramePtr frame = d.pool_->acquireFor(d.params_.acquireTimeout);
  if (!frame) {
    return makeError(ErrorCode::OutOfBuffers, "frame pool exhausted");
  }

  frame->setFormat(d.outFormat_);
  if (!frame->setPlaneLayout(planeCountFor(d.outFormat_.pixelFormat), d.outLayout_)) {
    return makeError(ErrorCode::InvalidArgument, "output frame pool capacity is insufficient for layout");
  }
  frame->setSize(d.outTotalBytes_);

  const uint8_t* srcSlice[4] = {nullptr, nullptr, nullptr, nullptr};
  int srcStride[4] = {0, 0, 0, 0};
  uint8_t* dstSlice[4] = {nullptr, nullptr, nullptr, nullptr};
  int dstStride[4] = {0, 0, 0, 0};
  const std::size_t inPlanes = planeCountFor(d.inFormat_.pixelFormat);
  const std::size_t outPlanes = planeCountFor(d.outFormat_.pixelFormat);
  for (std::size_t i = 0; i < inPlanes; ++i) {
    srcSlice[i] = input.planes[i].data;
    srcStride[i] = static_cast<int>(input.planes[i].stride);
  }
  for (std::size_t i = 0; i < outPlanes; ++i) {
    dstSlice[i] = frame->data() + d.outLayout_[i].offset;
    dstStride[i] = static_cast<int>(d.outLayout_[i].stride);
  }

  const int written = sws_scale(d.swsCtx_, srcSlice, srcStride, 0, d.params_.inHeight, dstSlice, dstStride);
  if (written != d.params_.inHeight) {
    return makeError(ErrorCode::ConvertFailed, "sws_scale failed");
  }

  frame->setTime(input.time);
  frame->setCaptureSequence(input.captureSequence);
  return frame;
}

FrameFormat SwscaleConverter::outputFormat() const { return impl_->outFormat_; }

}  // namespace camera_toolkit
