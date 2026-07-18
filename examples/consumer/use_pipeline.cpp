/**
 * @file use_pipeline.cpp
 * @brief 完整库消费者：验证 find_package + 链接 camera_toolkit::camera_toolkit。
 *
 * 关键点：本文件不 include 任何 FFmpeg / V4L2 头，也不链接 FFmpeg——
 * 这些都是库的 PRIVATE 实现细节。消费者只依赖公共接口即可装配整条流水线。
 */
#include <camera_toolkit.h>

#include <iostream>

int main() {
  using namespace camera_toolkit;

  PipelineSpec cfg;
  cfg.source.deviceName = "/dev/video0";
  cfg.enableConvert = true;
  cfg.enableEncode = true;
  cfg.outputFile = "consumer_out.h264";

  auto built = buildStandardPipeline(cfg);
  if (!built) {
    // 无摄像头环境（如 CI）下装配失败属预期：证明链接与错误传播均正常。
    std::cout << "pipeline build returned: " << built.error().message() << "\n";
    return 0;
  }

  std::cout << "pipeline assembled OK (state="
            << static_cast<int>(built.value()->state()) << ")\n";
  return 0;
}
