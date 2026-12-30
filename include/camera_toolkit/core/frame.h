/**
 * @file frame.h
 * @brief 帧所有权与布局模型：FrameBuffer（拥有）+ VideoFrameView（临时视图）+ FramePool
 *
 * 一帧包含：
 *  - 像素格式与尺寸（FrameFormat）
 *  - 最多 4 个平面，每平面 offset / stride / 有效字节数（可表达对齐填充）
 *  - 媒体时间（MediaTime：PTS + 有理时间基）与采集序号
 *
 * 视图仅在同步调用期间有效；FramePtr 最后一个引用释放后内存归还帧池。
 */
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>

#include "camera_toolkit/core/time.h"

namespace camera_toolkit {

/**
 * @brief 像素格式（抽象枚举，与任何硬件/三方编码解耦）
 */
enum class PixelFormat {
  Unknown = 0,
  YUYV,   /**< YUYV 4:2:2，单平面，rowBytes = 2W */
  YUV420, /**< YUV 4:2:0 平面（YUV420P），Y/U/V 三平面，W/H 均为偶数 */
  RGB565, /**< RGB565，单平面，rowBytes = 2W */
  RGB24   /**< RGB24，单平面，rowBytes = 3W */
};

/**
 * @brief 帧几何/格式描述
 */
struct FrameFormat {
  PixelFormat pixelFormat = PixelFormat::Unknown;
  int width = 0;
  int height = 0;

  bool operator==(const FrameFormat& o) const {
    return pixelFormat == o.pixelFormat && width == o.width && height == o.height;
  }
  bool operator!=(const FrameFormat& o) const { return !(*this == o); }
};

/**
 * @brief 媒体时间：PTS 及有理时间基 num/den（秒）
 *
 * 默认 1/1000000（微秒）。RTP 输出时按有理数换算到 90 kHz。
 */
struct MediaTime {
  std::int64_t pts = 0;
  int num = 1;
  int den = 1000000;

  bool operator==(const MediaTime& o) const { return pts == o.pts && num == o.num && den == o.den; }
  bool operator!=(const MediaTime& o) const { return !(*this == o); }
};

/**
 * @brief 单个平面布局（FrameBuffer 内偏移 + 有效字节 + 行跨度）
 */
struct PlaneLayout {
  std::size_t offset = 0;
  std::size_t bytes = 0;
  std::size_t stride = 0;
};

/**
 * @brief 平面只读视图
 */
struct PlaneView {
  const std::uint8_t* data = nullptr;
  std::size_t bytes = 0;
  std::size_t stride = 0;
};

/**
 * @brief 一帧的只读值视图（同步调用期间有效，不延长生命周期）
 */
struct VideoFrameView {
  FrameFormat format{};
  std::array<PlaneView, 4> planes{};
  std::size_t planeCount = 0;
  MediaTime time{};
  std::uint64_t captureSequence = 0;

