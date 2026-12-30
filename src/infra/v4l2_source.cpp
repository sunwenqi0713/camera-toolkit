/**
 * @file v4l2_source.cpp
 * @brief V4l2Source 的 PIMPL 实现（V4L2 + MMAP 采集）
 */
#include "camera_toolkit/infra/v4l2_source.h"

#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "camera_toolkit/core/logger.h"
#include "capture_time.h"
#include "pixfmt.h"

namespace camera_toolkit {

namespace {

/** @brief 内部初始化错误：携带 ErrorCode，供 create()/reset() 捕获后转为 Result */
struct InitError {
  ErrorCode code;
  std::string detail;
};

int xioctl(int fd, unsigned long request, void* arg) {
  int r;
  do {
    r = ioctl(fd, request, arg);
  } while (r == -1 && errno == EINTR);
  return r;
}

uint32_t toV4L2ControlId(CameraControlId id) {
  switch (id) {
    case CameraControlId::Brightness:
      return V4L2_CID_BRIGHTNESS;
    case CameraControlId::Contrast:
      return V4L2_CID_CONTRAST;
    case CameraControlId::Saturation:
      return V4L2_CID_SATURATION;
  }
  return V4L2_CID_BRIGHTNESS;
}

bool timeExpired(Deadline deadline) { return std::chrono::steady_clock::now() >= deadline; }

/** @brief DQBUF 之后确保内核缓冲区在所有退出路径上归还驱动 */
struct BufferGuard {
  int fd = -1;
  struct v4l2_buffer buf {};
  bool active = true;

  ~BufferGuard() {
    if (active && fd >= 0) {
      (void)xioctl(fd, VIDIOC_QBUF, &buf);
    }
  }

  bool release() {
    active = false;
    if (fd < 0) return false;
    return xioctl(fd, VIDIOC_QBUF, &buf) != -1;
  }
};

}  // namespace

struct BufferInfo {
  void* start = nullptr;
  size_t length = 0;
};

class V4l2Source::Impl {
 public:
  Impl(const SourceParams& params, std::shared_ptr<FramePool> pool) : params_(params), pool_(std::move(pool)) {
    if (!pool_) {
      throw InitError{ErrorCode::InvalidArgument, "FramePool is null"};
    }
    if (params_.frameRate <= 0) {
      throw InitError{ErrorCode::InvalidArgument, "frameRate must be positive"};
    }
    try {
      openAndInit();
    } catch (...) {
      releaseDevice();
      throw;
    }
  }

  Impl(const SourceParams& params, std::size_t frameCount) : params_(params), frameCount_(frameCount) {
    if (frameCount_ == 0) {
      throw InitError{ErrorCode::InvalidArgument, "source frame pool count must be positive"};
    }
    if (params_.frameRate <= 0) {
      throw InitError{ErrorCode::InvalidArgument, "frameRate must be positive"};
    }
    try {
      openAndInit();
    } catch (...) {
      releaseDevice();
      throw;
    }
  }

  ~Impl() {
    releaseDevice();
    log::info("V4l2Source closed");
  }

