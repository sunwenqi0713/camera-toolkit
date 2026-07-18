/**
 * @file ffmpeg_h264_encoder.cpp
 * @brief FfmpegH264Encoder 的 PIMPL 实现（基于 FFmpeg libavcodec / libx264）
 */
#include "camera_toolkit/infra/ffmpeg_h264_encoder.h"

#include <atomic>
#include <cstring>
#include <string>

#include "infra/pixfmt.h"
#include "camera_toolkit/core/logger.h"

namespace camera_toolkit {

/**
 * @brief FfmpegH264Encoder 的 PIMPL 实现体
 *
 * 持有全部 FFmpeg 资源（编解码器上下文/帧/包/输入缓冲区），
 * 生命周期由 unique_ptr 管理，析构自动释放。
 */
class FfmpegH264Encoder::Impl {
 public:
  Impl() = default;

  /**
   * @brief 析构：释放全部 FFmpeg 资源
   */
  ~Impl() {
    freeResources();
    log::info("FfmpegH264Encoder closed");
  }

  /**
   * @brief 初始化编码器全过程
   * @param params 编码参数
   * @return 成功返回 ok()；任一步骤失败释放已分配资源并返回 CodecInitFailed
   *
   * @note 移植自旧 Encoder::Impl 构造函数，将抛异常改写为 Result 返回；
   *       任一步骤失败均释放已分配的部分资源，保证无泄漏。
   */
  Result<void> init(const EncoderParams& params) {
    params_ = params;

    // 查找编码器
    codec_ = avcodec_find_encoder(AV_CODEC_ID_H264);
    if (!codec_) {
      return makeError(ErrorCode::CodecInitFailed, "H264 codec not found");
    }

    // 分配编码上下文
    ctx_ = avcodec_alloc_context3(codec_);
    if (!ctx_) {
      return makeError(ErrorCode::CodecInitFailed, "Could not allocate video codec context");
    }

    // 配置编码器
    ctx_->bit_rate = params_.bitrate * 1000;  // kbps → bps
    ctx_->width = params_.srcWidth;
    ctx_->height = params_.srcHeight;
    ctx_->time_base = AVRational{1, params_.fps};
    ctx_->framerate = AVRational{params_.fps, 1};
    ctx_->gop_size = params_.gop;
    ctx_->max_b_frames = 1;
    ctx_->pix_fmt = AV_PIX_FMT_YUV420P;

    // 设置低延迟选项
    av_opt_set(ctx_->priv_data, "preset", "ultrafast", 0);
    av_opt_set(ctx_->priv_data, "tune", "zerolatency", 0);
    av_opt_set(ctx_->priv_data, "x264opts", "no-mbtree:sliced-threads:sync-lookahead=0", 0);

    // 打开编码器
    if (avcodec_open2(ctx_, codec_, nullptr) < 0) {
      avcodec_free_context(&ctx_);
      return makeError(ErrorCode::CodecInitFailed, "Could not open codec");
    }

    // 分配帧
    frame_ = av_frame_alloc();
    if (!frame_) {
      avcodec_free_context(&ctx_);
      return makeError(ErrorCode::CodecInitFailed, "Could not allocate video frame");
    }

    frame_->format = ctx_->pix_fmt;
    frame_->width = ctx_->width;
    frame_->height = ctx_->height;

    inBufferSize_ = av_image_get_buffer_size(AV_PIX_FMT_YUV420P, params_.srcWidth, params_.srcHeight, 1);
    inBuffer_ = static_cast<uint8_t*>(av_malloc(inBufferSize_));
    if (!inBuffer_) {
      av_frame_free(&frame_);
      avcodec_free_context(&ctx_);
      return makeError(ErrorCode::CodecInitFailed, "Could not allocate input buffer");
    }

    av_image_fill_arrays(frame_->data, frame_->linesize, inBuffer_, AV_PIX_FMT_YUV420P, params_.srcWidth,
                         params_.srcHeight, 1);

    // 初始化数据包
    packet_ = av_packet_alloc();
    if (!packet_) {
      av_free(inBuffer_);
      inBuffer_ = nullptr;
      av_frame_free(&frame_);
      avcodec_free_context(&ctx_);
      return makeError(ErrorCode::CodecInitFailed, "Could not allocate packet");
    }

    log::info("FfmpegH264Encoder opened");
    return ok();
  }

