/**
 * @file h264_nal.h
 * @brief H.264 Annex B 码流 NAL 检查（SPS/PPS/IDR 有效性匹配）
 *
 * 仅依赖标准库，可供 FFmpeg 编码适配器离线验证恢复交付条件：
 * `selfContained` 要求首个 IDR 前存在可解析、相互匹配且尺寸与当前编码配置一致的
 * SPS 与 PPS；普通 I 帧或参数集不匹配的码流不得视为可独立解码。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace camera_toolkit {
namespace detail {

/** @brief 从码流中解析出的关键 NAL 摘要 */
struct H264NalSummary {
  bool idr = false;
  bool selfContained = false;
};

struct H264SpsInfo {
  bool valid = false;
  std::uint32_t id = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

struct H264PpsInfo {
  bool valid = false;
  std::uint32_t id = 0;
  std::uint32_t spsId = 0;
};

namespace h264_nal_detail {

class BitReader {
 public:
  BitReader(const std::uint8_t* data, std::size_t size) : data_(data), size_(size) {}

  bool readBits(int count, std::uint32_t* out) {
    if (count < 0 || count > 32) return false;
    std::uint64_t value = 0;
    for (int i = 0; i < count; ++i) {
      if (bitPos_ >= size_ * 8) return false;
      const std::size_t byteIndex = bitPos_ / 8;
      const int bitIndex = 7 - static_cast<int>(bitPos_ % 8);
      value = (value << 1) | ((data_[byteIndex] >> bitIndex) & 1u);
      ++bitPos_;
    }
    *out = static_cast<std::uint32_t>(value);
    return true;
  }

  bool readBit(std::uint32_t* out) { return readBits(1, out); }

  bool readUE(std::uint32_t* out) {
    std::uint32_t zeroBits = 0;
    std::uint32_t bit = 0;
    while (true) {
      if (!readBit(&bit)) return false;
      if (bit != 0) break;
      ++zeroBits;
      if (zeroBits > 31) return false;
    }
    if (zeroBits == 0) {
      *out = 0;
      return true;
    }
    std::uint32_t suffix = 0;
    if (!readBits(static_cast<int>(zeroBits), &suffix)) return false;
    *out = ((1u << zeroBits) - 1u) + suffix;
    return true;
  }

  bool readSE(std::int32_t* out) {
    std::uint32_t code = 0;
    if (!readUE(&code)) return false;
    if ((code & 1u) != 0) {
      *out = static_cast<std::int32_t>((code + 1) / 2);
    } else {
      *out = -static_cast<std::int32_t>(code / 2);
    }
    return true;
  }

