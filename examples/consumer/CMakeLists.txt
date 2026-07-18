# ==============================================================================
# camera_toolkit 消费者闭环示例（独立工程）
# ------------------------------------------------------------------------------
# 该工程 **不** 属于主构建，用于验证：安装后的 camera_toolkit 能被 find_package
# 正确发现，且两个公共目标都可链接：
#   - camera_toolkit::camera_toolkit  完整库（消费者无需自行链接 FFmpeg）
#   - camera_toolkit::core            仅核心/领域头（header-only）
#
# 用法见同目录 README.md。
# ==============================================================================
cmake_minimum_required(VERSION 3.16)

# 双模式：
#  - 独立构建（本目录即顶层）：project() + find_package，验证安装闭环；
#  - 作为主工程子目录（-DBUILD_EXAMPLES=ON）：直接复用 in-tree 的 alias 目标。
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(camera_toolkit_consumer LANGUAGES CXX)
    find_package(camera_toolkit REQUIRED)
    message(STATUS "camera_toolkit found via find_package: version ${camera_toolkit_VERSION}")
endif()

# 无论哪种模式，camera_toolkit::camera_toolkit 与 camera_toolkit::core 均可用。

# 1) 完整库消费者
add_executable(use_pipeline use_pipeline.cpp)
target_link_libraries(use_pipeline PRIVATE camera_toolkit::camera_toolkit)

# 2) 仅核心/领域头消费者（不牵涉 FFmpeg / V4L2 的具体实现）
add_executable(use_core use_core.cpp)
target_link_libraries(use_core PRIVATE camera_toolkit::core)
