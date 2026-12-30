/**
 * @file ffmpeg_h264_encoder.cpp
 * @brief FfmpegH264Encoder 的 PIMPL 实现（基于 FFmpeg libavcodec / libx264）
 */
#include "camera_toolkit/infra/ffmpeg_h264_encoder.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "camera_toolkit/core/logger.h"
#include "infra/pixfmt.h"

namespace camera_toolkit {

namespace {

/** @brief Annex B 码流中的关键 NAL 摘要 */
struct NalSummary {
  bool idr = false;
  bool selfContained = false;  ///< 首个 IDR 之前出现匹配的 SPS 与 PPS
};

void scanNals(const uint8_t* data, size_t size, NalSummary* out) {
  bool seenSps = false;
  bool seenPps = false;
  size_t pos = 0;
  while (pos + 3 <= size) {
    size_t startLen = 0;
    if (pos + 4 <= size && data[pos] == 0 && data[pos + 1] == 0 && data[pos + 2] == 0 && data[pos + 3] == 1) {
      startLen = 4;
    } else if (data[pos] == 0 && data[pos + 1] == 0 && data[pos + 2] == 1) {
      startLen = 3;
    }
    if (startLen == 0) {
      ++pos;
      continue;
    }
    const size_t nalStart = pos + startLen;
    if (nalStart >= size) break;
    const uint8_t type = static_cast<uint8_t>(data[nalStart] & 0x1F);
    if (type == 7) seenSps = true;
    if (type == 8) seenPps = true;
    if (type == 5 && !out->idr) {
      out->idr = true;
      out->selfContained = seenSps && seenPps;
    }
    // 跳到下一个起始码
    pos = nalStart;
    while (pos + 3 <= size) {
      if (pos + 4 <= size && data[pos] == 0 && data[pos + 1] == 0 && data[pos + 2] == 0 && data[pos + 3] == 1) {
        break;
      }
      if (data[pos] == 0 && data[pos + 1] == 0 && data[pos + 2] == 1) break;
      ++pos;
    }
  }
}

}  // namespace

class FfmpegH264Encoder::Impl {
 public:
  Impl() = default;

  ~Impl() {
    freeResources();
    log::info("FfmpegH264Encoder closed");
  }

  Result<void> init(const EncoderParams& params) {
    params_ = params;
    draining_ = false;
    drained_ = false;
    pending_.clear();
    frameCounter_ = 0;

    if (params_.fps <= 0 || params_.srcWidth <= 0 || params_.srcHeight <= 0 ||
        (params_.srcWidth % 2) != 0 || (params_.srcHeight % 2) != 0) {
      return makeError(ErrorCode::InvalidArgument, "encoder parameters are invalid");
    }

    codec_ = avcodec_find_encoder(AV_CODEC_ID_H264);
    if (!codec_) {
      return makeError(ErrorCode::CodecInitFailed, "H264 codec not found");
    }

    ctx_ = avcodec_alloc_context3(codec_);
    if (!ctx_) {
      return makeError(ErrorCode::CodecInitFailed, "Could not allocate video codec context");
    }

    ctx_->bit_rate = params_.bitrate > 0 ? static_cast<int64_t>(params_.bitrate) * 1000 : 0;  // kbps -> bps
    ctx_->width = params_.srcWidth;
    ctx_->height = params_.srcHeight;
    ctx_->time_base = AVRational{1, params_.fps};
    ctx_->framerate = AVRational{params_.fps, 1};
    ctx_->gop_size = params_.gop;
    ctx_->max_b_frames = 0;  // 低延迟：不产生 B 帧，保持输入/输出顺序一致
    ctx_->pix_fmt = AV_PIX_FMT_YUV420P;

    av_opt_set(ctx_->priv_data, "preset", "ultrafast", 0);
    av_opt_set(ctx_->priv_data, "tune", "zerolatency", 0);
    std::string x264Opts = "no-mbtree:sliced-threads:sync-lookahead=0:bframes=0";
    if (params_.repeatParameterSets) x264Opts += ":repeat-headers=1";
    av_opt_set(ctx_->priv_data, "x264opts", x264Opts.c_str(), 0);

    if (avcodec_open2(ctx_, codec_, nullptr) < 0) {
      freeResources();
      return makeError(ErrorCode::CodecInitFailed, "Could not open codec");
    }

    frame_ = av_frame_alloc();
    if (!frame_) {
      freeResources();
      return makeError(ErrorCode::CodecInitFailed, "Could not allocate video frame");
    }
    frame_->format = ctx_->pix_fmt;
    frame_->width = ctx_->width;
    frame_->height = ctx_->height;

    inBufferSize_ = av_image_get_buffer_size(AV_PIX_FMT_YUV420P, params_.srcWidth, params_.srcHeight, 1);
    if (inBufferSize_ <= 0) {
      freeResources();
      return makeError(ErrorCode::CodecInitFailed, "Could not compute input buffer size");
    }
    inBuffer_ = static_cast<uint8_t*>(av_malloc(static_cast<size_t>(inBufferSize_)));
    if (!inBuffer_) {
      freeResources();
      return makeError(ErrorCode::CodecInitFailed, "Could not allocate input buffer");
    }
    av_image_fill_arrays(frame_->data, frame_->linesize, inBuffer_, AV_PIX_FMT_YUV420P, params_.srcWidth,
                         params_.srcHeight, 1);

    packet_ = av_packet_alloc();
    if (!packet_) {
      freeResources();
      return makeError(ErrorCode::CodecInitFailed, "Could not allocate packet");
    }

    log::info("FfmpegH264Encoder opened");
    return ok();
  }

