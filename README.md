# Camera Toolkit

[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue.svg)](https://isocpp.org/std/the-standard)
[![Platform](https://img.shields.io/badge/platform-Linux-lightgrey.svg)](https://www.linux.org/)
[![License](https://img.shields.io/badge/license-MIT-green.svg)](LICENSE)

Camera Toolkit 是一个用于视频采集和流媒体处理的 C++17 库，提供从摄像头采集到网络传输的完整处理流水线。

> ⚠️ **平台要求**: 仅支持 Linux 系统（使用 V4L2 和 POSIX API）

## 功能特性

- **视频采集** - 基于 V4L2 的高效视频捕获（MMAP 模式）
- **色彩转换** - 使用 FFmpeg swscale 进行像素格式和分辨率转换
- **H.264 编码** - 基于 FFmpeg libavcodec 的低延迟编码
- **RTP 打包** - 支持 FU-A 分片的 RTP 封装
- **网络传输** - UDP/TCP 数据发送
- **时间戳叠加** - 在视频帧上绘制时间戳

## 架构概览

本库采用分层架构，依赖方向单向向下（详见《[软件架构设计文档](docs/architecture-design.md)》）：
**表现层 / 应用层 / 领域接口层 / 基础设施层 / 核心基础设施**。

处理流水线由一组职责单一、可独立开关的阶段组成：

```
   采集    →    转换    →   时间戳叠加  →    编码     →   RTP 打包   →   网络传输
   V4L2         swscale      位图字体      libavcodec      FU-A         UDP/TCP
IVideoSource  IFrameConverter  IOverlay   IVideoEncoder  IPacketizer   ITransport
```

- 各阶段以**领域接口**定义（`IVideoSource` / `IFrameConverter` / …），基础设施层提供实现，
  三方库（FFmpeg / V4L2 / socket）被隔离在实现内部，不泄漏到头文件。
- 数据以**拥有型 `FrameBuffer`**（来自 `FramePool`）在阶段间传递，跨线程安全。
- 编排由 **`Pipeline`** 负责：三线程分级流水线 + 有界队列背压 + 状态机 + 优雅停机；
  `camtool` 仅负责解析参数与装配。
- 运行期错误统一用 **`Result<T, Error>`**（`camera_toolkit/core/error.h`）表达，并按
  Transient / Recoverable / Fatal 三级分类；设备拔插、网络断开等 Recoverable 故障由
  Pipeline 按指数退避**自动恢复**（重开设备 / 重建编码器 / 断线重连），预算耗尽才进入 Faulted。

## 系统要求

- **操作系统**: Linux (内核 3.0+)
- **编译器**: GCC 7+ 或 Clang 5+ (需支持 C++17)
- **构建工具**: CMake 3.16+

## 依赖安装

Ubuntu/Debian/Raspberry Pi OS：

```bash
sudo apt-get install cmake build-essential pkg-config \
    libavcodec-dev libswscale-dev libavutil-dev
```

## 构建与安装

### 从源码构建

克隆仓库并使用 CMake 构建：

```bash
git clone https://github.com/sunwenqi0713/camera-toolkit.git
cd camera-toolkit
cmake -B build
cmake --build build --parallel
sudo cmake --install build
```

### CMake 构建选项

| 选项 | 说明 | 默认值 |
|------|------|--------|
| `BUILD_SHARED_LIBS` | 构建动态库 | `ON` |
| `BUILD_TOOL` | 构建命令行工具 | `ON` |
| `BUILD_TESTS` | 构建单元测试 | `OFF` |
| `BUILD_EXAMPLES` | 构建示例程序（in-tree） | `OFF` |

> 调试/发布通过标准的 `CMAKE_BUILD_TYPE` 控制，例如 `cmake -B build -DCMAKE_BUILD_TYPE=Debug`（默认 `Release`）。

### 运行单元测试

```bash
cmake -B build -DBUILD_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

> 测试使用 [GoogleTest](https://github.com/google/googletest)，CMake 会通过 FetchContent 自动下载。

## 快速开始

### 库使用示例（推荐：声明式装配）

通过 `PipelineSpec` 描述"要哪些阶段"，用 `buildStandardPipeline` 一次性装配整条流水线，
`Pipeline` 内部以三线程 + 有界队列背压运行，无需手写采集循环：

```cpp
#include <camera_toolkit.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <thread>

static std::atomic<bool> g_quit{false};

int main() {
    using namespace camera_toolkit;

    // 1) 描述参数与阶段（采集 → 转换 → 叠加时间戳 → 编码 → RTP 打包 → UDP 发送）
    PipelineSpec cfg;
    cfg.source.deviceName = "/dev/video0";
    cfg.source.width  = 640;
    cfg.source.height = 480;
    cfg.source.pixelFormat = PixelFormat::YUYV;
    cfg.source.frameRate = 15;

    cfg.encoder.srcWidth = 640;
    cfg.encoder.srcHeight = 480;
    cfg.encoder.fps = 15;
    cfg.encoder.bitrate = 1000;  // kbps
    cfg.encoder.gop = 12;

    cfg.transport.type = TransportType::UDP;
    cfg.transport.serverIP = "192.168.1.100";
    cfg.transport.serverPort = 8888;

    cfg.enableConvert = true;
    cfg.enableEncode = true;
    cfg.enablePacketize = true;
    cfg.enableNetwork = true;
    // 或落盘：cfg.enableNetwork=false; cfg.outputFile="out.h264";

    // 2) 装配 —— 任一组件构造失败都会通过 Result 返回，而非抛异常/崩溃
    auto built = buildStandardPipeline(cfg);
    if (!built) {
        std::cerr << "build failed: " << built.error().message() << '\n';
        return 1;
    }
    auto pipeline = std::move(built).value();

    // 3) 运行：启动后由内部线程驱动，主线程只需等待中断或故障
    std::signal(SIGINT, [](int) { g_quit = true; });
    if (auto r = pipeline->start(); !r) {
        std::cerr << "start failed: " << r.error().message() << '\n';
        return 1;
    }
    while (!g_quit && !pipeline->finished()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    pipeline->stop();  // 优雅停机：关闭队列/帧池 → 各线程退出 → join

    return pipeline->state() == PipelineState::Faulted ? 1 : 0;
}
```

### 库使用示例（进阶：手动依赖注入）

如需替换或 Mock 某一阶段（测试、自定义源/传输），可直接组装 `PipelineComponents`。
`Pipeline` 只依赖领域接口，因此任意组件都能换成自定义实现：

```cpp
#include <camera_toolkit.h>

using namespace camera_toolkit;

// 单帧回调式"传输"：把编码后的 RTP 包交给自定义处理
class MyTransport : public ITransport {
public:
    Result<size_t> send(const Packet& p) override {
        // ... 自定义发送/转发 ...
        return p.data.size();
    }
    ConnectionState state() const override { return ConnectionState::Connected; }
};

std::unique_ptr<Pipeline> makePipeline() {
    auto clock   = std::make_shared<SystemClock>();
    auto srcPool = FramePool::create(/*bytes*/ 640 * 480 * 4, /*count*/ 6);

    SourceParams sp; sp.deviceName = "/dev/video0";
    auto source = V4l2Source::create(sp, srcPool);         // Result<unique_ptr<...>>
    auto encoder = FfmpegH264Encoder::create(EncoderParams{});
    if (!source || !encoder) return nullptr;

    PipelineComponents comps;
    comps.clock = clock;
    comps.pools.push_back(srcPool);
    comps.source     = std::move(source).value();
    comps.encoder    = std::move(encoder).value();
    comps.packetizer = std::make_unique<RtpPacketizer>(PacketizerParams{}, clock);
    comps.transport  = std::make_unique<MyTransport>();    // ← 注入自定义实现
    comps.sink       = std::make_shared<NullSink>();

    return std::make_unique<Pipeline>(std::move(comps), PipelineConfig{});
}
```

> 单元测试可用同样方式注入 `FakeSource`/`FakeEncoder`/`FakeTransport`（见
> [`tests/support/fakes.h`](tests/support/fakes.h) 与 [`tests/test_pipeline.cpp`](tests/test_pipeline.cpp)），
> 无需真实摄像头、FFmpeg 或网络即可端到端验证编排逻辑。

### 编译链接

```bash
g++ -std=c++17 main.cpp -o main -lcamera_toolkit
```

或使用 CMake:

```cmake
find_package(camera_toolkit REQUIRED)
target_link_libraries(your_target PRIVATE camera_toolkit::camera_toolkit)
```

## 命令行工具

安装后可使用 `camtool` 命令行工具进行快速测试。

### 基本用法

```bash
# 显示帮助
camtool -?

# 显示版本
camtool -v

# 采集 + 转换 + 编码，保存到文件
camtool -s 3 -o output.h264

# 完整流水线：采集 → 转换 → 编码 → 打包 → 网络发送
camtool -s 15 -a 192.168.1.100 -p 8888

# 自定义分辨率和帧率
camtool -w 1280 -h 720 -f 30 -s 3 -o output.h264

# 调试模式（显示处理进度）
camtool -d -s 3 -o output.h264
```

### 处理阶段 (-s)

`-s` 参数使用位掩码控制处理流程：

| 位 | 功能 | 累加值 |
|----|------|--------|
| bit 0 | 色彩转换 | +1 |
| bit 1 | H.264 编码 | +2 |
| bit 2 | RTP 打包 | +4 |
| bit 3 | 网络发送 | +8 |

常用组合：
- `0` - 仅采集（原始数据）
- `1` - 采集 + 转换
- `3` - 采集 + 转换 + 编码 (默认)
- `7` - 采集 + 转换 + 编码 + 打包
- `15` - 完整流水线（含网络发送）

### 完整选项列表

| 选项 | 说明 | 默认值 |
|------|------|--------|
| `-?` | 显示帮助 | - |
| `-v` | 显示版本 | - |
| `-d` | 调试模式（显示进度） | OFF |
| `-s N` | 处理阶段（位掩码，见上表） | 3 |
| `-i DEV` | 视频设备路径 | /dev/video0 |
| `-o FILE` | 输出文件 | - |
| `-a IP` | 服务器 IP 地址 | - |
| `-p PORT` | 服务器端口 | - |
| `-c N` | 采集像素格式 (0:YUYV, 1:YUV420) | 0 |
| `-w N` | 视频宽度 | 640 |
| `-h N` | 视频高度 | 480 |
| `-r N` | 码率 (kbps) | 1000 |
| `-f N` | 帧率 | 15 |
| `-t N` | 色度交织 (0/1) | 0 |
| `-g N` | GOP 大小 | 12 |

## API 参考

各阶段以领域接口（`include/camera_toolkit/domain/interfaces.h`）定义，基础设施层提供实现。
上层面向接口编排，便于替换与 Mock。

### 领域接口一览

| 接口 | 职责 | 生产实现 |
|------|------|----------|
| `IVideoSource` | 采集视频帧 → `Result<FramePtr>`；`reset()` 故障后重开设备 | `V4l2Source` |
| `ICameraControl` | 亮度/对比度/饱和度控制（ISP：与采集分离） | `V4l2Source` |
| `IFrameConverter` | 像素格式/分辨率转换 | `SwscaleConverter` |
| `IOverlay` | 在帧上叠加时间戳/文字 | `BitmapOverlay` |
| `IVideoEncoder` | H.264 编码、重配置、请求关键帧；`reset()` 重建编码上下文 | `FfmpegH264Encoder` |
| `IPacketizer` | NAL → RTP（FU-A 分片） | `RtpPacketizer` |
| `ITransport` | UDP/TCP 发送 + 连接状态；`reconnect()` 断线重连 | `SocketTransport` |
| `IClock` | 单调时钟（时间戳可注入/可测试） | `SystemClock` |

```cpp
// 核心接口签名（节选）
class IVideoSource {
public:
    virtual Result<void>     start() = 0;
    virtual Result<void>     stop()  = 0;
    virtual Result<FramePtr> nextFrame(Duration timeout) = 0;  // 拥有型帧，可安全持有/入队
    virtual FrameFormat      format() const = 0;
    virtual Result<void>     reset();          // 恢复契约：完全重开设备（默认 stop+start）
};

class IVideoEncoder {
public:
    virtual Result<EncodedFrame> encode(const FrameView& input) = 0;   // Again 表示编码器延迟
    virtual Result<void>         reconfigure(const EncoderParams&) = 0;
    virtual void                 requestKeyFrame() = 0;  // 线程安全（原子标志）
    virtual Result<void>         reset();                // 恢复契约：重建编码器（默认无操作）
};

class ITransport {
public:
    virtual Result<size_t>  send(const Packet& packet) = 0;
    virtual ConnectionState state() const = 0;
    virtual Result<void>    reconnect();       // 恢复契约：断线重连（默认"不支持"）
};
```

> 恢复契约方法均带默认实现，自定义实现（如 README 上文的 `MyTransport`）无需改动即可编译。

### 基础设施实现的构造

需要可能失败的初始化（打开设备、创建编码器、连接）的实现，用**静态工厂返回
`Result`** 而非抛异常；纯逻辑组件用普通构造函数：

```cpp
// 工厂（构造可能失败）
Result<std::unique_ptr<V4l2Source>>        V4l2Source::create(const SourceParams&, std::shared_ptr<FramePool>);
Result<std::unique_ptr<SwscaleConverter>>  SwscaleConverter::create(const ConverterParams&, std::shared_ptr<FramePool>);
Result<std::unique_ptr<FfmpegH264Encoder>> FfmpegH264Encoder::create(const EncoderParams&);
Result<std::unique_ptr<SocketTransport>>   SocketTransport::create(const TransportParams&);

// 普通构造（不会失败）
RtpPacketizer(const PacketizerParams&, std::shared_ptr<IClock>);
BitmapOverlay(const OverlayParams&,   std::shared_ptr<IClock>);
```

### 编排：Pipeline

```cpp
// 组合根：由参数一次性装配（推荐）
Result<std::unique_ptr<Pipeline>> buildStandardPipeline(const PipelineSpec&);

class Pipeline {
public:
    Pipeline(PipelineComponents components, PipelineConfig config);  // 手动依赖注入
    Result<void>  start();       // 启动三线程流水线
    void          requestStop(); // 请求停止（可从等待线程调用）
    void          stop();        // 停止并 join，优雅关闭
    PipelineState state() const; // Idle/Configured/Running/Draining/Stopped/Faulted
    bool          finished() const;
};
```

## 错误处理

运行期采用 `Result<T, Error>`（`camera_toolkit/core/error.h`）表达可恢复失败，**不再抛异常**：

```cpp
auto r = source->nextFrame(std::chrono::milliseconds(100));
if (!r) {
    if (r.error().code == ErrorCode::Timeout) {
        // 本次无帧，稍后重试
    } else {
        std::cerr << r.error().message() << '\n';  // 例如 "DeviceError: VIDIOC_DQBUF failed: ..."
    }
} else {
    FramePtr frame = std::move(r).value();
    // 使用 frame ...
}
```

`Error` 携带一个 `ErrorCode`（`Timeout` / `Again` / `DeviceNotFound` / `DeviceError` /
`UnsupportedFormat` / `CodecInitFailed` / `EncodeFailed` / `ConvertFailed` / `BufferOverflow` /
`OutOfBuffers` / `ConnectionFailed` / `SendFailed` / `InvalidArgument` / `InvalidState` 等）
与人类可读的 `detail`，通过 `error().message()` 组合输出。构造期失败经工厂 `create()` 以
`Result` 返回；不可恢复的编程错误仍可能抛异常。

### 错误恢复（自愈）

错误码经 `severityOf(ErrorCode)` 统一分为三级，`Pipeline` 据此自动处理，无需上层干预：

| 级别 | 处理 | 示例 |
|------|------|------|
| Transient | 原地重试 | 采集超时、编码器延迟（`Again`）、帧池耗尽 |
| Recoverable | 指数退避恢复：重开设备 / 重建编码器 / 断线重连 | USB 拔插、编码异常、网络断开 |
| Fatal | 进入 `Faulted` 终态 | 非法参数、codec 初始化失败 |

恢复行为由 `PipelineConfig` 的重试策略控制，全过程可通过 `onEvent` 回调观测：

```cpp
PipelineConfig cfg;
cfg.sourceRetry    = {5,  std::chrono::milliseconds(200), std::chrono::milliseconds(3000), 2.0};
cfg.encoderRetry   = {3,  std::chrono::milliseconds(50),  std::chrono::milliseconds(1000), 2.0};
cfg.transportRetry = {-1, std::chrono::milliseconds(200), std::chrono::milliseconds(5000), 2.0};  // -1 = 无限重试

cfg.onEvent = [](const PipelineEvent& e) {  // 工作线程调用：须线程安全、不阻塞
    // e.type:  StageError / RecoveryAttempt / Recovered / RecoveryExhausted / Faulted
    // e.stage: Source / Converter / Overlay / Encoder / Packetizer / Transport
    // e.error, e.attempt
};
```

约定的恢复语义：

- **采集**：设备错误后按退避重试 `source->reset()`（V4L2 完整重开设备，覆盖 USB 拔插），预算耗尽才 `Faulted`。
- **编码**：`encode` 失败后 `encoder->reset()` 重建编码上下文，恢复后自动请求关键帧。
- **网络**：发送失败进入降级模式——继续消费队列但**丢弃实时包**（不阻塞上游），按退避节奏
  `reconnect()`；重连成功后自动请求关键帧让解码端恢复画面。默认无限重试：网络中断不终止流水线。

## 支持的格式

### 像素格式

| 格式 | 说明 |
|------|------|
| `PixelFormat::YUYV` | YUYV 4:2:2 |
| `PixelFormat::YUV420` | YUV 4:2:0 平面格式 |
| `PixelFormat::RGB565` | RGB565 |
| `PixelFormat::RGB24` | RGB24 |

### 网络协议

| 协议 | 说明 |
|------|------|
| `TransportType::UDP` | UDP 协议（默认） |
| `TransportType::TCP` | TCP 协议 |

## 许可证

本项目采用 MIT 许可证，详见 [LICENSE](LICENSE) 文件。

## 贡献

欢迎提交 Issue 和 Pull Request！

1. Fork 本仓库
2. 创建功能分支 (`git checkout -b feature/amazing-feature`)
3. 提交更改 (`git commit -m 'Add some amazing feature'`)
4. 推送到分支 (`git push origin feature/amazing-feature`)
5. 提交 Pull Request
