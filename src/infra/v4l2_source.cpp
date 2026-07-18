/**
 * @file v4l2_source.cpp
 * @brief V4l2Source 的 PIMPL 实现（V4L2 + MMAP 采集）
 */
#include "camera_toolkit/infra/v4l2_source.h"

#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <string>
#include <vector>

#include "camera_toolkit/core/logger.h"
#include "pixfmt.h"

namespace camera_toolkit {

namespace {

/**
 * @brief 内部初始化错误：携带 ErrorCode，供 create() 捕获后转为 Result
 *
 * 仅在构造期使用，绝不逃逸出 create() 接口。
 */
struct InitError {
  ErrorCode code;    /**< 错误码 */
  std::string detail; /**< 错误详情（含 strerror） */
};

/**
 * @brief 带中断重试的 ioctl 封装
 * @param fd 文件描述符
 * @param request ioctl 请求码
 * @param arg 参数指针
 * @return ioctl 返回值
 */
int xioctl(int fd, unsigned long request, void* arg) {
  int r;
  do {
    r = ioctl(fd, request, arg);
  } while (r == -1 && errno == EINTR);
  return r;
}

/**
 * @brief 将 CameraControlId 映射为 V4L2 控制 ID
 * @param id 图像控制项
 * @return 对应的 V4L2_CID_*
 */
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

}  // anonymous namespace

/**
 * @brief MMAP 缓冲区信息
 */
struct BufferInfo {
  void* start = nullptr; /**< 映射起始地址 */
  size_t length = 0;     /**< 映射长度 */
};

/**
 * @brief V4l2Source 的 PIMPL 实现
 */
class V4l2Source::Impl {
 public:
  /**
   * @brief 构造：检查设备、打开、初始化格式与内存映射
   * @param params 采集参数
   * @param pool 帧池
   * @throws InitError 设备检查/打开/初始化失败或帧池容量不足时抛出
   */
  Impl(const SourceParams& params, std::shared_ptr<FramePool> pool)
      : params_(params), pool_(std::move(pool)) {
    if (!pool_) {
      throw InitError{ErrorCode::InvalidArgument, "FramePool is null"};
    }
    openAndInit();
  }

  /**
   * @brief 析构：解除映射并关闭设备
   */
  ~Impl() {
    releaseDevice();
    log::info("V4l2Source closed");
  }

  /**
   * @brief 开始采集流：入队全部缓冲区并 STREAMON
   */
  Result<void> start() {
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
    log::info("V4l2Source started");
    return ok();
  }

