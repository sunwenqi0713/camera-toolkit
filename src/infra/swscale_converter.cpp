/**
 * @file swscale_converter.cpp
 * @brief SwscaleConverter 的 PIMPL 实现（基于 FFmpeg swscale）
 */
#include "camera_toolkit/infra/swscale_converter.h"

#include <cstring>
#include <string>

#include "camera_toolkit/core/logger.h"
#include "pixfmt.h"

namespace camera_toolkit {

/**
 * @brief SwscaleConverter 的 PIMPL 实现
 *
 * 持有 swscale 上下文与源帧/源缓冲；目标帧内存由帧池提供，故仅缓存目标格式与
 * 尺寸信息，转换时把帧池帧的内存作为 sws_scale 的目标平面。
 */
class SwscaleConverter::Impl {
 public:
  SwsContext* swsCtx_ = nullptr;                /**< swscale 缩放上下文 */
  AVFrame* srcFrame_ = nullptr;                 /**< 源帧（描述输入平面布局） */
  uint8_t* srcBuffer_ = nullptr;                /**< 源缓冲区（承接输入拷贝） */
  int srcBufferSize_ = 0;                       /**< 源缓冲区字节数 */
  int dstBufferSize_ = 0;                       /**< 目标帧字节数 */
  AVPixelFormat inAVFormat_ = AV_PIX_FMT_NONE;  /**< 输入 FFmpeg 格式 */
  AVPixelFormat outAVFormat_ = AV_PIX_FMT_NONE; /**< 输出 FFmpeg 格式 */
  ConverterParams params_;                      /**< 转换参数 */
  std::shared_ptr<FramePool> pool_;             /**< 输出帧池 */

  Impl() = default;

  /**
   * @brief 析构：按分配逆序释放 FFmpeg 资源
   */
  ~Impl() {
    if (srcBuffer_) av_free(srcBuffer_);
    if (srcFrame_) av_frame_free(&srcFrame_);
    if (swsCtx_) sws_freeContext(swsCtx_);

    log::info("SwscaleConverter closed");
  }
};

// ============================================================================
// 工厂与公共接口实现
// ============================================================================

Result<std::unique_ptr<SwscaleConverter>> SwscaleConverter::create(const ConverterParams& params,
                                                                   std::shared_ptr<FramePool> pool) {
  const AVPixelFormat inAVFormat = toAVPixelFormat(params.inPixelFormat);
  const AVPixelFormat outAVFormat = toAVPixelFormat(params.outPixelFormat);

  if (inAVFormat == AV_PIX_FMT_NONE || outAVFormat == AV_PIX_FMT_NONE) {
    return makeError(ErrorCode::UnsupportedFormat, "unsupported pixel format for swscale conversion");
  }

  auto impl = std::make_unique<Impl>();
  impl->params_ = params;
  impl->pool_ = std::move(pool);
  impl->inAVFormat_ = inAVFormat;
  impl->outAVFormat_ = outAVFormat;

  // 创建缩放上下文
  impl->swsCtx_ = sws_getContext(params.inWidth, params.inHeight, inAVFormat, params.outWidth, params.outHeight,
                                 outAVFormat, SWS_BILINEAR, nullptr, nullptr, nullptr);
  if (!impl->swsCtx_) {
    return makeError(ErrorCode::ConvertFailed, "failed to create scale context");
  }

  // 分配源帧（析构 impl 时会自动回收上面已分配的 swsCtx_）
  impl->srcFrame_ = av_frame_alloc();
  if (!impl->srcFrame_) {
    return makeError(ErrorCode::ConvertFailed, "failed to allocate source frame");
  }

  impl->srcBufferSize_ = av_image_get_buffer_size(inAVFormat, params.inWidth, params.inHeight, 1);
  impl->srcBuffer_ = static_cast<uint8_t*>(av_malloc(impl->srcBufferSize_));
  if (!impl->srcBuffer_) {
    return makeError(ErrorCode::ConvertFailed, "failed to allocate source buffer");
  }

  av_image_fill_arrays(impl->srcFrame_->data, impl->srcFrame_->linesize, impl->srcBuffer_, inAVFormat, params.inWidth,
                       params.inHeight, 1);

  // 目标缓冲区来自帧池，此处仅计算所需字节数并校验池容量
  impl->dstBufferSize_ = av_image_get_buffer_size(outAVFormat, params.outWidth, params.outHeight, 1);

  if (impl->pool_->capacityBytes() < static_cast<size_t>(impl->dstBufferSize_)) {
    return makeError(ErrorCode::InvalidArgument, "frame pool capacity smaller than destination frame size");
  }

  log::info("SwscaleConverter opened");

  // 私有构造，无法用 make_unique
  return std::unique_ptr<SwscaleConverter>(new SwscaleConverter(std::move(impl)));
}

SwscaleConverter::SwscaleConverter(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

SwscaleConverter::~SwscaleConverter() = default;

Result<FramePtr> SwscaleConverter::convert(const FrameView& input) {
  Impl& d = *impl_;

  // 只要求输入不小于紧凑尺寸；容忍 V4L2 sizeimage 的尾部对齐填充，仅取所需字节。
  if (static_cast<int>(input.size) < d.srcBufferSize_) {
    return makeError(ErrorCode::InvalidArgument, "input too small: need " + std::to_string(d.srcBufferSize_) +
                                                     ", got " + std::to_string(input.size));
  }

  std::memcpy(d.srcBuffer_, input.data, static_cast<size_t>(d.srcBufferSize_));

  // 从帧池获取输出帧（带超时：与采集侧一致的背压语义，池空/关闭/超时返回 nullptr，
  // 避免处理线程无限阻塞；上层按 OutOfBuffers（Transient）丢帧重试）
  FramePtr frame = d.pool_->acquireFor(d.params_.acquireTimeout);
  if (!frame) {
    return makeError(ErrorCode::OutOfBuffers, "frame pool exhausted");
  }

  // 目标平面指针本次转换绑定到帧池帧内存（内存跨帧复用，可接受）
  uint8_t* dstData[4] = {nullptr, nullptr, nullptr, nullptr};
  int dstLinesize[4] = {0, 0, 0, 0};
  av_image_fill_arrays(dstData, dstLinesize, frame->data(), d.outAVFormat_, d.params_.outWidth, d.params_.outHeight, 1);

  sws_scale(d.swsCtx_, d.srcFrame_->data, d.srcFrame_->linesize, 0, d.params_.inHeight, dstData, dstLinesize);

  frame->setSize(static_cast<size_t>(d.dstBufferSize_));
  frame->setFormat(outputFormat());
  frame->setPts(input.pts);

  return frame;
}

FrameFormat SwscaleConverter::outputFormat() const {
  return FrameFormat{impl_->params_.outPixelFormat, impl_->params_.outWidth, impl_->params_.outHeight};
}

}  // namespace camera_toolkit