  Result<void> encode(const VideoFrameView& input, const EmitAu& emit) {
    if (!ctx_) {
      return makeError(ErrorCode::EncodeFailed, "encoder not initialized");
    }
    if (draining_ || drained_) {
      return makeError(ErrorCode::InvalidState, "encoder is draining; reset required");
    }
    if (!emit) {
      return makeError(ErrorCode::InvalidArgument, "encode requires an emit callback");
    }
    auto vr = copyAndValidateInput(input);
    if (!vr) return vr.error();

    frame_->pts = encodePts(input.time);
    if (keyFrameRequested_.exchange(false, std::memory_order_acq_rel)) {
      frame_->pict_type = AV_PICTURE_TYPE_I;
      frame_->key_frame = 1;
    } else {
      frame_->pict_type = AV_PICTURE_TYPE_NONE;
      frame_->key_frame = 0;
    }

    // 内部 EAGAIN 处理：先取尽已产生输出，再重送当前输入
    int ret = avcodec_send_frame(ctx_, frame_);
    frame_->pict_type = AV_PICTURE_TYPE_NONE;
    frame_->key_frame = 0;
    while (ret == AVERROR(EAGAIN)) {
      auto rr = receiveAvailable(emit);
      if (!rr) return rr.error();
      if (rr.value() == 0) {
        return makeError(ErrorCode::EncodeFailed, "encoder rejected input without producing output");
      }
      ret = avcodec_send_frame(ctx_, frame_);
    }
    if (ret < 0) {
      return makeError(ErrorCode::EncodeFailed, "Error sending frame for encoding");
    }

    pending_.push_back(PendingFrame{input.time, input.captureSequence});
    auto rr = receiveAvailable(emit);
    if (!rr) return rr.error();
    return ok();
  }

  Result<void> drain(const EmitAu& emit) {
    if (!ctx_) {
      return makeError(ErrorCode::EncodeFailed, "encoder not initialized");
    }
    if (!emit) {
      return makeError(ErrorCode::InvalidArgument, "drain requires an emit callback");
    }
    if (drained_) return ok();
    draining_ = true;

    int ret = avcodec_send_frame(ctx_, nullptr);
    while (ret == AVERROR(EAGAIN)) {
      auto rr = receiveAvailable(emit);
      if (!rr) return rr.error();
      if (rr.value() == 0) {
        return makeError(ErrorCode::EncodeFailed, "encoder flush rejected");
      }
      ret = avcodec_send_frame(ctx_, nullptr);
    }
    if (ret < 0 && ret != AVERROR_EOF) {
      return makeError(ErrorCode::EncodeFailed, "Error flushing encoder");
    }
    while (!drained_) {
      auto rr = receiveAvailable(emit);
      if (!rr) return rr.error();
      if (rr.value() == 0) break;  // 无更多输出
    }
    drained_ = true;
    pending_.clear();
    return ok();
  }

  void requestKeyFrame() noexcept { keyFrameRequested_.store(true, std::memory_order_release); }

  Result<void> reset() {
    freeResources();
    draining_ = false;
    drained_ = false;
    pending_.clear();
    auto r = init(params_);
    if (r) log::info("FfmpegH264Encoder reset");
    return r;
  }

 private:
  struct PendingFrame {
    MediaTime time{};
    std::uint64_t captureSequence = 0;
  };

  void freeResources() {
    if (packet_) av_packet_free(&packet_);
    if (inBuffer_) {
      av_free(inBuffer_);
      inBuffer_ = nullptr;
    }
    if (frame_) av_frame_free(&frame_);
    if (ctx_) avcodec_free_context(&ctx_);
    inBufferSize_ = 0;
  }