  bool empty() const noexcept { return planeCount == 0 || planes[0].data == nullptr; }
};

constexpr std::size_t kMaxFramePlanes = 4;

/** @brief 该格式期望的平面数；未知格式返回 0 */
inline std::size_t planeCountFor(PixelFormat format) noexcept {
  switch (format) {
    case PixelFormat::YUYV:
    case PixelFormat::RGB565:
    case PixelFormat::RGB24:
      return 1;
    case PixelFormat::YUV420:
      return 3;
    default:
      return 0;
  }
}

/** @brief 某格式是否有效（尺寸为正、满足对齐约束、容量计算不溢出） */
inline bool isValidFormat(const FrameFormat& f) noexcept {
  if (f.width <= 0 || f.height <= 0) return false;
  const auto w = static_cast<std::uint64_t>(f.width);
  const auto h = static_cast<std::uint64_t>(f.height);
  const std::uint64_t max = std::numeric_limits<std::size_t>::max();
  if (w > max / h) return false;
  const std::uint64_t pixels = w * h;
  switch (f.pixelFormat) {
    case PixelFormat::YUYV:
      return (f.width % 2) == 0 && pixels <= max / 2;
    case PixelFormat::RGB565:
      return pixels <= max / 2;
    case PixelFormat::RGB24:
      return pixels <= max / 3;
    case PixelFormat::YUV420:
      return (f.width % 2) == 0 && (f.height % 2) == 0 && pixels <= max / 2 && (pixels * 3) / 2 <= max;
    default:
      return false;
  }
}

/** @brief 第 plane 个平面的紧凑行字节数；非法返回 0 */
inline std::size_t planeRowBytes(PixelFormat format, int width, std::size_t plane) noexcept {
  if (width <= 0) return 0;
  const auto w = static_cast<std::size_t>(width);
  switch (format) {
    case PixelFormat::YUYV:
      return plane == 0 ? w * 2 : 0;
    case PixelFormat::RGB565:
      return plane == 0 ? w * 2 : 0;
    case PixelFormat::RGB24:
      return plane == 0 ? w * 3 : 0;
    case PixelFormat::YUV420:
      if (plane == 0) return w;
      if (plane == 1 || plane == 2) return w / 2;
      return 0;
    default:
      return 0;
  }
}

/** @brief 平面行数 */
inline std::size_t planeRows(PixelFormat format, int height, std::size_t plane) noexcept {
  if (height <= 0) return 0;
  const auto h = static_cast<std::size_t>(height);
  switch (format) {
    case PixelFormat::YUYV:
    case PixelFormat::RGB565:
    case PixelFormat::RGB24:
      return plane == 0 ? h : 0;
    case PixelFormat::YUV420:
      if (plane == 0) return h;
      if (plane == 1 || plane == 2) return h / 2;
      return 0;
    default:
      return 0;
  }
}

/**
 * @brief 生成紧凑（无行尾填充）平面布局
 * @return 格式非法或容量溢出返回 false
 */
inline bool makeCompactLayout(const FrameFormat& f, std::array<PlaneLayout, kMaxFramePlanes>& out,
                              std::size_t* totalBytes = nullptr) noexcept {
  out = {};
  if (!isValidFormat(f)) return false;
  const std::size_t count = planeCountFor(f.pixelFormat);
  std::size_t offset = 0;
  for (std::size_t i = 0; i < count; ++i) {
    const std::size_t row = planeRowBytes(f.pixelFormat, f.width, i);
    const std::size_t rows = planeRows(f.pixelFormat, f.height, i);
    const std::size_t bytes = row * rows;
    out[i] = PlaneLayout{offset, bytes, row};
    offset += bytes;
  }
  if (totalBytes) *totalBytes = offset;
  return true;
}

/**
 * @brief 计算某格式紧凑排列一帧的字节数；非法格式/溢出返回 0
 */
inline std::size_t bytesForFrame(const FrameFormat& f) noexcept {
  std::array<PlaneLayout, kMaxFramePlanes> layout{};
  std::size_t total = 0;
  if (!makeCompactLayout(f, layout, &total)) return 0;
  return total;
}

/**
 * @brief 生成带行尾填充（每行 stride = 有效行字节 + pad）的平面布局
 * @param f 帧格式
 * @param pad 每行尾部的填充字节数（0 表示紧凑）
 * @param out 输出布局
 * @param totalBytes 可选：输出所有平面布局占用的总字节数（不含最后一行的填充）
 * @return 格式非法或字节计算溢出返回 false
 */
inline bool makePaddedLayout(const FrameFormat& f, std::size_t pad,
                             std::array<PlaneLayout, kMaxFramePlanes>& out,
                             std::size_t* totalBytes = nullptr) noexcept {
  out = {};
  if (!isValidFormat(f)) return false;
  const std::size_t count = planeCountFor(f.pixelFormat);
  std::size_t offset = 0;
  for (std::size_t i = 0; i < count; ++i) {
    const std::size_t rowBytes = planeRowBytes(f.pixelFormat, f.width, i);
    const std::size_t rows = planeRows(f.pixelFormat, f.height, i);
    if (rows == 0 || rowBytes == 0) return false;
    if (pad > std::numeric_limits<std::size_t>::max() - rowBytes) return false;
    const std::size_t stride = rowBytes + pad;
    if (stride > std::numeric_limits<std::size_t>::max() / rows) return false;
    const std::size_t bytes = (rows - 1) * stride + rowBytes;
    if (offset > std::numeric_limits<std::size_t>::max() - bytes) return false;
    out[i] = PlaneLayout{offset, bytes, stride};
    offset += bytes;
  }
  if (totalBytes) *totalBytes = offset;
  return true;
}

/** @brief 带行尾填充时一帧布局占用的总字节数；非法格式/溢出返回 0 */
inline std::size_t bytesForFrameWithPad(const FrameFormat& f, std::size_t pad) noexcept {
  std::array<PlaneLayout, kMaxFramePlanes> layout{};
  std::size_t total = 0;
  if (!makePaddedLayout(f, pad, layout, &total)) return 0;
  return total;
}

/**
 * @brief 校验一份平面布局是否合法（stride>=行字节、bytes 覆盖所有行、不越界）
 */
inline bool validatePlaneLayout(const FrameFormat& f, std::size_t capacity, std::size_t planeCount,
                                const std::array<PlaneLayout, kMaxFramePlanes>& planes) noexcept {
  if (!isValidFormat(f)) return false;
  const std::size_t expected = planeCountFor(f.pixelFormat);
  if (planeCount != expected || planeCount > kMaxFramePlanes) return false;
  std::size_t previousEnd = 0;
  for (std::size_t i = 0; i < planeCount; ++i) {
    const std::size_t rowBytes = planeRowBytes(f.pixelFormat, f.width, i);
    const std::size_t rows = planeRows(f.pixelFormat, f.height, i);
    const PlaneLayout& p = planes[i];
    if (p.stride < rowBytes) return false;
    if (rows == 0) return false;
    // bytes 至少覆盖最后一行的有效像素
    const std::size_t minBytes = (rows - 1) * p.stride + rowBytes;
    if (p.bytes < minBytes) return false;
    if (p.offset > capacity || p.bytes > capacity - p.offset) return false;
    // 平面按顺序排列且不重叠
    if (p.offset < previousEnd) return false;
    previousEnd = p.offset + p.bytes;
  }
  return true;
}

/**
 * @brief 拥有型帧：持有来自 FramePool 的复用像素内存与布局/时间元数据
 */
class FrameBuffer {
 public:
  FrameBuffer(const FrameBuffer&) = delete;
  FrameBuffer& operator=(const FrameBuffer&) = delete;