 private:
  const std::uint8_t* data_;
  std::size_t size_;
  std::size_t bitPos_ = 0;
};

/** @brief 去掉 NAL 头与防竞争字节（00 00 03）得到 RBSP */
inline bool nalToRbsp(const std::uint8_t* nal, std::size_t len, std::vector<std::uint8_t>* rbsp) {
  if (!nal || len < 2) return false;
  rbsp->clear();
  rbsp->reserve(len - 1);
  for (std::size_t i = 1; i < len; ++i) {  // 跳过 1 字节 NAL 头
    if (i + 2 < len && nal[i] == 0 && nal[i + 1] == 0 && nal[i + 2] == 3) {
      rbsp->push_back(0);
      rbsp->push_back(0);
      i += 2;  // 下一次循环跳过 0x03
    } else {
      rbsp->push_back(nal[i]);
    }
  }
  return !rbsp->empty();
}

inline bool isHighProfile(std::uint32_t profileIdc) {
  switch (profileIdc) {
    case 100:
    case 110:
    case 122:
    case 244:
    case 44:
    case 83:
    case 86:
    case 118:
    case 128:
    case 138:
    case 139:
    case 134:
    case 135:
      return true;
    default:
      return false;
  }
}

inline bool parseSpsNal(const std::uint8_t* nal, std::size_t len, H264SpsInfo* out) {
  if (!nal || len < 2 || (nal[0] & 0x1F) != 7 || !out) return false;
  std::vector<std::uint8_t> rbsp;
  if (!nalToRbsp(nal, len, &rbsp)) return false;
  BitReader br(rbsp.data(), rbsp.size());

  std::uint32_t profileIdc = 0;
  std::uint32_t constraintFlags = 0;
  std::uint32_t levelIdc = 0;
  std::uint32_t spsId = 0;
  if (!br.readBits(8, &profileIdc) || !br.readBits(8, &constraintFlags) || !br.readBits(8, &levelIdc) ||
      !br.readUE(&spsId)) {
    return false;
  }
  (void)constraintFlags;
  (void)levelIdc;

  std::uint32_t chromaFormatIdc = 1;
  bool separateColourPlane = false;
  if (isHighProfile(profileIdc)) {
    if (!br.readUE(&chromaFormatIdc) || chromaFormatIdc > 3) return false;
    if (chromaFormatIdc == 3) {
      std::uint32_t v = 0;
      if (!br.readBit(&v)) return false;
      separateColourPlane = (v != 0);
    }
    std::uint32_t bitDepth = 0;
    if (!br.readUE(&bitDepth) || !br.readUE(&bitDepth)) return false;
    std::uint32_t bypass = 0;
    std::uint32_t scalingMatrixPresent = 0;
    if (!br.readBit(&bypass) || !br.readBit(&scalingMatrixPresent)) return false;
    if (scalingMatrixPresent != 0) {
      const int listCount = (chromaFormatIdc == 3) ? 12 : 8;
      for (int i = 0; i < listCount; ++i) {
        std::uint32_t present = 0;
        if (!br.readBit(&present)) return false;
        if (present == 0) continue;
        int lastScale = 8;
        int nextScale = 8;
        const int size = (i < 6) ? 16 : 64;
        for (int j = 0; j < size; ++j) {
          std::int32_t delta = 0;
          if (!br.readSE(&delta)) return false;
          if (nextScale != 0) {
            nextScale = (lastScale + delta + 256) % 256;
            lastScale = (nextScale == 0) ? lastScale : nextScale;
          }
        }
      }
    }
  }

  std::uint32_t log2MaxFrameNumMinus4 = 0;
  if (!br.readUE(&log2MaxFrameNumMinus4)) return false;
  std::uint32_t picOrderCntType = 0;
  if (!br.readUE(&picOrderCntType) || picOrderCntType > 2) return false;
  if (picOrderCntType == 0) {
    std::uint32_t log2MaxPocLsbMinus4 = 0;
    if (!br.readUE(&log2MaxPocLsbMinus4)) return false;
  } else if (picOrderCntType == 1) {
    std::uint32_t deltaAlwaysZero = 0;
    std::int32_t offsetNonRef = 0;
    std::int32_t offsetTopBottom = 0;
    std::uint32_t cycleLength = 0;
    if (!br.readBit(&deltaAlwaysZero) || !br.readSE(&offsetNonRef) || !br.readSE(&offsetTopBottom) ||
        !br.readUE(&cycleLength) || cycleLength > 256) {
      return false;
    }
    for (std::uint32_t i = 0; i < cycleLength; ++i) {
      std::int32_t offset = 0;
      if (!br.readSE(&offset)) return false;
    }
  }

  std::uint32_t maxNumRefFrames = 0;
  std::uint32_t gapsAllowed = 0;
  std::uint32_t widthInMbsMinus1 = 0;
  std::uint32_t heightInMapUnitsMinus1 = 0;
  std::uint32_t frameMbsOnly = 0;
  if (!br.readUE(&maxNumRefFrames) || !br.readBit(&gapsAllowed) || !br.readUE(&widthInMbsMinus1) ||
      !br.readUE(&heightInMapUnitsMinus1) || !br.readBit(&frameMbsOnly)) {
    return false;
  }
  if (frameMbsOnly == 0) {
    std::uint32_t mbAdaptive = 0;
    if (!br.readBit(&mbAdaptive)) return false;
  }
  std::uint32_t direct8x8 = 0;
  std::uint32_t frameCropping = 0;
  if (!br.readBit(&direct8x8) || !br.readBit(&frameCropping)) return false;
  std::uint32_t cropLeft = 0;
  std::uint32_t cropRight = 0;
  std::uint32_t cropTop = 0;
  std::uint32_t cropBottom = 0;
  if (frameCropping != 0) {
    if (!br.readUE(&cropLeft) || !br.readUE(&cropRight) || !br.readUE(&cropTop) || !br.readUE(&cropBottom)) {
      return false;
    }
  }

  const std::uint32_t subWidthC = (chromaFormatIdc == 1 || chromaFormatIdc == 2) ? 2 : 1;
  const std::uint32_t subHeightC = (chromaFormatIdc == 1) ? 2 : 1;
  const bool monochromeOrSeparate = (chromaFormatIdc == 0) || separateColourPlane;
  const std::uint32_t cropUnitX = monochromeOrSeparate ? 1 : subWidthC;
  const std::uint32_t cropUnitY = (monochromeOrSeparate ? 1 : subHeightC) * (frameMbsOnly != 0 ? 1 : 2);

  const std::uint64_t widthMbs = static_cast<std::uint64_t>(widthInMbsMinus1) + 1;
  const std::uint64_t heightMap = static_cast<std::uint64_t>(heightInMapUnitsMinus1) + 1;
  const std::uint64_t fullWidth = widthMbs * 16;
  const std::uint64_t fullHeight = (2u - frameMbsOnly) * heightMap * 16;
  const std::uint64_t cropX = static_cast<std::uint64_t>(cropLeft + cropRight) * cropUnitX;
  const std::uint64_t cropY = static_cast<std::uint64_t>(cropTop + cropBottom) * cropUnitY;
  if (cropX > fullWidth || cropY > fullHeight) return false;

  out->valid = true;
  out->id = spsId;
  out->width = static_cast<std::uint32_t>(fullWidth - cropX);
  out->height = static_cast<std::uint32_t>(fullHeight - cropY);
  return true;
}

inline bool parsePpsNal(const std::uint8_t* nal, std::size_t len, H264PpsInfo* out) {
  if (!nal || len < 2 || (nal[0] & 0x1F) != 8 || !out) return false;
  std::vector<std::uint8_t> rbsp;
  if (!nalToRbsp(nal, len, &rbsp)) return false;
  BitReader br(rbsp.data(), rbsp.size());
  std::uint32_t ppsId = 0;
  std::uint32_t spsId = 0;
  if (!br.readUE(&ppsId) || !br.readUE(&spsId)) return false;
  out->valid = true;
  out->id = ppsId;
  out->spsId = spsId;
  return true;
}

}  // namespace h264_nal_detail

/** @brief Annex B 码流中的一个 NAL 单元定位与分类 */
struct H264NalSpan {
  std::size_t startCodeOffset = 0; /**< 起始码在源缓冲中的偏移 */
  std::size_t nalOffset = 0;       /**< NAL 头字节在源缓冲中的偏移 */
  std::size_t nalSize = 0;         /**< NAL 字节数（含 1 字节头） */
  std::uint8_t type = 0;           /**< nal_unit_type（nal_ref_idc 已掩掉） */

