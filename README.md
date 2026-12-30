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
    // 优雅排空：停止采集 → 排空处理/输出队列 → 排空编码器尾帧 → 收尾文件；超时转 Abort 并返回 Timeout
    if (auto sr = pipeline->stop(StopMode::Drain, Duration{3000}); !sr) {
        std::cerr << "stop failed: " << sr.error().message() << '\n';
    }

    return pipeline->state() == PipelineState::Faulted ? 1 : 0;
}
```

### 库使用示例（进阶：手动依赖注入）

如需替换或 Mock 某一阶段（测试、自定义源/传输），可直接组装 `PipelineComponents`。
`Pipeline` 只依赖领域接口，因此任意组件都能换成自定义实现：

```cpp
#include <camera_toolkit.h>

using namespace camera_toolkit;

// 自定义"传输"：实现带截止时间与取消的 ITransport
class MyTransport : public ITransport {
public:
    Result<void> send(const Packet& p, Deadline /*end*/) override {
        // ... 自定义发送/转发 ...
        return ok();
    }
    Result<void> reconnect(Deadline /*end*/) override { return ok(); }
    void cancel() noexcept override {}
    ConnectionState state() const override { return ConnectionState::Connected; }
};

std::unique_ptr<Pipeline> makePipeline() {
    auto srcPool = FramePool::create(/*capacityBytes*/ 640 * 480 * 2, /*count*/ 6);

    SourceParams sp;
    sp.deviceName = "/dev/video0";
    auto source  = V4l2Source::create(sp, srcPool);        // Result<unique_ptr<...>>
    auto encoder = FfmpegH264Encoder::create(EncoderParams{});
    if (!source || !encoder) return nullptr;

    PipelineComponents comps;
    comps.pools.push_back(srcPool);                        // 停机时关闭以唤醒阻塞的 acquire
    comps.source     = std::move(source).value();
    comps.encoder    = std::move(encoder).value();
    comps.packetizer = std::make_unique<RtpPacketizer>(PacketizerParams{});
    comps.transport  = std::make_unique<MyTransport>();    // ← 注入自定义实现
    comps.sink       = std::make_shared<NullSink>();

    auto pipeline = std::make_unique<Pipeline>(std::move(comps), PipelineConfig{});
    // start() 后由内部三线程驱动；正常停止用 stop(StopMode::Drain, Duration{3000})
    return pipeline;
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
| `-o FILE` | 输出文件（默认拒绝覆盖已存在文件） | - |
| `-O` | 显式覆盖已有输出文件 | OFF |
| `-a IP` | 服务器 IP 地址 | - |
| `-p PORT` | 服务器端口 | - |
| `-c N` | 采集像素格式 (0:YUYV, 1:YUV420) | 0 |
| `-w N` | 视频宽度 | 640 |
| `-h N` | 视频高度 | 480 |
| `-T WxH` | 转换/编码目标尺寸（如 `1280x720`；需启用转换或编码） | 与采集尺寸一致 |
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
| `IVideoSource` | 采集视频帧 → `Result<FramePtr>`；`reset(Deadline)` 重开设备、`cancel()` 唤醒等待 | `V4l2Source` |
| `ICameraControl` | 亮度/对比度/饱和度控制（ISP：与采集分离） | `V4l2Source` |
| `IFrameConverter` | 像素格式/分辨率转换 | `SwscaleConverter` |
| `IOverlay` | 在帧上叠加时间戳/文字 | `BitmapOverlay` |
| `IVideoEncoder` | H.264 同步 emit 编码、`drain()` 排空、请求关键帧；`reset()` 重建编码上下文 | `FfmpegH264Encoder` |
| `IPacketizer` | 完整访问单元（AU）→ RTP（FU-A 分片、末 NAL 末包 marker） | `RtpPacketizer` |
| `ITransport` | UDP/TCP 带截止时间发送 + 连接状态；`reconnect(Deadline)` 断线重连、`cancel()` 取消 | `SocketTransport` |
| `IByteSink` | 末级字节汇聚（文件/丢弃）：`write()`、`finish()` 均返回 `Result` | `FileSink` / `NullSink` |
| `IClock` | 单调时钟（时间戳可注入/可测试） | `SystemClock` |

```cpp
// 核心接口签名（节选；完整定义见 include/camera_toolkit/domain/interfaces.h）
class IVideoSource {
public:
    virtual Result<void>     start() = 0;
    virtual Result<void>     stop()  = 0;
    virtual Result<FramePtr> nextFrame(Duration timeout) = 0;  // 拥有型帧，可安全持有/入队
    virtual FrameFormat      format() const = 0;
    virtual Result<void>     reset(Deadline deadline) = 0;     // 恢复契约：重开设备，之后需验证首帧
    virtual void             cancel() noexcept = 0;            // 唤醒阻塞中的 nextFrame/reset
};

class IVideoEncoder {
public:
    // 同步 emit：一次调用可输出 0..N 个完整 AU；无输出也是成功；回调失败立即停止生产
    virtual Result<void> encode(const VideoFrameView& frame, const EmitAu& emit) = 0;
    virtual Result<void> drain(const EmitAu& emit) = 0;         // 流结束：送空帧并收至 EOF
    virtual Result<void> reset() = 0;                          // 重建编码器；需收到含 SPS/PPS 的 IDR 才算恢复
    virtual void         requestKeyFrame() noexcept = 0;       // 线程安全（原子标志）
};

class IPacketizer {
public:
    virtual Result<void> packetize(const AccessUnit& au, const EmitPacket& emit) = 0;
};

class ITransport {
public:
    virtual Result<void>     send(const Packet& packet, Deadline end) = 0;
    virtual Result<void>     reconnect(Deadline end) = 0;
    virtual void             cancel() noexcept = 0;
    virtual ConnectionState  state() const = 0;
};
```

> 帧以 `VideoFrameView` 传递：每个平面带 `offset/bytes/stride` 与 `MediaTime{pts,num,den}`、采集序号；
> 编码输出为 `AccessUnit{annexB, time, captureSequence, dts, idr, selfContained}`。

### 基础设施实现的构造

需要可能失败的初始化（打开设备、创建编码器、连接）的实现，用**静态工厂返回
`Result`** 而非抛异常；纯逻辑组件用普通构造函数：

```cpp
// 工厂（构造可能失败，返回 Result）
Result<std::unique_ptr<V4l2Source>>        V4l2Source::create(const SourceParams&, std::shared_ptr<FramePool>);
Result<std::unique_ptr<SwscaleConverter>>  SwscaleConverter::create(const ConverterParams&, std::shared_ptr<FramePool>);
Result<std::unique_ptr<FfmpegH264Encoder>> FfmpegH264Encoder::create(const EncoderParams&);
Result<std::unique_ptr<SocketTransport>>   SocketTransport::create(const TransportParams&);
Result<std::shared_ptr<FileSink>>          FileSink::create(const std::string& path, bool overwrite = false);

// 普通构造（不会失败）
RtpPacketizer(const PacketizerParams&);
BitmapOverlay(const OverlayParams&, std::shared_ptr<IClock>);
```

### 编排：Pipeline

```cpp
// 组合根：由参数一次性装配（推荐）
Result<std::unique_ptr<Pipeline>> buildStandardPipeline(const PipelineSpec&);

class Pipeline {
public:
    Pipeline(PipelineComponents components, PipelineConfig config);  // 手动依赖注入
    Result<void>  start();                              // 启动三线程流水线
    void          requestStop() noexcept;               // 立即中止请求（幂等，可从事件回调调用，不 join）
    void          stop();                               // 兼容入口：Drain + config.drainBudget
    Result<void>  stop(StopMode mode, Duration budget); // Drain 排空（超时转 Abort 返回 Timeout）/ Abort
    PipelineState state() const;                        // Configured/Starting/Running/Draining/Stopping/Stopped/Faulted
    bool          finished() const;
    bool          cleanupCompleted() const;             // 线程 join/源停止/帧池关闭等资源回收是否已完成
    PipelineStats stats() const;                        // captured/dropped*/encoded/sent*/恢复次数/队列深度/高水位/延迟分位
    std::optional<Error> lastError() const;             // 首个根因（清理错误不覆盖）
};
```

`PipelineSpec::targetSize`（`std::optional<OutputSize>`）可指定缩放目标尺寸；未指定时沿用采集协商出的实际尺寸；
命令行工具通过 `-T WxH` 设置同一选项。

`PipelineStats` 的观测字段（原子快照，不保证跨字段严格同一瞬间）：
- 队列/帧池：`rawDepth`/`outputDepth` 为当前深度，`rawQueueHighWater`/`outputQueueHighWater` 为历史最大深度，
  `framePoolHighWater` 为 `PipelineComponents::pools` 中已注册帧池同时在用槽位峰值之和；
- 端到端延迟 `latency`（`LatencySummary`）：仅统计**成功交付**（发送或写入成功）的输出项，从采集入队时刻到
  输出完成时刻，单位微秒；`samples` 为累计样本数，`p50Micros`/`p95Micros`/`p99Micros`/`maxMicros` 基于最近
  2048 个样本（有界内存，反映稳态分布）。

`Pipeline::cleanupCompleted()` 仅在 `stop()` 完成回收或启动阶段被取消并完成回滚后返回 true；流水线进入
`Faulted` 只表示首错已确立，工作线程可能仍在退出，需调用 `stop()` 完成回收。
`buildStandardPipeline` 在分配帧池、打开设备、联网或创建文件**之前**完成静态校验：无编码却启用打包、
网络与文件同时启用、无效尺寸/容量溢出、零队列深度、启用网络但地址或端口无效、非法 `targetSize`/`pad`
等均返回 `InvalidArgument` 且不产生外部副作用。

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
`OutOfBuffers` / `ConnectionFailed` / `SendFailed` / `WriteFailed` / `PacketizeFailed` /
`AccessUnitTooLarge` / `InvalidArgument` / `InvalidState` / `Cancelled` 等）与人类可读的 `detail`，通过
`error().message()` 组合输出。构造期失败经工厂 `create()` 以 `Result` 返回；不可恢复的编程错误仍可能抛异常。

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
cfg.sourceStallTimeout = std::chrono::milliseconds(0);        // 持续无帧升级为源故障的阈值；0 = 禁用（仅计数继续等待）
cfg.recoveryVerifyTimeout = std::chrono::milliseconds(1000);  // 源/编码器/传输恢复验证期截止
cfg.maxAccessUnitBytes = 8 * 1024 * 1024;                     // 单个编码 AU 字节上限（超限 Fatal）

cfg.onEvent = [](const PipelineEvent& e) {  // 工作线程调用：须线程安全、不阻塞
    // e.type:  StageError / RecoveryAttempt / Recovered / RecoveryExhausted / Faulted
    // e.stage: Source / Converter / Overlay / Encoder / Packetizer / Transport / Sink
    // e.error, e.attempt
};
```

约定的恢复语义：

- **采集**：设备错误后按退避重试 `source->reset(deadline)`（V4L2 完整重开设备，覆盖 USB 拔插）。
  reset 成功只进入验证期：首个布局合法且格式与协商一致的新帧才上报 `Recovered`；验证期失败继续消耗
  **同一预算**并复用退避计数，预算耗尽才 `Faulted`（reset 成功但持续取帧失败不会误报恢复）。
  采集超时/池空等瞬时错误累计计入 `stats.captureTimeouts` 并记录最近成功采集时刻；配置
  `sourceStallTimeout > 0` 后，持续无帧达到阈值才升级为源故障进入同一恢复周期（默认 0 仅继续等待）。
  V4L2 请求格式仅作协商输入：设备返回的宽高/像素格式在合法范围内即被接受，`format()` 返回实际格式并由
  工厂重新推导计划；采集媒体时间优先使用设备声明的单调时间戳（相对首帧归零），缺失/非单调/倒退时
  回退到出队时刻的单调采集时刻，重开流后校正新的时间原点。
- **编码**：适配器按输入 PTS 映射采集序号，按有理数重标定到编码时基并输出实际包 PTS/DTS；
  按 Annex B NAL 边界组装完整 AU（支持参数集/分片跨包合并与单包多 AU 拆分），`idr` 仅依据实际
  码流的 IDR NAL 判定（不使用容器关键帧标志兜底）。`encode` 失败后 `encoder->reset()` 重建编码上下文并
  请求关键帧；验证期只交付包含匹配 SPS/PPS 的 IDR（`idr && selfContained`），其余 AU 丢弃并计入
  `droppedAu`；验证超时同样消耗同一预算。单个 AU 超过 `maxAccessUnitBytes` 立即以
  `AccessUnitTooLarge` 进入 `Faulted`，不进入输出队列。
- **传输**：发送失败进入降级模式——继续消费队列但丢弃实时数据（不阻塞上游）。记录故障时最新采集序号
  作为水位，按退避节奏 `reconnect(deadline)`；重连成功通过原子标志请求关键帧，丢弃水位之前及非同步的
  AU；发送完整新同步 AU 成功后才上报 `Recovered` 并累计 `transportRecoveries`。重连成功只进入验证期，
  验证截止时间（`recoveryVerifyTimeout`）到期仍未等到同步 AU 时消耗同一预算重试，耗尽后以
  `Timeout` Fault；Drain 期间不开启新的重连周期，降级未完成输出会返回错误。UDP 仅代表本地发送成功。
  默认无限重试：网络中断不终止流水线。
- **停机**：`StopMode::Drain` 停止采集、排空队列与编码器尾帧并 `finish` 文件/收尾输出，预算耗尽转
  `Abort` 并返回 `Timeout`；`StopMode::Abort` 立即取消采集、队列、帧池、退避与网络等待。事件回调内只能调用
  `requestStop()`，不能调用 `stop()`/析构。重复停止幂等并返回已保存结果。

## 版本、依赖与迁移（3.0）

当前版本 **3.0.0**（`SOVERSION=3`，`pkg-config` 与 CMake 包版本同步）。相对 2.x 存在公共接口、虚表与
`Pipeline` 私有布局变更，属于不兼容主版本，所有消费者需重新编译。

### 依赖说明

| 使用方式 | 需要的依赖 |
|----------|------------|
| 从源码构建库 | Linux（V4L2/POSIX）、支持 C++17 的 GCC 7+/Clang 5+、CMake 3.16+、`pkg-config`、FFmpeg 开发包（libavcodec/libavutil/libswscale）、Threads |
| 链接 `camera_toolkit::camera_toolkit`（动态库） | 运行时：`libcamera_toolkit.so.3` 与 FFmpeg 运行库；配置消费者工程**不需要** FFmpeg 开发包或 `pkg-config` |
| 链接 `camera_toolkit::camera_toolkit`（静态库） | 链接期需要 `pkg-config` 可找到 libavcodec/libavutil/libswscale |
| 仅链接 `camera_toolkit::core` | header-only，仅需 Threads；静态安装下也无需 FFmpeg 开发包 |

### 2.x → 3.0 迁移表

| 领域 | 2.x 旧接口 | 3.0 新接口 | 说明 |
|------|------------|------------|------|
| 帧模型 | 单块连续内存、`FrameView` | 平面布局 `PlaneLayout{offset,bytes,stride}` + `VideoFrameView` | 支持行尾 padding；携带 `MediaTime` 与采集序号 |
| 时间 | 裸 `uint64_t pts` | `MediaTime{pts,num,den}` | 换算 RTP 90 kHz 时间戳不再依赖取包节奏 |
| 转换器 | `convert(FrameView)` | `convert(const VideoFrameView&)`；`ConverterParams::pad` | 输出保留输入时间与采集序号 |
| 编码器 | `encode(const FrameView&) → Result<EncodedFrame>`、`reconfigure()` | `encode(VideoFrameView, EmitAu)`、`drain(EmitAu)`、`reset()`、`requestKeyFrame()` | 同步 emit 零至多个 `AccessUnit`；先取尽输出再重送输入 |
| 编码参数 | `EncoderParams` 仅输出尺寸 | `srcWidth/Height` + `encWidth/Height`、`repeatParameterSets`、`maxAccessUnitBytes` | 由最终转换计划推导 |
| 打包器 | `submit/next` + 时钟构造 | `packetize(const AccessUnit&, const EmitPacket&)`；`RtpPacketizer(const PacketizerParams&)` | 按完整 AU 处理；末 NAL 末包 marker；无时钟依赖 |
| 传输 | `send(Packet)`、`reconnect()` | `send(Packet, Deadline)`、`reconnect(Deadline)`、`cancel()` | 带截止时间与取消；短写续传 |
| 源 | `reset()` | `reset(Deadline)`、`cancel()`；`format()` 为协商后实际格式 | 取消可唤醒阻塞采集；请求格式仅作协商输入，媒体时间优先设备单调时间戳 |
| 文件/汇聚 | 无返回值 `write` | `IByteSink::write/finish` 返回 `Result`；`FileSink::create(path, overwrite = false)`（默认拒绝覆盖已有文件）；`NullSink` | `finish` 幂等，失败保留根因 |
| 工厂 | `PipelineSpec` 仅开关与默认尺寸 | `PipelineSpec::targetSize`（`optional<OutputSize>`）；静态校验前置 | 校验失败不分配帧池/不打开设备/不建文件 |
| 流水线 | `stop()` 仅优雅停止 | `stop(StopMode, Duration)`、`requestStop()`、`stats()`、`lastError()` | 保留 `stop()` 兼容入口；新增统计与首错查询 |
| 饱和输出 | 原始帧不可直通 | 无编码时 `OutputItem = FramePtr` 直接移交所有权 | 直通队列满时内存有界，引用全部释放后归还帧池 |

### 验证状态

- **已完成（本地 Windows/MinGW GCC 13.1，可移植测试手工编译运行）**：12 个可移植测试共 127 个用例全部通过
  （帧池/帧布局、有界队列、重试、文件 sink、RTP 打包、配置校验与计划推导、位图叠加、采集媒体时间跟踪、
  Annex B NAL 解析与 H.264 AU 组装、延迟分位统计、Pipeline 集成含 Drain/Abort/恢复验证截止/失帧升级/
  传输阻塞背压/启动阶段并发停止/统计核对）。CMake 安装、导出与 `find_package`
  脚本使用最小模拟工程验证：动态库消费者无需 FFmpeg 即可配置链接运行，静态安装下仅用
  `camera_toolkit::core` 可配置，静态完整库缺 FFmpeg 时给出提示。
- **待验证（需 Linux 主机 / 真实 FFmpeg / 板卡）**：
  - Linux 完整构建与全量测试（V4L2、SocketTransport、FFmpeg 实现）：`cmake -B build -DBUILD_TESTS=ON && cmake --build build -j && ctest --test-dir build --output-on-failure`
  - 真实 FFmpeg 环境编码尾帧计数与 RTP 重组解码
  - 独立 ASan / TSan 构建与测试
  - ARM64 交叉构建（`aarch64-linux-gnu` 工具链）
  - A12 真机验收：同格式拔插恢复、格式不兼容明确退出，记录板型/输入/运行时长/帧率/丢帧/延迟分位数/CPU/RSS/池高水位/停机耗时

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
