/**
 * @file h264_au_assembler.h
 * @brief 严格 Annex B H.264 访问单元组装器（仅依赖标准库，供编码适配器使用）
 *
 * 编码后端可能把参数集、图像分片或同一帧拆成多个包，也可能在一个包里输出多个
 * 访问单元；本组装器按 NAL 类型与 slice 头边界把字节流整理为完整 AU：
 * - VCL 之前的 SPS/PPS/SEI 等前缀 NAL 并入当前 AU；
 * - 已含 VCL 后遇到 AUD、参数集/SEI 或 first_mb_in_slice==0 的新 VCL 时闭合上一 AU；
 * - first_mb_in_slice!=0 的后续 slice 并入当前 AU；
 * - 尾 AU 只有在遇到下一 AU 边界或显式 flush()（drain EOF）时才输出。
 *
 * 不完整的续片、非 Annex B 包、缺少 PTS 的 AU、超过字节上限的 AU 均返回明确错误，
 * 不把任意独立包无条件当作完整图像。本头文件不安装，仅库内部使用。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "camera_toolkit/core/error.h"
#include "h264_nal.h"

namespace camera_toolkit {
namespace detail {

/** @brief 组装完成的 H.264 访问单元（PTS/DTS 为编码时基刻度） */
struct H264AccessUnit {
  std::vector<std::uint8_t> annexB;
  bool hasPts = false;
  std::int64_t pts = 0;
  bool hasDts = false;
  std::int64_t dts = 0;
};

class H264AuAssembler {
 public:
  using Emit = std::function<Result<void>(H264AccessUnit&&)>;

  /** @param maxAccessUnitBytes 单 AU 字节上限；<=0 表示拒绝任何数据 */
  explicit H264AuAssembler(std::size_t maxAccessUnitBytes)
      : maxBytes_(maxAccessUnitBytes) {}

  /** @brief 丢弃未闭合的 AU（reset/重建编码器时调用） */
  void reset() noexcept {
    pending_.bytes.clear();
    pending_.hasVcl = false;
    pending_.hasPts = false;
    pending_.hasDts = false;
    started_ = false;
  }

  bool hasPending() const noexcept { return started_; }
  std::size_t bufferedBytes() const noexcept { return pending_.bytes.size(); }

  /**
   * @brief 送入一个后端输出包，必要时闭合并输出 0..N 个完整 AU
   * @param data/size 包字节（必须从 Annex B 起始码开始，包含整数个 NAL）
   * @param hasPts/pts 包携带的 PTS（编码时基刻度；可缺省）
   * @param hasDts/dts 包携带的 DTS（编码时基刻度；可缺省）
   */
  Result<void> pushPacket(const std::uint8_t* data, std::size_t size, bool hasPts,
                          std::int64_t pts, bool hasDts, std::int64_t dts, const Emit& emit) {
    if (!data || size == 0) {
      return makeError(ErrorCode::UnsupportedFormat, "encoder returned an empty packet");
    }
    std::vector<H264NalSpan> spans;
    if (!splitAnnexBNals(data, size, &spans) || spans.front().startCodeOffset != 0) {
      return makeError(ErrorCode::UnsupportedFormat,
                       "encoder packet is not Annex B (missing leading start code)");
    }

    for (const H264NalSpan& span : spans) {
      bool firstMbKnown = false;
      std::uint32_t firstMb = 0;
      if (span.isVcl()) {
        if (!h264SliceFirstMbInSlice(data, span, &firstMb)) {
          return makeError(ErrorCode::UnsupportedFormat,
                           "invalid H.264 slice header in encoder packet");
        }
        firstMbKnown = true;
      }

      if (started_ && startsNewAccessUnit(span, firstMbKnown, firstMb)) {
        auto fr = finalize(emit);
        if (!fr) return fr;
      }
      if (!started_) {
        started_ = true;
        pending_.hasPts = hasPts;
        pending_.pts = pts;
        pending_.hasDts = hasDts;
        pending_.dts = dts;
      } else if (pending_.hasPts && hasPts && pending_.pts != pts) {
        return makeError(ErrorCode::UnsupportedFormat,
                         "encoder packet PTS changed within one access unit");
      } else {
        if (!pending_.hasPts && hasPts) {
          pending_.hasPts = true;
          pending_.pts = pts;
        }
        if (!pending_.hasDts && hasDts) {
          pending_.hasDts = true;
          pending_.dts = dts;
        }
      }

      if (span.isVcl() && !pending_.hasVcl && firstMbKnown && firstMb != 0) {
        return makeError(ErrorCode::UnsupportedFormat,
                         "H.264 access unit starts with a continuation slice");
      }

      auto ar = appendNal(data, span);
      if (!ar) return ar;
    }
    return ok();
  }

  /** @brief 流结束：输出尚未闭合的尾 AU（若有） */
  Result<void> flush(const Emit& emit) {
    if (!started_) return ok();
    return finalize(emit);
  }

 private:
  struct Pending {
    std::vector<std::uint8_t> bytes;
    bool hasVcl = false;
    bool hasPts = false;
    std::int64_t pts = 0;
    bool hasDts = false;
    std::int64_t dts = 0;
  };

  bool startsNewAccessUnit(const H264NalSpan& span, bool firstMbKnown,
                           std::uint32_t firstMb) const noexcept {
    if (!pending_.hasVcl) return false;
    if (span.isAud()) return true;
    if (!span.isVcl()) return true;  // 已有 VCL 后出现的 SPS/PPS/SEI/其他非 VCL 属于下一 AU
    return firstMbKnown && firstMb == 0;
  }

  Result<void> appendNal(const std::uint8_t* data, const H264NalSpan& span) {
    const std::size_t prefix = span.nalOffset - span.startCodeOffset;
    const std::size_t add = prefix + span.nalSize;
    if (add > maxBytes_ || pending_.bytes.size() > maxBytes_ - add) {
      return makeError(ErrorCode::AccessUnitTooLarge,
                       "H.264 access unit exceeds limit " + std::to_string(maxBytes_) + " bytes");
    }
    const std::uint8_t* begin = data + span.startCodeOffset;
    pending_.bytes.insert(pending_.bytes.end(), begin, begin + add);
    if (span.isVcl()) pending_.hasVcl = true;
    return ok();
  }

  Result<void> finalize(const Emit& emit) {
    if (!pending_.hasVcl) {
      return makeError(ErrorCode::UnsupportedFormat,
                       "H.264 access unit contains no VCL NAL");
    }
    if (!pending_.hasPts) {
      return makeError(ErrorCode::UnsupportedFormat, "H.264 access unit is missing PTS");
    }
    H264AccessUnit au;
    au.annexB = std::move(pending_.bytes);
    au.hasPts = true;
    au.pts = pending_.pts;
    au.hasDts = pending_.hasDts;
    au.dts = pending_.dts;
    pending_ = Pending{};
    started_ = false;
    return emit(std::move(au));
  }

  std::size_t maxBytes_ = 0;
  bool started_ = false;
  Pending pending_;
};

}  // namespace detail
}  // namespace camera_toolkit
