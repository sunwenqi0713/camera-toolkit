# 消费者闭环示例

验证**安装后**的 `camera_toolkit` 能被 `find_package` 正确发现，且两个公共目标都可链接：

| 可执行 | 链接的目标 | 说明 |
|---|---|---|
| `use_pipeline` | `camera_toolkit::camera_toolkit` | 完整库；消费者无需自行链接 FFmpeg（FFmpeg 是库的 PRIVATE 依赖） |
| `use_core` | `camera_toolkit::core` | 仅核心/领域头（header-only + Threads），不牵涉 FFmpeg/V4L2 |

## 前置

- 构建并安装库本身需要 FFmpeg 开发包（见仓库根 README）。
- 包配置按需查找 FFmpeg：链接**动态库**或仅使用 `camera_toolkit::core` 的消费者无需 FFmpeg 开发包与
  `pkg-config`；链接**静态库**的完整库消费者需要：

```bash
sudo apt-get install pkg-config libavcodec-dev libswscale-dev libavutil-dev
```

## 步骤

```bash
# 1) 构建并安装库到某个前缀
cmake -S <repo-root> -B build
cmake --build build -j
cmake --install build --prefix /tmp/ct-install

# 2) 独立配置本消费者工程，指向安装前缀
cmake -S examples/consumer -B build-consumer -DCMAKE_PREFIX_PATH=/tmp/ct-install
cmake --build build-consumer -j

# 3) 运行
./build-consumer/use_core        # 仅核心：打印 "core-only OK, frame size = 6144 bytes"
./build-consumer/use_pipeline    # 完整库：无摄像头时打印装配错误并正常退出（返回 0）
```

配置阶段应看到：`camera_toolkit found via find_package: version 3.0.0`。

### 静态库安装变体

```bash
cmake -S <repo-root> -B build-static -DBUILD_SHARED_LIBS=OFF
cmake --build build-static -j
cmake --install build-static --prefix /tmp/ct-install-static
cmake -S examples/consumer -B build-consumer-static -DCMAKE_PREFIX_PATH=/tmp/ct-install-static
cmake --build build-consumer-static -j
```

## 两种构建模式

本工程的 `CMakeLists.txt` 会自动判别构建模式：

- **独立模式（推荐，验证闭环）**：如上，本目录为顶层 → 调用 `project()` + `find_package(camera_toolkit)`，
  链接的是**已安装**的包。这是验证 `install` + `find_package` 完整闭环的方式。
- **in-tree 模式（本地快速验证）**：在仓库根用 `-DBUILD_EXAMPLES=ON` 配置时，主构建会
  `add_subdirectory(examples/consumer)`，此时直接复用**构建树内**的 alias 目标
  （`camera_toolkit::camera_toolkit` / `camera_toolkit::core`），无需先安装：

  ```bash
  cmake -S <repo-root> -B build -DBUILD_EXAMPLES=ON
  cmake --build build -j
  ./build/examples/consumer/use_core
  ```

  > 注意：in-tree 模式走的是构建树目标，**不**经过 `find_package`，因此不能替代独立模式对
  > 安装/导出配置（`EXPORT_NAME`、`find_dependency` 等）的验证。