  Result<void> start() {
    if (cancelled_.load(std::memory_order_acquire)) {
      return makeError(ErrorCode::Cancelled, "source cancelled");
    }
    if (fd_ < 0) {
      return makeError(ErrorCode::DeviceError, "device not open");
    }
    for (unsigned int i = 0; i < buffers_.size(); ++i) {
      struct v4l2_buffer buf{};
      buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      buf.memory = V4L2_MEMORY_MMAP;
      buf.index = i;
      if (xioctl(fd_, VIDIOC_QBUF, &buf) == -1) {
        return makeError(ErrorCode::DeviceError,
                         "VIDIOC_QBUF failed for index " + std::to_string(i) + ": " + std::strerror(errno));
      }
    }
    v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd_, VIDIOC_STREAMON, &type) == -1) {
      return makeError(ErrorCode::DeviceError, std::string("VIDIOC_STREAMON failed: ") + std::strerror(errno));
    }
    timeTracker_.reset();  // 每条新流从首帧重新起算媒体时间原点
    log::info("V4l2Source started");
    return ok();
  }

  Result<void> stop() {
    if (fd_ < 0) return ok();
    v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd_, VIDIOC_STREAMOFF, &type) == -1) {
      return makeError(ErrorCode::DeviceError, std::string("VIDIOC_STREAMOFF failed: ") + std::strerror(errno));
    }
    log::info("V4l2Source stopped");
    return ok();
  }

  Result<FramePtr> nextFrame(Duration timeout) {
    if (cancelled_.load(std::memory_order_acquire)) {
      return makeError(ErrorCode::Cancelled, "source cancelled");
    }
    if (fd_ < 0) {
      return makeError(ErrorCode::DeviceError, "device not open");
    }
    const Deadline deadline = std::chrono::steady_clock::now() + timeout;

    // 分片 poll 以便 cancel() 及时唤醒（不关闭 fd，避免并发竞态）
    while (true) {
      if (cancelled_.load(std::memory_order_acquire)) {
        return makeError(ErrorCode::Cancelled, "source cancelled");
      }
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) return makeError(ErrorCode::Timeout, "no frame");
      const auto remainMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
      const int slice = static_cast<int>(std::min<long long>(remainMs, 20));

      pollfd pfd{};
      pfd.fd = fd_;
      pfd.events = POLLIN;
      const int pr = ::poll(&pfd, 1, slice < 0 ? 0 : slice);
      if (pr < 0) {
        if (errno == EINTR) continue;
        return makeError(ErrorCode::DeviceError, std::string("poll failed: ") + std::strerror(errno));
      }
      if (pr == 0) continue;
      if ((pfd.revents & (POLLERR | POLLNVAL)) != 0) {
        return makeError(ErrorCode::DeviceError, "poll reported device error");
      }
      break;  // POLLIN / POLLHUP：交给 DQBUF 返回真实错误
    }

    // 先从帧池取得输出帧（有界等待）再 DQBUF：不得持有驱动缓冲区等待下游
    const auto now = std::chrono::steady_clock::now();
    Duration acquireTimeout{1};
    if (now < deadline) {
      acquireTimeout = std::chrono::duration_cast<Duration>(deadline - now);
      if (acquireTimeout.count() <= 0) acquireTimeout = Duration{1};
    }
    FramePtr frame = pool_->acquireFor(acquireTimeout);
    if (!frame) {
      return makeError(ErrorCode::OutOfBuffers, "frame pool exhausted");
    }

    struct v4l2_buffer buf{};
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd_, VIDIOC_DQBUF, &buf) == -1) {
      if (errno == EAGAIN) return makeError(ErrorCode::Timeout, "no frame");
      return makeError(ErrorCode::DeviceError, std::string("VIDIOC_DQBUF failed: ") + std::strerror(errno));
    }
    BufferGuard guard{fd_, buf};
    if (buf.index >= buffers_.size()) {
      return makeError(ErrorCode::DeviceError, "V4L2 buffer index out of range: " + std::to_string(buf.index));
    }
    // 回退出队时刻（微秒）：设备时间戳不可信时用它作为单调采集时刻
    const auto dequeueUs = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();

    if (!fillFrame(*frame, buffers_[buf.index])) {
      return makeError(ErrorCode::DeviceError, "V4L2 buffer does not match negotiated format layout");
    }

    detail::CaptureTimestamp ts;
    ts.captureMonotonicUs = dequeueUs;
    ts.deviceTimestampUs = static_cast<std::int64_t>(buf.timestamp.tv_sec) * 1000000 +
                           static_cast<std::int64_t>(buf.timestamp.tv_usec);
    ts.hasDeviceTimestamp = buf.timestamp.tv_sec != 0 || buf.timestamp.tv_usec != 0;