  bool isVcl() const noexcept { return type >= 1 && type <= 5; }
  bool isIdr() const noexcept { return type == 5; }
  bool isSps() const noexcept { return type == 7; }
  bool isPps() const noexcept { return type == 8; }
  bool isAud() const noexcept { return type == 9; }
  bool isSei() const noexcept { return type == 6; }
};

/**
 * @brief 按 Annex B 起始码（00 00 01 / 00 00 00 01）切分 NAL
 *
 * 传入缓冲应为一个或多个完整 NAL；调用方需保证 span 偏移位于其缓冲范围内。
 * 空缓冲或没有起始码时返回 false。
 */
inline bool splitAnnexBNals(const std::uint8_t* data, std::size_t size,
                            std::vector<H264NalSpan>* out) {
  if (out) out->clear();
  if (!data || size < 4 || !out) return false;

  auto findStart = [&](std::size_t from, std::size_t* codePos, std::size_t* codeLen) -> bool {
    for (std::size_t i = from; i + 3 <= size; ++i) {
      if (i + 4 <= size && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) {
        *codePos = i;
        *codeLen = 4;
        return true;
      }
      if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
        *codePos = i;
        *codeLen = 3;
        return true;
      }
    }
    return false;
  };

  std::size_t cursor = 0;
  bool found = false;
  while (cursor < size) {
    std::size_t codePos = 0;
    std::size_t codeLen = 0;
    if (!findStart(cursor, &codePos, &codeLen)) break;
    const std::size_t nalStart = codePos + codeLen;
    if (nalStart >= size) break;
    std::size_t nextPos = 0;
    std::size_t nextLen = 0;
    const bool hasNext = findStart(nalStart, &nextPos, &nextLen);
    const std::size_t nalEnd = hasNext ? nextPos : size;
    if (nalEnd <= nalStart) break;
    H264NalSpan span;
    span.startCodeOffset = codePos;
    span.nalOffset = nalStart;
    span.nalSize = nalEnd - nalStart;
    span.type = static_cast<std::uint8_t>(data[nalStart] & 0x1F);
    out->push_back(span);
    found = true;
    if (!hasNext) break;
    cursor = nextPos;
  }
  return found && !out->empty();
}