  uint8_t* data() noexcept { return data_; }
  const uint8_t* data() const noexcept { return data_; }

  std::size_t capacity() const noexcept { return capacity_; }
  std::size_t size() const noexcept { return size_; }
  void setSize(std::size_t s) noexcept { size_ = s; }

  const FrameFormat& format() const noexcept { return format_; }
  /** @brief 设置格式并重置为紧凑平面布局（不改变 size_） */
  void setFormat(const FrameFormat& f) noexcept {
    format_ = f;
    std::array<PlaneLayout, kMaxFramePlanes> layout{};
    if (makeCompactLayout(f, layout)) {
      planes_ = layout;
      planeCount_ = planeCountFor(f.pixelFormat);
    } else {
      planes_ = {};
      planeCount_ = 0;
    }
  }

  std::size_t planeCount() const noexcept { return planeCount_; }
  const PlaneLayout& planeLayout(std::size_t i) const noexcept { return planes_[i]; }
  const std::array<PlaneLayout, kMaxFramePlanes>& layouts() const noexcept { return planes_; }

  /** @brief 设置自定义平面布局（校验 stride/bytes/容量/不重叠）；失败返回 false 且保持原布局 */
  bool setPlaneLayout(std::size_t planeCount, const std::array<PlaneLayout, kMaxFramePlanes>& planes) noexcept {
    if (!validatePlaneLayout(format_, capacity_, planeCount, planes)) return false;
    planes_ = planes;
    planeCount_ = planeCount;
    std::size_t maxEnd = 0;
    for (std::size_t i = 0; i < planeCount; ++i) {
      maxEnd = std::max(maxEnd, planes_[i].offset + planes_[i].bytes);
    }
    if (size_ > maxEnd) size_ = maxEnd;
    return true;
  }

  const MediaTime& time() const noexcept { return time_; }
  void setTime(const MediaTime& t) noexcept { time_ = t; }

  std::uint64_t captureSequence() const noexcept { return captureSequence_; }
  void setCaptureSequence(std::uint64_t seq) noexcept { captureSequence_ = seq; }

  /** @brief 兼容旧字段：等价于 time_.pts */
  std::int64_t pts() const noexcept { return time_.pts; }