#ifdef V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC
    ts.deviceMonotonic = (buf.flags & V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC) != 0;
#else
    ts.deviceMonotonic = false;
#endif
    frame->setTime(timeTracker_.next(ts));

    if (!guard.release()) {
      return makeError(ErrorCode::DeviceError, std::string("VIDIOC_QBUF failed: ") + std::strerror(errno));
    }
    return frame;
  }

  Result<void> reset(Deadline deadline) {
    if (cancelled_.load(std::memory_order_acquire)) {
      return makeError(ErrorCode::Cancelled, "source cancelled");
    }
    if (timeExpired(deadline)) return makeError(ErrorCode::Timeout, "reset deadline exceeded");

    if (fd_ != -1) {
      v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      (void)xioctl(fd_, VIDIOC_STREAMOFF, &type);
    }
    releaseDevice();

    if (timeExpired(deadline)) return makeError(ErrorCode::Timeout, "reset deadline exceeded");
    if (cancelled_.load(std::memory_order_acquire)) {
      return makeError(ErrorCode::Cancelled, "source cancelled");
    }
    try {
      openAndInit();
    } catch (const InitError& e) {
      releaseDevice();
      return makeError(e.code, e.detail);
    } catch (const std::exception& e) {
      releaseDevice();
      return makeError(ErrorCode::DeviceError, std::string("V4l2Source reset failed: ") + e.what());
    }

    if (cancelled_.load(std::memory_order_acquire)) {
      releaseDevice();
      return makeError(ErrorCode::Cancelled, "source cancelled");
    }
    if (timeExpired(deadline)) {
      releaseDevice();
      return makeError(ErrorCode::Timeout, "reset deadline exceeded");
    }
    auto sr = start();
    if (!sr) {
      releaseDevice();
      return sr;
    }
    return ok();
  }

  void cancel() noexcept { cancelled_.store(true, std::memory_order_release); }

  FrameFormat format() const { return actualFormat_; }

  std::shared_ptr<FramePool> framePool() const { return pool_; }

  std::optional<ControlRange> queryControl(uint32_t controlId) const {
    struct v4l2_queryctrl qctrl{};
    qctrl.id = controlId;
    if (fd_ < 0 || ioctl(fd_, VIDIOC_QUERYCTRL, &qctrl) < 0) {
      return std::nullopt;
    }
    ControlRange range;
    range.min = qctrl.minimum;
    range.max = qctrl.maximum;
    range.step = qctrl.step;
    return range;
  }

  Result<int> getControl(uint32_t controlId) const {
    struct v4l2_control ctrl{};
    ctrl.id = controlId;
    if (fd_ < 0 || ioctl(fd_, VIDIOC_G_CTRL, &ctrl) < 0) {
      return makeError(ErrorCode::DeviceError, std::string("VIDIOC_G_CTRL failed: ") + std::strerror(errno));
    }
    return ctrl.value;
  }

  Result<void> setControl(uint32_t controlId, int value) {
    struct v4l2_control ctrl{};
    ctrl.id = controlId;
    ctrl.value = value;
    if (fd_ < 0 || ioctl(fd_, VIDIOC_S_CTRL, &ctrl) < 0) {
      return makeError(ErrorCode::DeviceError, std::string("VIDIOC_S_CTRL failed: ") + std::strerror(errno));
    }
    return ok();
  }

 private:
  /** @brief 按实际格式/行跨距与驱动 sizeimage 计算单帧所需容量上界 */
  static std::size_t requiredFrameCapacity(const FrameFormat& fmt, int imageSize, int bytesPerLine) {
    std::size_t capacity = imageSize > 0 ? static_cast<std::size_t>(imageSize) : 0;
    const std::size_t width = static_cast<std::size_t>(fmt.width);
    const std::size_t height = static_cast<std::size_t>(fmt.height);
    if (width == 0 || height == 0) return 0;
    if (fmt.pixelFormat == PixelFormat::YUV420) {
      const std::size_t yStride = bytesPerLine > 0 ? static_cast<std::size_t>(bytesPerLine) : width;
      if (yStride < width || (yStride % 2) != 0 || (height % 2) != 0) return 0;
      const std::size_t chromaStride = yStride / 2;
      const std::size_t yBytes = (height - 1) * yStride + width;
      const std::size_t cBytes = (height / 2 - 1) * chromaStride + width / 2;
      const std::size_t layoutBytes = yBytes + 2 * cBytes;
      if (layoutBytes > capacity) capacity = layoutBytes;
    } else {
      const std::size_t rowBytes = planeRowBytes(fmt.pixelFormat, fmt.width, 0);
      if (rowBytes == 0) return 0;
      const std::size_t stride = bytesPerLine > 0 ? static_cast<std::size_t>(bytesPerLine) : rowBytes;
      if (stride < rowBytes) return 0;
      const std::size_t layoutBytes = (height - 1) * stride + rowBytes;
      if (layoutBytes > capacity) capacity = layoutBytes;
    }
    return capacity;
  }

  void openAndInit() {
    struct stat st;
    if (stat(params_.deviceName.c_str(), &st) == -1) {
      throw InitError{ErrorCode::DeviceNotFound,
                      "Cannot identify video device " + params_.deviceName + ": " + std::strerror(errno)};
    }
    if (!S_ISCHR(st.st_mode)) {
      throw InitError{ErrorCode::DeviceNotFound, params_.deviceName + " is not a char device"};
    }

    fd_ = open(params_.deviceName.c_str(), O_RDWR | O_NONBLOCK, 0);
    if (fd_ == -1) {
      throw InitError{ErrorCode::DeviceNotFound,
                      "Cannot open device " + params_.deviceName + ": " + std::strerror(errno)};
    }
    log::info("V4l2Source opened: " + params_.deviceName);

    initDevice();
    log::info("V4l2Source initialized");

    if (!pool_) {
      // 内部创建：按协商得到的实际格式、行跨距与 sizeimage 计算容量
      const std::size_t capacity = requiredFrameCapacity(actualFormat_, imageSize_, bytesPerLine_);
      if (capacity == 0) {
        throw InitError{ErrorCode::UnsupportedFormat, "device returned unsupported frame layout"};
      }
      pool_ = FramePool::create(capacity, frameCount_);
    }
    if (pool_->capacityBytes() < static_cast<size_t>(imageSize_)) {
      throw InitError{ErrorCode::InvalidArgument,
                      "FramePool capacity (" + std::to_string(pool_->capacityBytes()) +
                          ") < V4L2 sizeimage (" + std::to_string(imageSize_) + ")"};
    }
    const std::size_t layoutCapacity = requiredFrameCapacity(actualFormat_, imageSize_, bytesPerLine_);
    if (layoutCapacity == 0 || pool_->capacityBytes() < layoutCapacity) {
      throw InitError{ErrorCode::InvalidArgument,
                      "FramePool capacity (" + std::to_string(pool_->capacityBytes()) +
                          ") < negotiated frame layout (" + std::to_string(layoutCapacity) + ")"};
    }
  }

  void releaseDevice() {
    uninitDevice();
    if (fd_ != -1) {
      close(fd_);
      fd_ = -1;
    }
  }

  void initDevice() {
    struct v4l2_capability cap{};
    if (xioctl(fd_, VIDIOC_QUERYCAP, &cap) == -1) {
      throw InitError{ErrorCode::DeviceError, params_.deviceName + " is not a V4L2 device: " + std::strerror(errno)};
    }
    if (!(cap.capabilities & V4L2_CAP_VIDEO_CAPTURE)) {
      throw InitError{ErrorCode::DeviceError, params_.deviceName + " is not a video capture device"};
    }
    if (!(cap.capabilities & V4L2_CAP_STREAMING)) {
      throw InitError{ErrorCode::DeviceError, params_.deviceName + " does not support streaming"};
    }

    struct v4l2_cropcap cropcap{};
    cropcap.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd_, VIDIOC_CROPCAP, &cropcap) == 0) {
      struct v4l2_crop crop{};
      crop.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      crop.c = cropcap.defrect;
      if (xioctl(fd_, VIDIOC_S_CROP, &crop) == 0) {
        log::info("Set crop to (" + std::to_string(crop.c.left) + ", " + std::to_string(crop.c.top) + ", " +
                  std::to_string(crop.c.width) + ", " + std::to_string(crop.c.height) + ")");
      }
    }

    struct v4l2_format fmt{};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = params_.width;
    fmt.fmt.pix.height = params_.height;
    fmt.fmt.pix.pixelformat = toV4L2Format(params_.pixelFormat);
    fmt.fmt.pix.field = V4L2_FIELD_INTERLACED;
    if (xioctl(fd_, VIDIOC_S_FMT, &fmt) == -1) {
      throw InitError{ErrorCode::DeviceError, std::string("VIDIOC_S_FMT failed: ") + std::strerror(errno)};
    }

    // 实际输入以设备协商结果为准（宽高/像素格式可能与请求不同），由工厂按实际格式推导计划
    if (static_cast<int>(fmt.fmt.pix.width) != params_.width ||
        static_cast<int>(fmt.fmt.pix.height) != params_.height) {
      log::warn("V4l2Source: device negotiated " + std::to_string(fmt.fmt.pix.width) + "x" +
                std::to_string(fmt.fmt.pix.height) + " instead of requested " +
                std::to_string(params_.width) + "x" + std::to_string(params_.height));
    }
    if (fmt.fmt.pix.pixelformat != toV4L2Format(params_.pixelFormat)) {
      log::warn("V4l2Source: device negotiated pixel format " + std::to_string(fmt.fmt.pix.pixelformat) +
                " instead of requested " + std::to_string(toV4L2Format(params_.pixelFormat)));
    }

    // 记录实际协商格式与行跨距（驱动可能返回对齐后的 bytesperline）
    FrameFormat actual{};
    actual.pixelFormat = fromV4L2Format(fmt.fmt.pix.pixelformat);
    actual.width = static_cast<int>(fmt.fmt.pix.width);
    actual.height = static_cast<int>(fmt.fmt.pix.height);
    if (actual.pixelFormat == PixelFormat::Unknown || !isValidFormat(actual)) {
      throw InitError{ErrorCode::UnsupportedFormat, "device returned unsupported or invalid pixel format"};
    }
    actualFormat_ = actual;
    imageSize_ = static_cast<int>(fmt.fmt.pix.sizeimage);
    bytesPerLine_ = static_cast<int>(fmt.fmt.pix.bytesperline);

    struct v4l2_streamparm sparam{};
    sparam.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    sparam.parm.capture.capturemode = V4L2_MODE_HIGHQUALITY;
    sparam.parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
    sparam.parm.capture.timeperframe.denominator = params_.frameRate;
    sparam.parm.capture.timeperframe.numerator = 1;
    if (xioctl(fd_, VIDIOC_S_PARM, &sparam) == -1) {
      log::warn("Set capture params failed, frame rate may not be applied");
    }

    int input = 1;
    if (ioctl(fd_, VIDIOC_S_INPUT, &input) < 0) {
      // 忽略：部分设备不支持多输入
    }

    initMmap();
  }

  void initMmap() {
    struct v4l2_requestbuffers req{};
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd_, VIDIOC_REQBUFS, &req) == -1) {
      throw InitError{ErrorCode::DeviceError,
                      params_.deviceName + " does not support memory mapping: " + std::strerror(errno)};
    }
    if (req.count < 2) {
      throw InitError{ErrorCode::DeviceError, "Insufficient buffer memory on " + params_.deviceName};
    }

    buffers_.resize(req.count);
    for (unsigned int i = 0; i < req.count; ++i) {
      struct v4l2_buffer buf{};
      buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      buf.memory = V4L2_MEMORY_MMAP;
      buf.index = i;
      if (xioctl(fd_, VIDIOC_QUERYBUF, &buf) == -1) {
        throw InitError{ErrorCode::DeviceError,
                        "VIDIOC_QUERYBUF failed for index " + std::to_string(i) + ": " + std::strerror(errno)};
      }
      buffers_[i].length = buf.length;
      buffers_[i].start = mmap(nullptr, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, buf.m.offset);
      if (buffers_[i].start == MAP_FAILED) {
        buffers_[i].start = nullptr;
        throw InitError{ErrorCode::DeviceError,
                        "Memory map failed for index " + std::to_string(i) + ": " + std::strerror(errno)};
      }
    }
    log::info("Device initialized with " + std::to_string(buffers_.size()) + " buffers");
  }

  void uninitDevice() {
    for (auto& buffer : buffers_) {
      if (buffer.start && buffer.start != MAP_FAILED) {
        munmap(buffer.start, buffer.length);
      }
    }
    buffers_.clear();
    log::info("Device uninitialized");
  }

  /**
   * @brief 按协商格式与行跨距把 MMAP 缓冲拷贝到拥有型帧（逐行拷贝，不越界）
   * @return 布局/尺寸不合法或超出缓冲容量返回 false
   */
  bool fillFrame(FrameBuffer& frame, const BufferInfo& buffer) const {
    if (buffer.start == nullptr || imageSize_ <= 0) return false;
    const size_t srcSize = std::min(static_cast<size_t>(imageSize_), buffer.length);
    const FrameFormat fmt = actualFormat_;
    const size_t width = static_cast<size_t>(fmt.width);
    const size_t height = static_cast<size_t>(fmt.height);
    const uint8_t* src = static_cast<const uint8_t*>(buffer.start);

    frame.setFormat(fmt);

    if (fmt.pixelFormat == PixelFormat::YUV420) {
      const size_t yStride = bytesPerLine_ > 0 ? static_cast<size_t>(bytesPerLine_) : width;
      if (yStride < width) return false;
      if (yStride == width) {
        const size_t total = bytesForFrame(fmt);
        if (total == 0 || total > srcSize || total > frame.capacity()) return false;
        std::memcpy(frame.data(), src, total);
        frame.setSize(total);
        return true;
      }
      if ((yStride % 2) != 0 || (height % 2) != 0) return false;
      const size_t chromaStride = yStride / 2;
      const size_t chromaWidth = width / 2;
      const size_t chromaRows = height / 2;
      const size_t yBytes = (height - 1) * yStride + width;
      const size_t cBytes = (chromaRows - 1) * chromaStride + chromaWidth;
      const size_t uOffset = yStride * height;
      const size_t vOffset = uOffset + chromaStride * chromaRows;
      if (vOffset + cBytes > srcSize) return false;

      std::array<PlaneLayout, kMaxFramePlanes> layout{};
      layout[0] = PlaneLayout{0, yBytes, yStride};
      layout[1] = PlaneLayout{yBytes, cBytes, chromaStride};
      layout[2] = PlaneLayout{yBytes + cBytes, cBytes, chromaStride};
      if (!frame.setPlaneLayout(3, layout)) return false;

      for (size_t r = 0; r < height; ++r) {
        std::memcpy(frame.data() + r * yStride, src + r * yStride, width);
      }
      for (size_t r = 0; r < chromaRows; ++r) {
        std::memcpy(frame.data() + yBytes + r * chromaStride, src + uOffset + r * chromaStride, chromaWidth);
        std::memcpy(frame.data() + yBytes + cBytes + r * chromaStride, src + vOffset + r * chromaStride,
                    chromaWidth);
      }
      frame.setSize(yBytes + 2 * cBytes);
      return true;
    }

    // 单平面打包格式（YUYV/RGB565/RGB24）
    const size_t rowBytes = planeRowBytes(fmt.pixelFormat, fmt.width, 0);
    if (rowBytes == 0 || rowBytes > width * 4) return false;
    const size_t stride = bytesPerLine_ > 0 ? static_cast<size_t>(bytesPerLine_) : rowBytes;
    if (stride < rowBytes) return false;
    const size_t needed = (height - 1) * stride + rowBytes;
    if (needed > srcSize) return false;
    if (stride == rowBytes) {
      if (needed > frame.capacity()) return false;
      std::memcpy(frame.data(), src, needed);
    } else {
      std::array<PlaneLayout, kMaxFramePlanes> layout{};
      layout[0] = PlaneLayout{0, needed, stride};
      if (!frame.setPlaneLayout(1, layout)) return false;
      for (size_t r = 0; r < height; ++r) {
        std::memcpy(frame.data() + r * stride, src + r * stride, rowBytes);
      }
    }
    frame.setSize(needed);
    return true;
  }

  SourceParams params_;
  std::shared_ptr<FramePool> pool_;
  std::size_t frameCount_ = 0;
  int fd_ = -1;
  int imageSize_ = 0;
  int bytesPerLine_ = 0;
  FrameFormat actualFormat_{};  ///< 协商后的实际格式（format() 返回）
  std::vector<BufferInfo> buffers_;
  detail::CaptureTimeTracker timeTracker_;
  std::atomic<bool> cancelled_{false};
};