  /**
   * @brief 停止采集流：STREAMOFF
   */
  Result<void> stop() {
    v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd_, VIDIOC_STREAMOFF, &type) == -1) {
      return makeError(ErrorCode::DeviceError, std::string("VIDIOC_STREAMOFF failed: ") + std::strerror(errno));
    }
    log::info("V4l2Source stopped");
    return ok();
  }

  /**
   * @brief 获取下一帧
   *
   * 使用 select() 等待，DQBUF 取出内核缓冲区后立即拷贝进帧池并 QBUF 归还内核，
   * 不跨调用持有内核缓冲区（修复旧代码的重入队竞态）。
   * @param timeout 等待超时
   */
  Result<FramePtr> nextFrame(Duration timeout) {
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(fd_, &fds);

    struct timeval tv{};
    tv.tv_sec = static_cast<long>(timeout.count() / 1000);
    tv.tv_usec = static_cast<long>((timeout.count() % 1000) * 1000);

    int ret = select(fd_ + 1, &fds, nullptr, nullptr, &tv);
    if (ret == -1) {
      return makeError(ErrorCode::DeviceError, std::string("select failed: ") + std::strerror(errno));
    }
    if (ret == 0) {
      return makeError(ErrorCode::Timeout, "no frame");
    }

    // 从队列取出一个已填充的缓冲区
    struct v4l2_buffer buf{};
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd_, VIDIOC_DQBUF, &buf) == -1) {
      if (errno == EAGAIN) {
        return makeError(ErrorCode::Timeout, "no frame");
      }
      return makeError(ErrorCode::DeviceError, std::string("VIDIOC_DQBUF failed: ") + std::strerror(errno));
    }

    if (buf.index >= buffers_.size()) {
      return makeError(ErrorCode::DeviceError, "V4L2 buffer index out of range: " + std::to_string(buf.index));
    }

    // 从帧池获取拥有型帧（背压：拿不到即丢帧）
    FramePtr frame = pool_->acquireFor(timeout);
    if (!frame) {
      // 拿不到帧池槽位：先把内核缓冲区归还，避免占用
      xioctl(fd_, VIDIOC_QBUF, &buf);
      return makeError(ErrorCode::OutOfBuffers, "frame pool exhausted");
    }

    // 拷贝 mmap 数据到帧池内存
    std::memcpy(frame->data(), buffers_[buf.index].start, static_cast<size_t>(imageSize_));

    // 立即将内核缓冲区归还驱动（不跨调用持有）
    if (xioctl(fd_, VIDIOC_QBUF, &buf) == -1) {
      return makeError(ErrorCode::DeviceError, std::string("VIDIOC_QBUF failed: ") + std::strerror(errno));
    }

    frame->setSize(static_cast<size_t>(imageSize_));
    frame->setFormat(FrameFormat{params_.pixelFormat, params_.width, params_.height});
    frame->setPts(frameCounter_++);
    return frame;
  }

  /**
   * @brief 故障恢复：完全释放旧设备并重新打开/初始化，随后恢复采集流
   *
   * 用于 nextFrame 返回 DeviceError（如 USB 拔插）后的自愈：旧 fd 已不可用，
   * 必须走完整的 close → open → init → STREAMON 流程。
   */
  Result<void> reset() {
    // 尽力停流（设备可能已消失，失败可忽略）
    if (fd_ != -1) {
      v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      xioctl(fd_, VIDIOC_STREAMOFF, &type);
    }
    releaseDevice();

    try {
      openAndInit();
    } catch (const InitError& e) {
      return makeError(e.code, e.detail);
    } catch (const std::exception& e) {
      return makeError(ErrorCode::DeviceError, std::string("V4l2Source reset failed: ") + e.what());
    }
    return start();  // 恢复采集流：QBUF 全部缓冲 + STREAMON
  }

  /**
   * @brief 采集帧格式
   */
  FrameFormat format() const {
    return FrameFormat{params_.pixelFormat, params_.width, params_.height};
  }

  /**
   * @brief 查询控制参数范围
   * @param controlId V4L2 控制 ID
   * @return 支持时返回 ControlRange，否则返回 nullopt
   */
  std::optional<ControlRange> queryControl(uint32_t controlId) const {
    struct v4l2_queryctrl qctrl{};
    qctrl.id = controlId;
    if (ioctl(fd_, VIDIOC_QUERYCTRL, &qctrl) < 0) {
      return std::nullopt;
    }
    ControlRange range;
    range.min = qctrl.minimum;
    range.max = qctrl.maximum;
    range.step = qctrl.step;
    return range;
  }

  /**
   * @brief 获取控制参数值
   * @param controlId V4L2 控制 ID
   * @return 成功返回值；ioctl 失败返回 DeviceError
   */
  Result<int> getControl(uint32_t controlId) const {
    struct v4l2_control ctrl{};
    ctrl.id = controlId;
    if (ioctl(fd_, VIDIOC_G_CTRL, &ctrl) < 0) {
      return makeError(ErrorCode::DeviceError, std::string("VIDIOC_G_CTRL failed: ") + std::strerror(errno));
    }
    return ctrl.value;
  }

  /**
   * @brief 设置控制参数值
   * @param controlId V4L2 控制 ID
   * @param value 控制值
   * @return 成功返回 ok()；ioctl 失败返回 DeviceError
   */
  Result<void> setControl(uint32_t controlId, int value) {
    struct v4l2_control ctrl{};
    ctrl.id = controlId;
    ctrl.value = value;
    if (ioctl(fd_, VIDIOC_S_CTRL, &ctrl) < 0) {
      return makeError(ErrorCode::DeviceError, std::string("VIDIOC_S_CTRL failed: ") + std::strerror(errno));
    }
    return ok();
  }

 private:
  /**
   * @brief 打开并初始化设备（构造与 reset 共用）
   * @throws InitError 设备检查/打开/初始化/帧池容量校验失败时抛出
   */
  void openAndInit() {
    // 检查设备
    struct stat st;
    if (stat(params_.deviceName.c_str(), &st) == -1) {
      throw InitError{ErrorCode::DeviceNotFound,
                      "Cannot identify video device " + params_.deviceName + ": " + std::strerror(errno)};
    }
    if (!S_ISCHR(st.st_mode)) {
      throw InitError{ErrorCode::DeviceNotFound, params_.deviceName + " is not a char device"};
    }

    // 打开设备
    fd_ = open(params_.deviceName.c_str(), O_RDWR | O_NONBLOCK, 0);
    if (fd_ == -1) {
      throw InitError{ErrorCode::DeviceNotFound,
                      "Cannot open device " + params_.deviceName + ": " + std::strerror(errno)};
    }
    log::info("V4l2Source opened: " + params_.deviceName);

    initDevice();
    log::info("V4l2Source initialized");

    // 校验帧池容量：必须能容纳一整帧 V4L2 图像
    if (pool_->capacityBytes() < static_cast<size_t>(imageSize_)) {
      throw InitError{ErrorCode::InvalidArgument,
                      "FramePool capacity (" + std::to_string(pool_->capacityBytes()) +
                          ") < V4L2 sizeimage (" + std::to_string(imageSize_) + ")"};
    }
  }

  /**
   * @brief 释放设备资源：解除映射并关闭 fd（析构与 reset 共用）
   */
  void releaseDevice() {
    uninitDevice();
    if (fd_ != -1) {
      close(fd_);
      fd_ = -1;
    }
  }

  /**
   * @brief 初始化设备：能力查询、裁剪、格式、流参数、内存映射
   * @throws InitError 初始化失败时抛出
   */
  void initDevice() {
    // 查询设备能力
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

    // 设置裁剪（可选）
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

    // 设置格式
    struct v4l2_format fmt{};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = params_.width;
    fmt.fmt.pix.height = params_.height;
    fmt.fmt.pix.pixelformat = toV4L2Format(params_.pixelFormat);
    fmt.fmt.pix.field = V4L2_FIELD_INTERLACED;
    if (xioctl(fd_, VIDIOC_S_FMT, &fmt) == -1) {
      throw InitError{ErrorCode::DeviceError, std::string("VIDIOC_S_FMT failed: ") + std::strerror(errno)};
    }

    imageSize_ = fmt.fmt.pix.sizeimage;

    if (static_cast<int>(fmt.fmt.pix.width) != params_.width ||
        static_cast<int>(fmt.fmt.pix.height) != params_.height) {
      throw InitError{ErrorCode::DeviceError,
                      "Set resolution to (" + std::to_string(params_.width) + ", " +
                          std::to_string(params_.height) + ") failed, camera supports (" +
                          std::to_string(fmt.fmt.pix.width) + ", " + std::to_string(fmt.fmt.pix.height) + ")"};
    }

    // 设置流参数（帧率）
    struct v4l2_streamparm sparam{};
    sparam.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    sparam.parm.capture.capturemode = V4L2_MODE_HIGHQUALITY;
    sparam.parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
    sparam.parm.capture.timeperframe.denominator = params_.frameRate;
    sparam.parm.capture.timeperframe.numerator = 1;
    if (xioctl(fd_, VIDIOC_S_PARM, &sparam) == -1) {
      log::warn("Set capture params failed, frame rate may not be applied");
    }

    // 设置输入（非关键错误）
    int input = 1;
    if (ioctl(fd_, VIDIOC_S_INPUT, &input) < 0) {
      // 忽略：部分设备不支持多输入
    }

    initMmap();
  }

  /**
   * @brief 初始化内存映射
   * @throws InitError 内存映射失败时抛出
   */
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
        throw InitError{ErrorCode::DeviceError,
                        "Memory map failed for index " + std::to_string(i) + ": " + std::strerror(errno)};
      }
    }
    log::info("Device initialized with " + std::to_string(buffers_.size()) + " buffers");
  }

  /**
   * @brief 反初始化设备：解除内存映射
   */
  void uninitDevice() {
    for (auto& buffer : buffers_) {
      if (buffer.start && buffer.start != MAP_FAILED) {
        munmap(buffer.start, buffer.length);
      }
    }
    buffers_.clear();
    log::info("Device uninitialized");
  }

  SourceParams params_;              /**< 采集参数 */
  std::shared_ptr<FramePool> pool_;  /**< 帧池（nextFrame 产出拥有型帧） */
  int fd_ = -1;                      /**< 文件描述符 */
  int imageSize_ = 0;                /**< 单帧字节数（V4L2 sizeimage） */
  std::vector<BufferInfo> buffers_;  /**< MMAP 缓冲区列表 */
  int64_t frameCounter_ = 0;         /**< 帧计数器（作为 pts） */
};

// ============================================================================
// 公共接口实现
// ============================================================================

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

Result<void> V4l2Source::start() { return impl_->start(); }

Result<void> V4l2Source::stop() { return impl_->stop(); }

Result<FramePtr> V4l2Source::nextFrame(Duration timeout) { return impl_->nextFrame(timeout); }

Result<void> V4l2Source::reset() { return impl_->reset(); }

FrameFormat V4l2Source::format() const { return impl_->format(); }

std::optional<ControlRange> V4l2Source::range(CameraControlId id) const {
  return impl_->queryControl(toV4L2ControlId(id));
}

Result<int> V4l2Source::get(CameraControlId id) const { return impl_->getControl(toV4L2ControlId(id)); }

Result<void> V4l2Source::set(CameraControlId id, int value) {
  return impl_->setControl(toV4L2ControlId(id), value);
}

}  // namespace camera_toolkit