  Result<void> copyAndValidateInput(const VideoFrameView& input) {
    const FrameFormat expected{PixelFormat::YUV420, params_.srcWidth, params_.srcHeight};
    if (input.format != expected) {
      return makeError(ErrorCode::InvalidArgument, "encoder expects YUV420P frame matching configured dimensions");
    }
    const size_t planes = planeCountFor(PixelFormat::YUV420);
    if (input.planeCount != planes) {
      return makeError(ErrorCode::InvalidArgument, "encoder input plane count mismatch");
    }
    for (size_t p = 0; p < planes; ++p) {
      const PlaneView& pv = input.planes[p];
      const size_t rowBytes = planeRowBytes(PixelFormat::YUV420, params_.srcWidth, p);
      const size_t rows = planeRows(PixelFormat::YUV420, params_.srcHeight, p);
      if (pv.data == nullptr || pv.stride < rowBytes || (rows - 1) * pv.stride + rowBytes > pv.bytes) {
        return makeError(ErrorCode::InvalidArgument, "encoder input plane layout is invalid");
      }
      uint8_t* dst = frame_->data[p];
      const int dstStride = frame_->linesize[p];
      if (dst == nullptr || dstStride <= 0) {
        return makeError(ErrorCode::EncodeFailed, "encoder frame buffer is not allocated");
      }
      for (size_t r = 0; r < rows; ++r) {
        std::memcpy(dst + r * static_cast<size_t>(dstStride), pv.data + r * pv.stride, rowBytes);
      }
    }
    return ok();
  }

  int64_t encodePts(const MediaTime& time) {
    if (time.pts >= 0 && time.num > 0 && time.den > 0) {
      const long double seconds =
          static_cast<long double>(time.pts) * static_cast<long double>(time.num) / static_cast<long double>(time.den);
      return static_cast<int64_t>(std::llround(seconds * static_cast<long double>(params_.fps)));
    }
    return frameCounter_++;
  }

  /**
   * @brief 接收当前全部可用输出包（遇到 EAGAIN 或 EOF 返回）
   * @return 本次输出并成功经 emit 交付的 AU 数
   */
  Result<int> receiveAvailable(const EmitAu& emit) {
    int emitted = 0;
    while (true) {
      av_packet_unref(packet_);
      const int ret = avcodec_receive_packet(ctx_, packet_);
      if (ret == AVERROR(EAGAIN)) break;
      if (ret == AVERROR_EOF) {
        drained_ = true;
        break;
      }
      if (ret < 0) {
        return makeError(ErrorCode::EncodeFailed, "Error during encoding");
      }

      PendingFrame meta;
      if (!pending_.empty()) {
        meta = pending_.front();
        pending_.pop_front();
      }
      AccessUnit au;
      au.annexB.assign(packet_->data, packet_->data + packet_->size);
      au.time = meta.time;
      au.captureSequence = meta.captureSequence;
      if (packet_->dts != AV_NOPTS_VALUE) au.dts = packet_->dts;
      NalSummary summary;
      scanNals(au.annexB.data(), au.annexB.size(), &summary);
      au.idr = summary.idr;
      au.selfContained = summary.selfContained;
      const bool keyPacket = (packet_->flags & AV_PKT_FLAG_KEY) != 0;
      if (keyPacket && !au.idr) au.idr = true;  // 保底：容器标记为关键帧
      av_packet_unref(packet_);

      auto r = emit(std::move(au));
      if (!r) return r.error();
      ++emitted;
    }
    return emitted;
  }

  EncoderParams params_;
  const AVCodec* codec_ = nullptr;
  AVCodecContext* ctx_ = nullptr;
  AVFrame* frame_ = nullptr;
  AVPacket* packet_ = nullptr;
  uint8_t* inBuffer_ = nullptr;
  int inBufferSize_ = 0;
  int64_t frameCounter_ = 0;
  bool draining_ = false;
  bool drained_ = false;
  std::deque<PendingFrame> pending_;
  std::atomic<bool> keyFrameRequested_{false};
};

FfmpegH264Encoder::FfmpegH264Encoder(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

FfmpegH264Encoder::~FfmpegH264Encoder() = default;

Result<std::unique_ptr<FfmpegH264Encoder>> FfmpegH264Encoder::create(const EncoderParams& params) {
  auto impl = std::make_unique<Impl>();
  auto r = impl->init(params);
  if (!r) return r.error();
  return std::unique_ptr<FfmpegH264Encoder>(new FfmpegH264Encoder(std::move(impl)));
}

Result<void> FfmpegH264Encoder::encode(const VideoFrameView& frame, const EmitAu& emit) {
  return impl_->encode(frame, emit);
}

Result<void> FfmpegH264Encoder::drain(const EmitAu& emit) { return impl_->drain(emit); }

void FfmpegH264Encoder::requestKeyFrame() noexcept { impl_->requestKeyFrame(); }

Result<void> FfmpegH264Encoder::reset() { return impl_->reset(); }

}  // namespace camera_toolkit