  /** @brief 生成只读值视图（仅在同步调用期间有效） */
  VideoFrameView view() const noexcept {
    VideoFrameView v;
    v.format = format_;
    v.planeCount = planeCount_;
    v.time = time_;
    v.captureSequence = captureSequence_;
    for (std::size_t i = 0; i < planeCount_ && i < kMaxFramePlanes; ++i) {
      v.planes[i] = PlaneView{data_ + planes_[i].offset, planes_[i].bytes, planes_[i].stride};
    }
    return v;
  }

 private:
  friend class FramePool;
  FrameBuffer(uint8_t* data, std::size_t capacity) : data_(data), capacity_(capacity) {}

  uint8_t* data_ = nullptr;
  std::size_t capacity_ = 0;
  std::size_t size_ = 0;
  FrameFormat format_{};
  std::array<PlaneLayout, kMaxFramePlanes> planes_{};
  std::size_t planeCount_ = 0;
  MediaTime time_{};
  std::uint64_t captureSequence_ = 0;
};

using FramePtr = std::shared_ptr<FrameBuffer>;

/** @brief 仅用于已验证帧 */
inline VideoFrameView videoView(const FrameBuffer& frame) noexcept { return frame.view(); }

/**
 * @brief 帧对象池：固定容量、内存复用、线程安全，提供背压
 */
class FramePool : public std::enable_shared_from_this<FramePool> {
 public:
  static std::shared_ptr<FramePool> create(std::size_t capacityBytes, std::size_t count) {
    return std::shared_ptr<FramePool>(new FramePool(capacityBytes, count));
  }

  /** @brief 阻塞获取一个空闲帧；池关闭返回 nullptr */
  FramePtr acquire() {
    std::unique_lock<std::mutex> lk(mutex_);
    cv_.wait(lk, [this] { return closed_ || hasFree(); });
    if (closed_) return nullptr;
    return takeLocked();
  }

  /** @brief 带超时获取；超时或关闭返回 nullptr */
  FramePtr acquireFor(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lk(mutex_);
    if (!cv_.wait_for(lk, timeout, [this] { return closed_ || hasFree(); })) return nullptr;
    if (closed_) return nullptr;
    return takeLocked();
  }

  /** @brief 非阻塞获取 */
  FramePtr tryAcquire() {
    std::unique_lock<std::mutex> lk(mutex_);
    if (closed_ || !hasFree()) return nullptr;
    return takeLocked();
  }

  /** @brief 关闭池：拒绝新申请并唤醒所有等待者（已借出帧保持有效） */
  void close() {
    {
      std::lock_guard<std::mutex> lk(mutex_);
      closed_ = true;
    }
    cv_.notify_all();
  }

  bool closed() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return closed_;
  }

  std::size_t capacityBytes() const noexcept { return capacityBytes_; }
  std::size_t count() const noexcept { return storage_.size(); }
  /** @brief 当前空闲（可立即借出）的帧槽数量 */
  std::size_t available() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return freeList_.size();
  }
  /** @brief 历史最大同时借出帧数（高水位，用于帧池容量调优） */
  std::size_t peakInUse() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return peakInUse_;
  }

 private:
  FramePool(std::size_t capacityBytes, std::size_t count) : capacityBytes_(capacityBytes) {
    storage_.reserve(count);
    freeList_.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
      storage_.emplace_back(capacityBytes);
      freeList_.push_back(i);
    }
  }

  bool hasFree() const { return !freeList_.empty(); }

  FramePtr takeLocked() {
    const std::size_t idx = freeList_.back();
    freeList_.pop_back();
    const std::size_t inUse = storage_.size() - freeList_.size();
    if (inUse > peakInUse_) peakInUse_ = inUse;
    auto self = shared_from_this();
    return FramePtr(new FrameBuffer(storage_[idx].data(), capacityBytes_),
                    [self, idx](FrameBuffer* fb) {
                      delete fb;
                      self->release(idx);
                    });
  }

  void release(std::size_t idx) {
    {
      std::lock_guard<std::mutex> lk(mutex_);
      freeList_.push_back(idx);
    }
    cv_.notify_one();
  }

  std::size_t capacityBytes_;
  std::vector<std::vector<uint8_t>> storage_;
  std::vector<std::size_t> freeList_;
  std::size_t peakInUse_ = 0;
  bool closed_ = false;
  mutable std::mutex mutex_;
  std::condition_variable cv_;
};

}  // namespace camera_toolkit
