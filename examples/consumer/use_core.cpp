/**
 * @file use_core.cpp
 * @brief 仅核心消费者：只用 core 头（Result / FramePool / FrameBuffer），
 *        链接 camera_toolkit::core（header-only + Threads），不牵涉 FFmpeg / V4L2。
 *
 * 证明核心/领域层可被独立复用——例如只想借用帧池与 Result 错误模型的下游。
 */
#include <camera_toolkit/core/error.h>
#include <camera_toolkit/core/frame.h>

#include <iostream>

using namespace camera_toolkit;

static Result<size_t> fillOneFrame() {
  auto pool = FramePool::create(/*capacityBytes*/ 64 * 64 * 3 / 2, /*count*/ 2);
  FramePtr frame = pool->acquire();
  if (!frame) {
    return makeError(ErrorCode::OutOfBuffers, "frame pool empty");
  }
  frame->setFormat({PixelFormat::YUV420, 64, 64});
  frame->setSize(frame->capacity());
  return frame->size();
}

int main() {
  auto r = fillOneFrame();
  if (!r) {
    std::cerr << "error: " << r.error().message() << "\n";
    return 1;
  }
  std::cout << "core-only OK, frame size = " << r.value() << " bytes\n";
  return 0;
}
