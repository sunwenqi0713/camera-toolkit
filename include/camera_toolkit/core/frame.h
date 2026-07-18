/**
 * @file frame.h
 * @brief 帧所有权模型：FrameView（非拥有视图）+ FrameBuffer（拥有）+ FramePool（对象池）
 *
 * 取代旧的裸 Buffer{void*,int}（非拥有别名指针，"下次调用即失效"）。
 * - FrameView：只读、非拥有，用于把帧数据传给转换/编码等消费者。
 * - FrameBuffer：拥有像素数据（来自 FramePool 的复用内存），RAII，跨线程安全。
 * - FramePool：固定容量的复用池，析构自动归还，提供背压（池空即阻塞/失败）。
 */
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace camera_toolkit {

/**
 * @brief 像素格式（抽象枚举，与任何硬件/三方编码解耦）
 *
 * 到 V4L2 fourcc / FFmpeg AVPixelFormat 的映射集中在基础设施层（src/infra/pixfmt.h），
 * 本枚举的数值不承载任何外部约定，可自由增删。
 */
enum class PixelFormat {
  Unknown = 0,
  YUYV,   /**< YUYV 4:2:2 */
  YUV420, /**< YUV 4:2:0 平面 */
  RGB565, /**< RGB565 */
  RGB24   /**< RGB24 */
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
 * @brief 计算某格式一帧的字节数（用于池大小与校验）
 * @return 字节数；未知格式返回 0
 */
inline size_t bytesForFrame(const FrameFormat& f) {
  const size_t pixels = static_cast<size_t>(f.width) * static_cast<size_t>(f.height);
  switch (f.pixelFormat) {
    case PixelFormat::YUYV:
    case PixelFormat::RGB565:
      return pixels * 2;
    case PixelFormat::YUV420:
      return pixels * 3 / 2;
    case PixelFormat::RGB24:
      return pixels * 3;
    default:
      return 0;
  }
}

/**
 * @brief 非拥有只读帧视图（传给消费者，绝不延长生命周期）
 */
struct FrameView {
  const uint8_t* data = nullptr;
  size_t size = 0;
  FrameFormat format{};
  int64_t pts = 0; /**< 帧时间戳（媒体时基，非墙钟） */

  bool empty() const noexcept { return data == nullptr || size == 0; }
};

class FramePool;

/**
 * @brief 拥有型帧：持有来自 FramePool 的复用像素内存
 *
 * 通过 FramePtr（shared_ptr）在流水线各阶段/线程间安全传递；
 * 最后一个引用析构时，内存自动归还池。
 */
class FrameBuffer {
 public:
  FrameBuffer(const FrameBuffer&) = delete;
  FrameBuffer& operator=(const FrameBuffer&) = delete;

  uint8_t* data() noexcept { return data_; }
  const uint8_t* data() const noexcept { return data_; }

  size_t capacity() const noexcept { return capacity_; }
  size_t size() const noexcept { return size_; }
  void setSize(size_t s) noexcept { size_ = s; }

  const FrameFormat& format() const noexcept { return format_; }
  void setFormat(const FrameFormat& f) noexcept { format_ = f; }

  int64_t pts() const noexcept { return pts_; }
  void setPts(int64_t p) noexcept { pts_ = p; }

  /** @brief 生成只读视图 */
  FrameView view() const noexcept { return FrameView{data_, size_, format_, pts_}; }

 private:
  friend class FramePool;
  FrameBuffer(uint8_t* data, size_t capacity) : data_(data), capacity_(capacity) {}

  uint8_t* data_ = nullptr;
  size_t capacity_ = 0;
  size_t size_ = 0;
  FrameFormat format_{};
  int64_t pts_ = 0;
};

using FramePtr = std::shared_ptr<FrameBuffer>;

/**
 * @brief 帧对象池：固定容量、内存复用、线程安全，提供背压
 *
 * 必须通过 create() 构造（内部依赖 shared_from_this 归还内存）。
 */
class FramePool : public std::enable_shared_from_this<FramePool> {
 public:
  /**
   * @brief 创建帧池
   * @param capacityBytes 每帧容量（字节，通常取 bytesForFrame 的最大值）
   * @param count 池中帧数量（决定在途帧上限，即背压深度）
   */
  static std::shared_ptr<FramePool> create(size_t capacityBytes, size_t count) {
    return std::shared_ptr<FramePool>(new FramePool(capacityBytes, count));
  }

  /**
   * @brief 阻塞获取一个空闲帧
   * @return FramePtr；池被关闭时返回 nullptr
   */
  FramePtr acquire() {
    std::unique_lock<std::mutex> lk(mutex_);
    cv_.wait(lk, [this] { return closed_ || hasFree(); });
    if (closed_) return nullptr;
    return takeLocked();
  }

  /**
   * @brief 带超时获取空闲帧（用于背压：拿不到则丢帧）
   * @return FramePtr；超时或关闭返回 nullptr
   */
  FramePtr acquireFor(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lk(mutex_);
    if (!cv_.wait_for(lk, timeout, [this] { return closed_ || hasFree(); })) {
      return nullptr;  // 超时
    }
    if (closed_) return nullptr;
    return takeLocked();
  }

  /** @brief 非阻塞获取，无空闲则返回 nullptr */
  FramePtr tryAcquire() {
    std::unique_lock<std::mutex> lk(mutex_);
    if (closed_ || !hasFree()) return nullptr;
    return takeLocked();
  }

  /** @brief 关闭池：唤醒所有等待者（用于停机） */
  void close() {
    {
      std::lock_guard<std::mutex> lk(mutex_);
      closed_ = true;
    }
    cv_.notify_all();
  }

  size_t capacityBytes() const noexcept { return capacityBytes_; }
  size_t count() const noexcept { return storage_.size(); }

 private:
  FramePool(size_t capacityBytes, size_t count) : capacityBytes_(capacityBytes) {
    storage_.reserve(count);
    freeList_.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      storage_.emplace_back(capacityBytes);
      freeList_.push_back(i);
    }
  }

  bool hasFree() const { return !freeList_.empty(); }

  FramePtr takeLocked() {
    size_t idx = freeList_.back();
    freeList_.pop_back();

    auto self = shared_from_this();
    // 自定义删除器：归还内存槽并唤醒等待者
    return FramePtr(new FrameBuffer(storage_[idx].data(), capacityBytes_), [self, idx](FrameBuffer* fb) {
      delete fb;
      self->release(idx);
    });
  }

  void release(size_t idx) {
    {
      std::lock_guard<std::mutex> lk(mutex_);
      freeList_.push_back(idx);
    }
    cv_.notify_one();
  }

  size_t capacityBytes_;
  std::vector<std::vector<uint8_t>> storage_; /**< 复用内存槽 */
  std::vector<size_t> freeList_;              /**< 空闲槽索引 */
  bool closed_ = false;
  std::mutex mutex_;
  std::condition_variable cv_;
};

}  // namespace camera_toolkit