V4l2Source::V4l2Source(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

V4l2Source::~V4l2Source() = default;

Result<std::unique_ptr<V4l2Source>> V4l2Source::create(const SourceParams& params, std::shared_ptr<FramePool> pool) {
  try {
    auto impl = std::make_unique<Impl>(params, std::move(pool));
    return std::unique_ptr<V4l2Source>(new V4l2Source(std::move(impl)));
  } catch (const InitError& e) {
    return makeError(e.code, e.detail);
  } catch (const std::exception& e) {
    return makeError(ErrorCode::DeviceError, std::string("V4l2Source init failed: ") + e.what());
  } catch (...) {
    return makeError(ErrorCode::DeviceError, "V4l2Source init failed: unknown exception");
  }
}

Result<std::unique_ptr<V4l2Source>> V4l2Source::create(const SourceParams& params, std::size_t frameCount) {
  try {
    auto impl = std::make_unique<Impl>(params, frameCount);
    return std::unique_ptr<V4l2Source>(new V4l2Source(std::move(impl)));
  } catch (const InitError& e) {
    return makeError(e.code, e.detail);
  } catch (const std::exception& e) {
    return makeError(ErrorCode::DeviceError, std::string("V4l2Source init failed: ") + e.what());
  } catch (...) {
    return makeError(ErrorCode::DeviceError, "V4l2Source init failed: unknown exception");
  }
}

Result<void> V4l2Source::start() { return impl_->start(); }

Result<void> V4l2Source::stop() { return impl_->stop(); }

Result<FramePtr> V4l2Source::nextFrame(Duration timeout) { return impl_->nextFrame(timeout); }

Result<void> V4l2Source::reset(Deadline deadline) { return impl_->reset(deadline); }

void V4l2Source::cancel() noexcept { impl_->cancel(); }

FrameFormat V4l2Source::format() const { return impl_->format(); }

std::shared_ptr<FramePool> V4l2Source::framePool() const { return impl_->framePool(); }

std::optional<ControlRange> V4l2Source::range(CameraControlId id) const {
  return impl_->queryControl(toV4L2ControlId(id));
}

Result<int> V4l2Source::get(CameraControlId id) const { return impl_->getControl(toV4L2ControlId(id)); }

Result<void> V4l2Source::set(CameraControlId id, int value) {
  return impl_->setControl(toV4L2ControlId(id), value);
}

}  // namespace camera_toolkit
