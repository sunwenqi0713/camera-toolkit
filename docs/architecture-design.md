# Camera Toolkit 软件架构设计文档

> 版本：2.2　│　日期：2026-07-14
>
> 目标读者：核心开发者、架构评审、后续维护者

---

## 目录

1. [系统概述与核心业务流程](#1-系统概述与核心业务流程)
2. [架构总览](#2-架构总览)
3. [分层职责](#3-分层职责)
4. [领域接口设计（SRP / ISP）](#4-领域接口设计srp--isp)
5. [数据所有权模型](#5-数据所有权模型)
6. [并发与线程模型](#6-并发与线程模型)
7. [状态管理](#7-状态管理)
8. [错误处理模型](#8-错误处理模型)
9. [错误恢复与自愈](#9-错误恢复与自愈)
10. [可测试性与依赖注入](#10-可测试性与依赖注入)
11. [构建与依赖管理](#11-构建与依赖管理)

---

## 1. 系统概述与核心业务流程

### 1.1 系统定位

Camera Toolkit 是一个面向 **Linux 嵌入式/边缘设备（树莓派等）** 的视频采集与实时流媒体处理 C++17 库。它把「从 USB 摄像头采集原始帧」到「以 RTP 流推送到远端」的完整链路，拆分为一组职责单一、可独立开关的处理阶段，并附带一个 `camtool` 命令行工具用于端到端验证。

典型应用场景：低延迟视频监控、远程巡检推流、RTSP/RTP 服务端的编码打包侧。

### 1.2 核心业务流程

**主流程 A：实时推流全链路**

```
V4L2 采集原始帧 → swscale 转 YUV420 → 叠加时间戳 → H.264 编码为 NALU
    → FU-A 打包为 RTP → UDP/TCP 发送
```

**主流程 B：分级处理（阶段可裁剪）**

各处理阶段均可独立启停：仅采集、+转换、+编码、+打包、+网络。未启用网络时，末级字节可落盘到文件。阶段组合由 `PipelineSpec` 的开关字段声明，装配时按需构造对应组件。

---

## 2. 架构总览

系统采用**四层 + 核心基础设施**的分层结构。依赖方向严格单向向下：上层依赖下层的抽象，具体实现只在最底层出现。

```mermaid
flowchart TB
    subgraph L1["表现层 Presentation"]
        CLIAPP["camtool (CLI)"]
        SDKUSER["库使用方 (SDK)"]
    end

    subgraph L2["应用层 Application"]
        FACTORY["buildStandardPipeline<br/>(组合根 / 依赖注入)"]
        PIPE["Pipeline 编排器<br/>(生命周期 + FSM + 三线程)"]
    end

    subgraph L3["领域层 Domain (纯接口, 零三方依赖)"]
        ISRC["IVideoSource"]
        ICC["ICameraControl"]
        ICVT["IFrameConverter"]
        IENC["IVideoEncoder"]
        IPAC["IPacketizer"]
        ITX["ITransport"]
        IOVL["IOverlay"]
        ICLK["IClock"]
        ISNK["IByteSink"]
    end

    subgraph L4["基础设施层 Infrastructure (领域接口的具体实现)"]
        V4L2SRC["V4l2Source"]
        SWSCVT["SwscaleConverter"]
        X264ENC["FfmpegH264Encoder"]
        RTPPAC["RtpPacketizer"]
        SOCKTX["SocketTransport"]
        BMPOVL["BitmapOverlay"]
        SYSCLK["SystemClock"]
        FSINK["FileSink / NullSink"]
    end

    subgraph CORE["核心基础设施 Core (无外部依赖)"]
        FRAME["FrameBuffer / FramePool<br/>(RAII 拥有 + 引用计数)"]
        QUEUE["BoundedQueue&lt;T&gt;<br/>(线程安全 + 背压)"]
        THR["StoppableThread / StopToken<br/>(C++17, jthread 语义)"]
        RESULT["Result&lt;T,Error&gt; / ErrorCode"]
        FSM["StateMachine&lt;State&gt;"]
        LOGGER["ILogger / ConsoleLogger"]
    end

    CLIAPP --> FACTORY
    SDKUSER --> FACTORY
    FACTORY --> PIPE
    PIPE --> ISRC & ICVT & IENC & IPAC & ITX & IOVL & ISNK

    ISRC -.实现.-> V4L2SRC
    ICC  -.实现.-> V4L2SRC
    ICVT -.实现.-> SWSCVT
    IENC -.实现.-> X264ENC
    IPAC -.实现.-> RTPPAC
    ITX  -.实现.-> SOCKTX
    IOVL -.实现.-> BMPOVL
    ICLK -.实现.-> SYSCLK
    ISNK -.实现.-> FSINK

    V4L2SRC & SWSCVT & X264ENC & RTPPAC & SOCKTX & BMPOVL --> FRAME
    PIPE --> QUEUE & THR & FSM
    ISRC & ICVT & IENC & ITX --> RESULT

    style L3 fill:#4ecdc4,color:#000
    style CORE fill:#95e1d3,color:#000
```

**分层要点：**

- **领域层（Domain）**：只有纯虚接口与值类型，**零三方依赖**，是可测试性的基石。
- **基础设施层（Infrastructure）**：领域接口的全部具体实现集中于此。依赖三方/硬件的实现（`V4l2Source` / `SwscaleConverter` / `FfmpegH264Encoder` / `SocketTransport`）把 FFmpeg / V4L2 / POSIX socket 关进"隔离舱"，通过 PIMPL 隐藏三方头文件；不依赖三方库的纯逻辑实现（`RtpPacketizer` / `BitmapOverlay` / `FileSink`）同样归此层，使"接口实现"始终只在一处查找。
- **核心（Core）**：跨层复用的所有权、并发、错误、状态、日志原语，无外部依赖，全部 header-only。
- **应用层（Application）**：`Pipeline` 负责编排与线程生命周期；`buildStandardPipeline` 作为组合根完成依赖注入。末级落地端口 `IByteSink` 属领域层，其实现 `FileSink` / `NullSink` 属基础设施层。
- **表现层（Presentation）**：`camtool` 与库使用方仅负责填写配置、驱动启停。

---

## 3. 分层职责

### 3.1 处理阶段与实现映射

| 领域接口 | 职责 | 生产实现 | 外部依赖 |
|---|---|---|---|
| `IVideoSource` | 采集视频帧，产出拥有型帧 | `V4l2Source` | V4L2 / POSIX |
| `ICameraControl` | 亮度/对比度/饱和度控制 | `V4l2Source` | V4L2 |
| `IFrameConverter` | 像素格式/分辨率转换 | `SwscaleConverter` | FFmpeg swscale |
| `IOverlay` | 在帧上叠加时间戳/文字 | `BitmapOverlay` | 内置位图字体 |
| `IVideoEncoder` | H.264 编码、重配置、请求关键帧 | `FfmpegH264Encoder` | FFmpeg libavcodec |
| `IPacketizer` | NAL → RTP（FU-A 分片） | `RtpPacketizer` | POSIX（字节序） |
| `ITransport` | UDP/TCP 发送 + 连接状态 | `SocketTransport` | POSIX socket |
| `IClock` | 单调毫秒时钟 | `SystemClock` | `std::chrono` |

每个基础设施实现均采用 `class Impl; std::unique_ptr<Impl> impl_;` 的 PIMPL 惯用法，将三方库头文件隔离在 `.cpp` 内，保证：头文件不泄漏三方依赖、ABI 稳定、编译隔离良好。

### 3.2 关键设计约束

- **依赖倒置**：`Pipeline` 与应用层只依赖领域接口，从不引用具体实现类型或三方库；具体类型的选择集中在组合根 `buildStandardPipeline`。
- **三方依赖不外泄**：FFmpeg 等以 `PRIVATE` 方式链接进库，领域层与库使用方均不感知（见 [§11](#11-构建与依赖管理)）。
- **数据跨阶段以拥有型对象传递**：阶段间不共享指向内部缓冲区的裸指针，保证跨线程生命周期安全（见 [§5](#5-数据所有权模型)）。

---

## 4. 领域接口设计（SRP / ISP）

接口遵循**单一职责（SRP）**与**接口隔离（ISP）**：每个接口只描述一件事，调用方只依赖其真正需要的能力。所有接口位于 `include/camera_toolkit/domain/interfaces.h`，命名空间 `camera_toolkit`。

```cpp
using Duration = std::chrono::milliseconds;   // 定义于 core/time.h，全库共用

// 采集：只负责产出帧
class IVideoSource {
 public:
  virtual ~IVideoSource() = default;
  virtual Result<void>     start() = 0;
  virtual Result<void>     stop()  = 0;
  virtual Result<FramePtr> nextFrame(Duration timeout) = 0;  // 拥有型帧，可安全持有/入队
  virtual FrameFormat      format() const = 0;
  virtual Result<void>     reset();                          // 恢复契约：完全重开设备
};

// 图像控制：从采集职责中拆出（ISP），推流路径无需依赖它
class ICameraControl {
 public:
  virtual ~ICameraControl() = default;
  virtual std::optional<ControlRange> range(CameraControlId id) const = 0;
  virtual Result<int>  get(CameraControlId id) const = 0;
  virtual Result<void> set(CameraControlId id, int value) = 0;
};

class IFrameConverter {
 public:
  virtual ~IFrameConverter() = default;
  virtual Result<FramePtr> convert(const FrameView& input) = 0;
  virtual FrameFormat      outputFormat() const = 0;
};

class IOverlay {                       // 时间戳/水印，原地修改帧
 public:
  virtual ~IOverlay() = default;
  virtual Result<void> apply(FrameBuffer& frame) = 0;
};

class IVideoEncoder {
 public:
  virtual ~IVideoEncoder() = default;
  virtual Result<EncodedFrame> encode(const FrameView& input) = 0;  // Again = 编码器延迟
  virtual Result<void>         reconfigure(const EncoderParams& params) = 0;
  virtual void                 requestKeyFrame() = 0;               // 必须线程安全（原子标志）
  virtual Result<void>         reset();                             // 恢复契约：重建编码上下文
};

class IPacketizer {                    // NAL → RTP
 public:
  virtual ~IPacketizer() = default;
  virtual void                  submit(const EncodedFrame& frame) = 0;
  virtual std::optional<Packet> next() = 0;
};

class ITransport {
 public:
  virtual ~ITransport() = default;
  virtual Result<size_t>  send(const Packet& packet) = 0;
  virtual ConnectionState state() const = 0;
  virtual Result<void>    reconnect();   // 恢复契约：断线重建连接
};

class IClock {                         // 注入以使时间戳可确定性测试
 public:
  virtual ~IClock() = default;
  virtual int64_t nowMillis() const = 0;
};
```

**设计说明：**

- 采集与图像控制拆成两个接口（`IVideoSource` + `ICameraControl`）：推流路径只依赖前者，不被迫耦合亮度等控制 API。
- 编码器以 `reconfigure(const EncoderParams&)` 承载运行期参数调整，返回 `Result<void>`，语义明确、可上报失败。
- 时钟以 `IClock` 抽象注入，使 RTP 时间戳、时间戳叠加等时间相关逻辑可在测试中确定性复现。
- **恢复契约**（`reset()` / `reconnect()`）带默认实现：`IVideoSource::reset()` 默认为 `stop()+start()`，
  `IVideoEncoder::reset()` 默认为无操作，`ITransport::reconnect()` 默认返回"不支持"。
  硬件/有状态实现覆写为完整的资源重建（见 [§9](#9-错误恢复与自愈)），自定义/无状态实现零成本兼容。

---

## 5. 数据所有权模型

阶段之间通过**拥有型帧**传递数据，配合**对象池**复用内存，兼顾生命周期安全与低分配开销。相关类型位于 `include/camera_toolkit/core/frame.h`。

- **`FrameView`**：非拥有只读视图，显式携带 `format / width / height / pts`，用于把帧交给消费者读取，绝不延长生命周期。
- **`FrameBuffer`**：拥有像素数据，内存来自 `FramePool`。通过 `FramePtr`（`std::shared_ptr<FrameBuffer>`）在各阶段/线程间传递，最后一个引用析构时自动归还池。
- **`FramePool`**：固定容量、内存复用、线程安全的对象池。池容量即"在途帧上限"，也是背压深度。

```cpp
// 拥有型帧 + 只读视图
struct FrameView {
  const uint8_t* data = nullptr;
  size_t         size = 0;
  FrameFormat    format{};
  int64_t        pts = 0;              // 媒体时基，非墙钟
  bool empty() const noexcept;
};

class FrameBuffer {                     // 移动语义，非拷贝；由 FramePool 构造
 public:
  uint8_t*       data() noexcept;
  size_t         capacity() const noexcept;
  size_t         size() const noexcept;   void setSize(size_t);
  const FrameFormat& format() const noexcept;  void setFormat(const FrameFormat&);
  int64_t        pts() const noexcept;    void setPts(int64_t);
  FrameView      view() const noexcept;
};
using FramePtr = std::shared_ptr<FrameBuffer>;

class FramePool : public std::enable_shared_from_this<FramePool> {
 public:
  static std::shared_ptr<FramePool> create(size_t capacityBytes, size_t count);
  FramePtr acquire();                          // 池空则阻塞
  FramePtr acquireFor(std::chrono::milliseconds timeout);  // 背压：拿不到即丢帧
  FramePtr tryAcquire();                        // 非阻塞
  void     close();                             // 停机时唤醒所有等待者
};
```

**采集路径的所有权处理**：`V4l2Source` 在 `DQBUF` 取出内核 mmap 缓冲后，**拷贝一次**到从池获取的帧，随即 `QBUF` 将内核缓冲归还驱动，不跨调用持有内核缓冲——既避免"帧仍被读取时被驱动覆盖"，又保证返回给上层的帧是完全独立、可安全入队的拥有型对象。

---

## 6. 并发与线程模型

流水线采用**分级流水线（staged pipeline）+ 有界队列背压**，把不同阻塞特性的工作分派到独立线程并行执行。

```mermaid
flowchart LR
    SRC["采集线程<br/>IVideoSource.nextFrame"] -->|FramePtr| Q1(["BoundedQueue&lt;FramePtr&gt;<br/>cap=3, DropOldest"])
    Q1 --> PROC["处理线程<br/>Convert → Overlay → Encode"]
    PROC -->|EncodedFrame| Q2(["BoundedQueue&lt;EncodedFrame&gt;<br/>cap=8, Block"])
    Q2 --> OUT["输出线程<br/>Packetize → Send / Sink"]

    CTRL["Pipeline 控制器<br/>(FSM + StopToken)"] -.管理生命周期.-> SRC & PROC & OUT
```

### 6.1 设计要点

1. **线程边界按"阻塞特性"划分**，而非按阶段个数：
   - *采集线程*：`select` + `DQBUF`（I/O 阻塞）。
   - *处理线程*：CPU 密集（转换 + 叠加 + 编码）。
   - *输出线程*：打包 + 网络发送（I/O 阻塞）。
2. **`BoundedQueue<T>`（Core）**：条件变量实现，队满时按 `OverflowPolicy` 处理——
   - `DropOldest`：丢弃最旧元素，实时流优先低延迟（默认用于原始帧队列）；
   - `Block`：阻塞生产者，落盘等场景优先不丢帧（默认用于编码帧队列）。
   这即是**背压**机制。
3. **生命周期用 `StoppableThread` + `StopToken`（C++17）**：`Pipeline::stop()` 请求停止 → 关闭队列与帧池唤醒阻塞调用 → 各线程在下一次 `pop` 检查 `stop_requested()` 优雅退出 → `StoppableThread` 析构自动 `request_stop()` + `join()`，杜绝 detach 泄漏与忘记 join 导致的 `std::terminate`。
4. **零跨线程别名**：队列传递的是拥有型 `FramePtr`（引用计数）与拥有型 `EncodedFrame` / `Packet`（`std::vector` 承载），从根本上避免悬空指针与数据竞争。

> **标准约束说明**：`std::jthread` / `std::stop_token` 是 **C++20** 设施，而本项目基线为 C++17（GCC 7+ / Clang 5+）。为不抬高嵌入式工具链的最低编译器门槛，`StoppableThread` / `StopToken` 用约 40 行复刻 jthread 的两个核心语义（析构自动 join + 协作式停止），接口刻意对齐，将来若全平台升级至 GCC 10+ 可无缝替换为标准设施。

### 6.2 核心并发原语

```cpp
// core/stoppable_thread.h（C++17，复刻 std::jthread 核心语义）
class StopToken {
 public:
  bool stop_requested() const noexcept;  // 由 shared_ptr<atomic_bool> 承载信号
};

class StoppableThread {
 public:
  template <class Fn> explicit StoppableThread(Fn&& fn);  // 线程体签名 void(StopToken)
  void request_stop() noexcept;
  void join();
  ~StoppableThread();                    // 析构自动 request_stop() + join()
};

// core/bounded_queue.h
enum class OverflowPolicy { Block, DropOldest };

template <class T>
class BoundedQueue {
 public:
  explicit BoundedQueue(size_t capacity, OverflowPolicy policy = OverflowPolicy::DropOldest);
  bool             push(T item, const StopToken& st, bool* dropped = nullptr);
  std::optional<T> pop(const StopToken& st);   // 空时阻塞；stop/关闭且排空返回 nullopt
  void             close();
};
```

---

## 7. 状态管理

系统状态以轻量的 `StateMachine<State>`（Core，纯逻辑、无依赖）集中管理，将状态转移变为**显式、可校验、可日志**。转移合法性由一个守卫谓词 `(from, to) -> bool` 定义，非法转移被拒绝。

```cpp
template <class State>
class StateMachine {
 public:
  using Guard = std::function<bool(State from, State to)>;
  StateMachine(State initial, Guard guard);
  State state() const;
  bool  transition(State to);            // 守卫拒绝则返回 false
};
```

### 7.1 Pipeline 生命周期状态机

```mermaid
stateDiagram-v2
    [*] --> Configured: 组件装配完成
    Configured --> Running: start()
    Running --> Draining: stop()
    Draining --> Stopped: 队列排空 / 线程回收
    Running --> Faulted: 线程内致命错误
    Configured --> Faulted: 启动失败
    Faulted --> Stopped: stop()
    Stopped --> [*]
```

### 7.2 其他状态

- **连接状态**：`ITransport` 用 `ConnectionState{ Disconnected → Connecting → Connected → Failed }` 表达网络生命周期。
- **打包状态**：`RtpPacketizer` 内部以显式状态跟踪 FU-A 分片进度（单 NALU / 首片 / 中间片 / 末片），逐包推进。

**收益**：非法转移（如未 `start` 先进入 `Draining`）被状态机拒绝并记录；状态迁移集中于一处，易于推理与测试。

---

## 8. 错误处理模型

运行期错误采用 `std::expected` 思想的自研 `Result<T, Error>`（`include/camera_toolkit/core/error.h`），按可恢复性分为三类处理：

| 类别 | 机制 | 示例 |
|---|---|---|
| **可恢复的运行期失败** | `Result<T, Error>`（不抛异常） | 采集超时、编码器延迟、发送失败 |
| **构造期不可用** | 工厂 `create()` 返回 `Result<unique_ptr>` | 设备打不开、codec 找不到、连接失败 |
| **编程/契约错误** | 断言 / 异常 | 尺寸不匹配、空指针 |

```cpp
enum class ErrorCode {
  Ok = 0, Timeout, Again,
  DeviceNotFound, DeviceError, UnsupportedFormat,
  CodecInitFailed, EncodeFailed, ConvertFailed,
  BufferOverflow, OutOfBuffers,
  ConnectionFailed, SendFailed,
  InvalidArgument, InvalidState, Unknown
};

struct Error {
  ErrorCode   code = ErrorCode::Unknown;
  std::string detail;
  std::string message() const;           // "DeviceError: VIDIOC_DQBUF failed: ..."
};

template <class T>
class Result {                            // Result<void> 有特化
 public:
  Result(T value);                        // 成功：从值隐式构造
  Result(Error error);                    // 失败：从 Error 隐式构造
  bool has_value() const noexcept;
  explicit operator bool() const noexcept;
  T&        value() &;   const T& value() const&;   T&& value() &&;
  const Error& error() const noexcept;
};
```

**规范：**

- 语义明确区分"无数据"与"错误"：采集超时返回 `ErrorCode::Timeout`，编码器延迟返回 `ErrorCode::Again`，均非致命，调用方据码处理。
- 需要可能失败的初始化（打开设备、创建编码器、建立连接）一律通过静态工厂 `create()` 返回 `Result<std::unique_ptr<...>>`，构造函数不抛异常逃逸。
- 线程内的致命错误在 `Pipeline` 边界统一转为 `Faulted` 状态并结构化上报，杜绝异常逃逸导致 `std::terminate`。
- 日志经 `ILogger` 抽象输出（`core/logger.h`），支持级别与 sink 注入；默认 `ConsoleLogger`，测试可注入 `NullLogger` 静音或捕获断言。

---

## 9. 错误恢复与自愈

运行期故障（USB 拔插、网络断开、编码器异常）**不应直接终止流水线**。恢复体系由三部分组成：统一的错误分级、领域接口上的恢复契约、`Pipeline` 内的恢复编排。

### 9.1 错误分级（core/error.h）

`severityOf(ErrorCode)` 把所有错误码集中映射为三个级别，各线程据此采用**同一套**处理策略，杜绝各处 ad-hoc 判断：

| 级别 | 含义 | 处理 | 典型错误码 |
|---|---|---|---|
| **Transient** | 无数据/暂时失败 | 原地重试，不重建组件、不上报事件 | `Timeout` `Again` `OutOfBuffers` |
| **Recoverable** | 底层资源可能已失效 | 触发恢复契约，按退避策略重试 | `DeviceError` `EncodeFailed` `SendFailed` `ConnectionFailed` |
| **Fatal** | 配置/契约错误，恢复无意义 | 立即进入 `Faulted` | `CodecInitFailed` `InvalidArgument` `UnsupportedFormat` |

### 9.2 恢复契约（domain）

每个可恢复组件提供一个"资源重建"入口，带保守的默认实现，自定义实现零成本兼容：

| 接口方法 | 语义 | 生产实现 |
|---|---|---|
| `IVideoSource::reset()` | 完全释放并重新获取设备，成功后可直接继续 `nextFrame` | `V4l2Source`：close → open → init → mmap → STREAMON（覆盖 USB 拔插） |
| `IVideoEncoder::reset()` | 以当前参数重建编码内部状态 | `FfmpegH264Encoder`：释放并重建全部 FFmpeg 资源 |
| `ITransport::reconnect()` | 重建到远端的连接 | `SocketTransport`：关旧 fd → 重建 socket → connect |

### 9.3 恢复编排（application/Pipeline）

恢复在**故障阶段所属的线程内**完成（不引入额外线程），统一由 `RetryPolicy`（次数预算）+ `Backoff`（指数退避，`core/retry.h`）驱动；退避等待用 `interruptibleSleep(StopToken)`，停机可即时打断。**预算耗尽才进入 `Faulted`**。

```mermaid
flowchart LR
    ERR["阶段错误"] --> SEV{severityOf}
    SEV -->|Transient| RETRY["原地重试"]
    SEV -->|Fatal| FAULT["Faulted"]
    SEV -->|Recoverable| REC["退避等待 → reset()/reconnect()"]
    REC -->|成功| RESUME["继续运行<br/>(编码/传输恢复后请求关键帧)"]
    REC -->|失败且预算未尽| REC
    REC -->|预算耗尽| FAULT
```

各阶段策略（`PipelineConfig` 可配）：

- **采集**（采集线程，`sourceRetry`，默认 5 次 / 200ms 起退避）：`nextFrame` 返回 `DeviceError` → 循环 `source->reset()` 直至成功。设备尚未回插时 `reset` 失败，计一次预算继续退避。
- **编码**（处理线程，`encoderRetry`，默认 3 次 / 50ms 起）：`encode` 返回 `EncodeFailed` → `encoder->reset()`，当前帧丢弃；恢复后 `requestKeyFrame()` 使码流从 I 帧重新可解。
- **传输**（输出线程，`transportRetry`，默认**无限重试** / 200ms 起、5s 封顶）：send 失败进入**降级模式**——继续消费队列但丢弃实时包（不阻塞上游、不积压过期数据），按退避时点调用 `reconnect()`；重连成功并验证发送后宣告恢复，同时 `requestKeyFrame()` 让解码端尽快恢复画面。网络中断默认不终止实时流水线。

**跨线程约定**：输出线程在重连成功后调用 `IVideoEncoder::requestKeyFrame()`，而 `encode()` 运行在处理线程——因此该方法约定为线程安全（`FfmpegH264Encoder` 以原子标志承载，由编码线程消费）。

### 9.4 可观测性：PipelineEvent

恢复全过程通过 `PipelineConfig::onEvent` 回调结构化上报（`StageError → RecoveryAttempt×N → Recovered / RecoveryExhausted → Faulted`），携带阶段、错误与尝试序号。回调在工作线程上同步调用，实现须线程安全且不阻塞；异常被捕获吞掉，不影响主链路。单元测试据此断言恢复路径（见 `tests/test_pipeline.cpp` 的 `PipelineRecoveryTest`）。

---

## 10. 可测试性与依赖注入

### 10.1 组合根与依赖注入

具体实现的选择集中在**组合根**：`buildStandardPipeline(const PipelineSpec&)` 根据配置装配 `PipelineComponents` 并构造 `Pipeline`。`Pipeline` 本身只持有领域接口指针，因此任意阶段都可替换为自定义或测试实现。

```cpp
// 组合根：由参数装配（应用层唯一"知道"具体类型的地方）
Result<std::unique_ptr<Pipeline>> buildStandardPipeline(const PipelineSpec& config);

// 依赖注入载体：可选阶段以 nullptr 表示跳过
struct PipelineComponents {
  std::unique_ptr<IVideoSource>    source;      // 必需
  std::unique_ptr<IFrameConverter> converter;   // 可选
  std::unique_ptr<IOverlay>        overlay;      // 可选
  std::unique_ptr<IVideoEncoder>   encoder;      // 可选
  std::unique_ptr<IPacketizer>     packetizer;   // 可选
  std::unique_ptr<ITransport>      transport;    // 可选
  std::shared_ptr<IByteSink>       sink;         // 无 transport 时的末级落地
  std::shared_ptr<IClock>          clock;
  std::vector<std::shared_ptr<FramePool>> pools; // 停机时关闭以唤醒阻塞的 acquire
};
```

### 10.2 单元测试（无需真实摄像头 / FFmpeg / 网络）

面向接口注入测试替身，即可端到端验证编排逻辑。测试替身位于 `tests/support/fakes.h`：

```cpp
PipelineComponents comps;
comps.clock     = std::make_shared<test::FakeClock>();
comps.source    = std::make_unique<test::FakeSource>(640, 480, /*frames=*/5);
comps.encoder   = std::make_unique<test::FakeEncoder>();   // 记录调用次数
comps.transport = std::make_unique<test::FakeTransport>(); // 断言发送内容
comps.sink      = std::make_shared<NullSink>();

Pipeline pipeline(std::move(comps), PipelineConfig{});
pipeline.start();
// ... 等待处理完成 ...
pipeline.stop();
EXPECT_EQ(encoder.count(), 5);
EXPECT_EQ(transport.packetCount(), 5u);
```

**关键注入点**：`IClock`（时间戳可确定性测试）、`ILogger`（测试静音/断言日志）、任意领域接口（隔离硬件与三方库）。

---

## 11. 构建与依赖管理

构建采用 **Modern CMake**，以基于 Target 的属性管理替代目录/变量式配置。

```cmake
# 1) FFmpeg 用 IMPORTED target 封装，include/lib/flags 随链接自动传播
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavcodec libavutil libswscale)

# 2) 编译警告/标准：仅构建期内部目标（不导出、不安装）
add_library(camera_toolkit_warnings INTERFACE)
target_compile_features(camera_toolkit_warnings INTERFACE cxx_std_17)
target_compile_options(camera_toolkit_warnings INTERFACE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>
    $<$<CXX_COMPILER_ID:MSVC>:/W4>)

# 3) camera_toolkit_core：核心 + 领域层（header-only，INTERFACE 库）
add_library(camera_toolkit_core INTERFACE)
add_library(camera_toolkit::core ALIAS camera_toolkit_core)
target_include_directories(camera_toolkit_core INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(camera_toolkit_core INTERFACE Threads::Threads)

# 4) camera_toolkit：基础设施 + 应用层
add_library(camera_toolkit ${camera_toolkit_SOURCES})
add_library(camera_toolkit::camera_toolkit ALIAS camera_toolkit)
target_link_libraries(camera_toolkit
    PUBLIC  camera_toolkit_core
    PRIVATE PkgConfig::FFMPEG                          # FFmpeg 严格 PRIVATE，不泄漏给下游
            $<BUILD_INTERFACE:camera_toolkit_warnings>)  # 警告目标仅构建期，不进导出接口
```

**要点：**

- FFmpeg 的 include / lib / flags 通过 `PkgConfig::FFMPEG` 一次性、正确地传播，无需手工维护 `*_LIBRARY_DIRS`。
- `PRIVATE` 链接确保三方依赖不泄漏给库使用方，与领域层零依赖的设计一致。
- 目标命名统一以 `camera_toolkit` 为前缀，公共可消费目标带 `camera_toolkit::` 别名；`camera_toolkit_warnings` 为纯构建期内部目标，经 `$<BUILD_INTERFACE:>` 链接，不导出、不安装。
- 分层 target（`camera_toolkit_core` / `camera_toolkit`）改善增量编译：改动基础设施实现不触发核心/领域纯逻辑的重编。
- 编译警告集中于 INTERFACE 库并按编译器条件下发，跨编译器可移植，为将来非 Linux 端口预留空间。

---

## 附录：目录结构

```
include/camera_toolkit/
├── core/         error.h · frame.h · logger.h · stoppable_thread.h · time.h
│                 bounded_queue.h · state_machine.h · retry.h
├── domain/       types.h · interfaces.h            # 纯接口/值类型，零三方依赖
├── infra/        v4l2_source · swscale_converter · ffmpeg_h264_encoder · rtp_packetizer
│                 socket_transport · bitmap_overlay · system_clock · file_sink
└── application/  pipeline · pipeline_factory
src/
├── infra/*.cpp   (+ 内部 pixfmt.h)
├── application/  pipeline.cpp · pipeline_factory.cpp
└── tool/         camtool.cpp
tests/
├── support/fakes.h
├── test_pipeline · test_rtp_packetizer · test_bitmap_overlay   # 集成（链完整库）
└── test_bounded_queue · test_frame_pool · test_retry           # 核心原语（仅链 core）
```
