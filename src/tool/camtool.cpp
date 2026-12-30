/**
 * @file camtool.cpp
 * @brief Camera Toolkit 命令行工具（基于 Pipeline 的精简版）
 *
 * 职责收敛为：解析参数 → 构建 PipelineSpec → 装配 Pipeline → 启动 → 等待信号 → 停止。
 * 编排/落盘/线程全部下沉到 Pipeline，取代旧 main() 的巨型循环。
 */
#include <getopt.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#include "camera_toolkit.h"

namespace {

std::atomic<bool> g_quit{false};

void signalHandler(int /*sig*/) { g_quit = true; }

/**
 * @brief 解析整数选项参数，非法输入抛 std::runtime_error（携带选项名与值）
 *
 * 取代裸 std::stoi：非法输入（如 "-p abc"）不再逃逸 std::invalid_argument
 * 导致进程 terminate，而是转为可读错误由 main 统一处理。
 */
int parseIntArg(char optChar, const char* value) {
  try {
    size_t consumed = 0;
    int result = std::stoi(value, &consumed);
    if (value[consumed] != '\0') throw std::invalid_argument("trailing characters");
    return result;
  } catch (const std::exception&) {
    throw std::runtime_error(std::string("invalid integer for -") + optChar + ": '" + value + "'");
  }
}

/** @brief 解析 WxH 尺寸参数（如 1280x720），非法输入抛 std::runtime_error */
camera_toolkit::OutputSize parseSizeArg(const char* value) {
  const std::string text(value);
  const auto sep = text.find_first_of("xX");
  if (sep == std::string::npos) {
    throw std::runtime_error(std::string("invalid size for -T (expected WxH): '") + text + "'");
  }
  auto parsePart = [&](const std::string& part) -> int {
    try {
      size_t consumed = 0;
      const int v = std::stoi(part, &consumed);
      if (part.empty() || part[consumed] != '\0') throw std::invalid_argument("trailing characters");
      return v;
    } catch (const std::exception&) {
      throw std::runtime_error(std::string("invalid size for -T (expected WxH): '") + text + "'");
    }
  };
  return camera_toolkit::OutputSize{parsePart(text.substr(0, sep)), parsePart(text.substr(sep + 1))};
}

void displayUsage() {
  std::cout << "Usage: camtool [options]\n"
            << "-? help\n"
            << "-v version\n"
            << "-d debug on\n"
            << "-s 0/1/3/7/15 set stage (bitmask):\n"
            << "    bit0(+1) convert, bit1(+2) encode, bit2(+4) packetize, bit3(+8) network\n"
            << "-i video device (\"/dev/video0\")\n"
            << "-o dump to file (no dump)\n"
            << "-O overwrite existing output file\n"
            << "-a IP address of stream server\n"
            << "-p port of stream server\n"
            << "-c capture pixel format 0:YUYV, 1:YUV420 (YUYV)\n"
            << "-w width (640)\n"
            << "-h height (480)\n"
            << "-T target size WxH for convert/encode (same as source, e.g. 1280x720)\n"
            << "-r bitrate kbps (1000)\n"
            << "-f fps (15)\n"
            << "-t chroma interleaved (0)\n"
            << "-g size of group of pictures (12)\n";
}

void displayVersion() {
  std::cout << "camtool - Camera toolkit\n"
            << "Version: " << camera_toolkit::VERSION << ", built on " << __TIME__ << " " << __DATE__ << "\n\n";
}

}  // namespace

int main(int argc, char* argv[]) {
  using namespace camera_toolkit;

  PipelineSpec cfg;
  int stage = 0b0011;  // 默认：转换 + 编码

  static const char* optString = "?vdi:o:Oa:p:w:h:T:r:f:t:g:s:c:";
  int opt;
  try {
    while ((opt = getopt(argc, argv, optString)) != -1) {
      switch (opt) {
        case '?': displayUsage(); return 0;
        case 'v': displayVersion(); return 0;
        case 'd': cfg.pipeline.debug = true; break;
        case 's': stage = parseIntArg('s', optarg); break;
        case 'i': cfg.source.deviceName = optarg; break;
        case 'o': cfg.outputFile = optarg; break;
        case 'O': cfg.overwriteOutputFile = true; break;
        case 'a': cfg.transport.serverIP = optarg; break;
        case 'p': cfg.transport.serverPort = parseIntArg('p', optarg); break;
        case 'c':
          cfg.source.pixelFormat = (parseIntArg('c', optarg) == 1) ? PixelFormat::YUV420 : PixelFormat::YUYV;
          break;
        case 'w': {
          int w = parseIntArg('w', optarg);
          cfg.source.width = cfg.converter.inWidth = cfg.converter.outWidth = cfg.encoder.srcWidth =
              cfg.encoder.encWidth = cfg.overlay.videoWidth = w;
          break;
        }
        case 'h': {
          int hgt = parseIntArg('h', optarg);
          cfg.source.height = cfg.converter.inHeight = cfg.converter.outHeight = cfg.encoder.srcHeight =
              cfg.encoder.encHeight = hgt;
          break;
        }
        case 'T': cfg.targetSize = parseSizeArg(optarg); break;
        case 'r': cfg.encoder.bitrate = parseIntArg('r', optarg); break;
        case 'f': cfg.source.frameRate = cfg.encoder.fps = parseIntArg('f', optarg); break;
        case 't': cfg.encoder.chromaInterleave = (parseIntArg('t', optarg) != 0); break;
        case 'g': cfg.encoder.gop = parseIntArg('g', optarg); break;
        default:
          displayUsage();
          return -1;
      }
    }
  } catch (const std::exception& e) {
    std::cerr << "--- " << e.what() << std::endl;
    return -1;
  }

  // 位掩码 → 阶段开关
  cfg.enableConvert = (stage & 0b0001) != 0;
  cfg.enableEncode = (stage & 0b0010) != 0;
  cfg.enablePacketize = (stage & 0b0100) != 0;
  cfg.enableNetwork = (stage & 0b1000) != 0;

  if (cfg.enableNetwork && (cfg.transport.serverIP.empty() || cfg.transport.serverPort <= 0)) {
    std::cerr << "--- Server IP and port must be specified when using network (-a / -p)" << std::endl;
    return -1;
  }

  if (cfg.pipeline.debug) log::setSink(std::make_shared<ConsoleLogger>(LogLevel::Debug));

  displayVersion();

  signal(SIGINT, signalHandler);

  auto pipelineRes = buildStandardPipeline(cfg);
  if (!pipelineRes) {
    std::cerr << "--- Failed to build pipeline: " << pipelineRes.error().message() << std::endl;
    return -1;
  }
  auto pipeline = std::move(pipelineRes).value();

  auto startRes = pipeline->start();
  if (!startRes) {
    std::cerr << "--- Failed to start pipeline: " << startRes.error().message() << std::endl;
    return -1;
  }

  // 等待中断信号或流水线故障
  while (!g_quit && !pipeline->finished()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }

  // 正常中断按 Drain 收尾编码器与文件；等待有界，超时则强制失败返回
  auto stopRes = pipeline->stop(StopMode::Drain, Duration{3000});
  if (!stopRes) {
    std::cerr << "--- Failed to stop pipeline: " << stopRes.error().message() << std::endl;
    return -1;
  }

  if (pipeline->state() == PipelineState::Faulted) {
    std::cerr << "--- Pipeline terminated with fault" << std::endl;
    return -1;
  }
  return 0;
}