  /**
   * @brief 编码一帧
   * @param input 只读输入视图（YUV420P，字节数须等于内部缓冲区大小）
   * @return 拥有型 EncodedFrame；编码器暂无输出返回 ErrorCode::Again
   */
  Result<EncodedFrame> encode(const FrameView& input) {
    if (!ctx_) {
      // reset() 失败后的中间态：等待下一次恢复尝试
      return makeError(ErrorCode::EncodeFailed, "encoder not initialized");
    }

    // 只要求输入不小于所需字节；容忍源帧的尾部对齐填充，仅取所需字节。
    if (static_cast<int>(input.size) < inBufferSize_) {
      return makeError(ErrorCode::InvalidArgument, "input too small: need " + std::to_string(inBufferSize_) +
                                                       ", got " + std::to_string(input.size));
    }

    // 复制输入到帧缓冲区
    std::memcpy(inBuffer_, input.data, static_cast<size_t>(inBufferSize_));

    // 时间戳：外部提供（>=0，含合法的首帧 pts=0）则沿用，否则内部自增计数
    frame_->pts = (input.pts >= 0) ? input.pts : frameCounter_++;

    // 消费关键帧请求（原子标志：requestKeyFrame 可能来自其他线程）
    if (keyFrameRequested_.exchange(false, std::memory_order_acq_rel)) {
      frame_->pict_type = AV_PICTURE_TYPE_I;
      frame_->key_frame = 1;
    }

    // 发送帧到编码器
    int ret = avcodec_send_frame(ctx_, frame_);

    // 重置关键帧标志（仅对本帧生效，避免影响后续帧）
    frame_->pict_type = AV_PICTURE_TYPE_NONE;
    frame_->key_frame = 0;

    if (ret < 0) {
      return makeError(ErrorCode::EncodeFailed, "Error sending frame for encoding");
    }

    // 接收编码后的数据包
    ret = avcodec_receive_packet(ctx_, packet_);
    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
      // 编码器延迟：本次尚无输出，需继续送帧后再取
      return makeError(ErrorCode::Again, "encoder delayed");
    } else if (ret < 0) {
      return makeError(ErrorCode::EncodeFailed, "Error during encoding");
    }

    // 构建拥有型编码帧（深拷贝数据，随后立即归还 packet）
    EncodedFrame result;
    result.data.assign(packet_->data, packet_->data + packet_->size);
    result.pts = packet_->pts;

    // 确定帧类型
    if (packet_->flags & AV_PKT_FLAG_KEY) {
      result.type = NalType::I;
    } else if (packet_->dts != packet_->pts && packet_->dts < packet_->pts) {
      // 通过 DTS 早于 PTS 判断 B 帧
      result.type = NalType::B;
    } else {
      result.type = NalType::P;
    }

    av_packet_unref(packet_);
    return result;
  }

  /**
   * @brief 运行期重配置
   * @param params 新编码参数
   * @return 恒返回 ok()
   *
   * @note gop_size / bit_rate / time_base / framerate 立即写入上下文，
   *       但其中部分参数（如码率、GOP）通常需重开编码器方能完全生效。
   */
  Result<void> reconfigure(const EncoderParams& params) {
    params_ = params;
    ctx_->gop_size = params_.gop;
    ctx_->bit_rate = params_.bitrate * 1000;  // kbps → bps
    ctx_->time_base = AVRational{1, params_.fps};
    ctx_->framerate = AVRational{params_.fps, 1};
    return ok();
  }

  /**
   * @brief 请求下一帧为关键帧（I 帧）
   *
   * 线程安全：仅置原子标志，由 encode()（编码线程）消费；
   * 编排层在网络重连成功后从输出线程调用。
   */
  void requestKeyFrame() { keyFrameRequested_.store(true, std::memory_order_release); }

  /**
   * @brief 故障恢复：释放并以当前参数重建全部 FFmpeg 资源
   *
   * 失败时保持"未初始化"中间态（encode 返回 EncodeFailed），可安全重复调用。
   */
  Result<void> reset() {
    freeResources();
    auto r = init(params_);
    if (r) log::info("FfmpegH264Encoder reset");
    return r;
  }

 private:
  /**
   * @brief 释放全部 FFmpeg 资源（析构与 reset 共用；成员置空，可重复调用）
   */
  void freeResources() {
    if (packet_) av_packet_free(&packet_);
    if (inBuffer_) {
      av_free(inBuffer_);
      inBuffer_ = nullptr;
    }
    if (frame_) av_frame_free(&frame_);
    if (ctx_) avcodec_free_context(&ctx_);
  }

  EncoderParams params_;           /**< 编码参数 */
  const AVCodec* codec_ = nullptr; /**< 编解码器 */
  AVCodecContext* ctx_ = nullptr;  /**< 编码上下文 */
  AVFrame* frame_ = nullptr;       /**< 帧 */
  AVPacket* packet_ = nullptr;     /**< 数据包 */
  uint8_t* inBuffer_ = nullptr;    /**< 输入缓冲区 */
  int inBufferSize_ = 0;           /**< 输入缓冲区大小 */
  int64_t frameCounter_ = 0;       /**< 帧计数器（外部未提供 pts 时使用） */
  std::atomic<bool> keyFrameRequested_{false}; /**< 关键帧请求标志（可跨线程置位） */
};

// ============================================================================
// 公共接口实现
// ============================================================================

FfmpegH264Encoder::FfmpegH264Encoder(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

FfmpegH264Encoder::~FfmpegH264Encoder() = default;

Result<std::unique_ptr<FfmpegH264Encoder>> FfmpegH264Encoder::create(const EncoderParams& params) {
  auto impl = std::make_unique<Impl>();
  auto r = impl->init(params);
  if (!r) {
    return r.error();
  }
  // 私有构造 + 私有 Impl，无法用 make_unique，直接以 new 包裹
  return std::unique_ptr<FfmpegH264Encoder>(new FfmpegH264Encoder(std::move(impl)));
}

Result<EncodedFrame> FfmpegH264Encoder::encode(const FrameView& input) { return impl_->encode(input); }

Result<void> FfmpegH264Encoder::reconfigure(const EncoderParams& params) { return impl_->reconfigure(params); }

void FfmpegH264Encoder::requestKeyFrame() { impl_->requestKeyFrame(); }

Result<void> FfmpegH264Encoder::reset() { return impl_->reset(); }

}  // namespace camera_toolkit