/** @brief 解析 VCL NAL 的 first_mb_in_slice（用于判断是否图像首片/新图像边界） */
inline bool h264SliceFirstMbInSlice(const std::uint8_t* data, const H264NalSpan& span,
                                    std::uint32_t* firstMb) {
  if (!data || !span.isVcl() || span.nalSize < 2 || !firstMb) return false;
  std::vector<std::uint8_t> rbsp;
  if (!h264_nal_detail::nalToRbsp(data + span.nalOffset, span.nalSize, &rbsp)) return false;
  h264_nal_detail::BitReader br(rbsp.data(), rbsp.size());
  return br.readUE(firstMb);
}

inline H264NalSummary scanH264Nals(const std::uint8_t* data, std::size_t size, int expectedWidth,
                                   int expectedHeight) {
  H264NalSummary summary;
  if (!data || size < 4) return summary;

  auto findStartCode = [&](std::size_t from, std::size_t* codePos, std::size_t* codeLen) -> bool {
    for (std::size_t i = from; i + 3 <= size; ++i) {
      if (i + 4 <= size && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) {
        *codePos = i;
        *codeLen = 4;
        return true;
      }
      if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
        *codePos = i;
        *codeLen = 3;
        return true;
      }
    }
    return false;
  };

  H264SpsInfo sps;
  H264PpsInfo pps;
  bool haveSps = false;
  bool havePps = false;
  std::size_t cursor = 0;
  while (cursor < size) {
    std::size_t codePos = 0;
    std::size_t codeLen = 0;
    if (!findStartCode(cursor, &codePos, &codeLen)) break;
    const std::size_t nalStart = codePos + codeLen;
    std::size_t nextPos = 0;
    std::size_t nextLen = 0;
    const bool hasNext = findStartCode(nalStart, &nextPos, &nextLen);
    const std::size_t nalEnd = hasNext ? nextPos : size;
    if (nalEnd <= nalStart) break;
    const std::uint8_t* nal = data + nalStart;
    const std::size_t nalLen = nalEnd - nalStart;
    const std::uint8_t type = static_cast<std::uint8_t>(nal[0] & 0x1F);
    if (type == 7) {
      H264SpsInfo parsed;
      if (h264_nal_detail::parseSpsNal(nal, nalLen, &parsed)) {
        sps = parsed;
        haveSps = true;
      } else {
        haveSps = false;
      }
    } else if (type == 8) {
      H264PpsInfo parsed;
      if (h264_nal_detail::parsePpsNal(nal, nalLen, &parsed)) {
        pps = parsed;
        havePps = true;
      } else {
        havePps = false;
      }
    } else if (type == 5 && !summary.idr) {
      summary.idr = true;
      summary.selfContained = haveSps && havePps && sps.valid && pps.valid && pps.spsId == sps.id &&
                             static_cast<int>(sps.width) == expectedWidth &&
                             static_cast<int>(sps.height) == expectedHeight;
      break;
    }
    if (!hasNext) break;
    cursor = nextPos;
  }
  return summary;
}

}  // namespace detail
}  // namespace camera_toolkit
