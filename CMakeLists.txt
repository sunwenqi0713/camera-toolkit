# ==============================================================================
# Camera toolKit
# ==============================================================================
cmake_minimum_required(VERSION 3.16)

project(camera_toolkit
    VERSION 3.0.0
    DESCRIPTION "Camera toolkit for V4L2 capture and H.264/RTP streaming"
    LANGUAGES CXX
)

# ==============================================================================
# 选项
# ==============================================================================
option(BUILD_SHARED_LIBS "Build shared library" ON)
option(BUILD_TOOL "Build camera_toolkit command-line tool" ON)
option(BUILD_TESTS "Build unit tests" OFF)
option(BUILD_EXAMPLES "Build example consumer programs (in-tree)" OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type")
endif()
set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ==============================================================================
# 编译警告/标准：集中在 INTERFACE 目标，避免全局污染、跨编译器可移植
# ==============================================================================
# 仅构建期使用的内部目标：通过 $<BUILD_INTERFACE:> 链接，不导出、不安装
add_library(camera_toolkit_warnings INTERFACE)
target_compile_features(camera_toolkit_warnings INTERFACE cxx_std_17)
target_compile_options(camera_toolkit_warnings INTERFACE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wpedantic>
    $<$<CXX_COMPILER_ID:MSVC>:/W4>
)

# ==============================================================================
# 依赖
# ==============================================================================
find_package(Threads REQUIRED)

# FFmpeg 仅完整库与命令行工具需要；核心/领域层为 header-only，缺少 FFmpeg/pkg-config
# 时仍可从源码构建并安装 camera_toolkit::core。
set(CAMERA_TOOLKIT_HAS_FFMPEG FALSE)
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(FFMPEG QUIET IMPORTED_TARGET libavcodec libavutil libswscale)
    if(TARGET PkgConfig::FFMPEG)
        set(CAMERA_TOOLKIT_HAS_FFMPEG TRUE)
        message(STATUS "Found FFmpeg via PkgConfig::FFMPEG (libavcodec ${FFMPEG_libavcodec_VERSION})")
    endif()
endif()
if(CAMERA_TOOLKIT_HAS_FFMPEG)
    message(STATUS "FFmpeg found: building full camera_toolkit library and CLI")
else()
    message(STATUS "FFmpeg/pkg-config not found: building camera_toolkit::core only "
                   "(full library, CLI and FFmpeg-dependent tests are skipped)")
endif()

# ==============================================================================
# 配置头文件
# ==============================================================================
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/config.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/include/camera_toolkit/config.h
    @ONLY
)

# ==============================================================================
# camera_toolkit_core：核心/领域层（全部 header-only，可单独复用而不链接 FFmpeg）
# ==============================================================================
add_library(camera_toolkit_core INTERFACE)
add_library(camera_toolkit::core ALIAS camera_toolkit_core)
target_include_directories(camera_toolkit_core INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(camera_toolkit_core INTERFACE Threads::Threads)
target_compile_features(camera_toolkit_core INTERFACE cxx_std_17)
# 导出名与 in-build 别名一致：find_package 后仍是 camera_toolkit::core（而非 ..::camera_toolkit_core）
set_target_properties(camera_toolkit_core PROPERTIES EXPORT_NAME core)

# ==============================================================================
# camera_toolkit：基础设施层 + 应用层（需要 FFmpeg）
# ==============================================================================
if(CAMERA_TOOLKIT_HAS_FFMPEG)
    set(camera_toolkit_SOURCES
        src/infra/v4l2_source.cpp
        src/infra/swscale_converter.cpp
        src/infra/ffmpeg_h264_encoder.cpp
        src/infra/rtp_packetizer.cpp
        src/infra/socket_transport.cpp
        src/infra/bitmap_overlay.cpp
        src/application/pipeline.cpp
        src/application/frame_processor.cpp
        src/application/stream_output.cpp
        src/application/pipeline_factory.cpp
        src/application/spec_validation.cpp
        src/application/plan_resolution.cpp
    )

    add_library(camera_toolkit ${camera_toolkit_SOURCES})
    add_library(camera_toolkit::camera_toolkit ALIAS camera_toolkit)

    target_include_directories(camera_toolkit
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
            $<INSTALL_INTERFACE:include>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src   # 供 infra/*.cpp 引用内部 pixfmt.h
    )

    target_compile_features(camera_toolkit PUBLIC cxx_std_17)

    target_link_libraries(camera_toolkit
        PUBLIC
            camera_toolkit_core
        PRIVATE
            PkgConfig::FFMPEG                              # FFmpeg 严格 PRIVATE，不泄漏给库使用方
            $<BUILD_INTERFACE:camera_toolkit_warnings>     # 仅构建期，不进导出接口
    )

    set_target_properties(camera_toolkit PROPERTIES
        VERSION ${PROJECT_VERSION}
        SOVERSION ${PROJECT_VERSION_MAJOR}
    )
endif()

# ==============================================================================
# 命令行工具
# ==============================================================================
if(BUILD_TOOL AND TARGET camera_toolkit)
    add_executable(camtool src/tool/camtool.cpp)
    target_link_libraries(camtool PRIVATE camera_toolkit camera_toolkit_warnings)
endif()

# ==============================================================================
# 安装
# ==============================================================================
include(GNUInstallDirs)

set(_camera_toolkit_install_targets camera_toolkit_core)
if(TARGET camera_toolkit)
    list(APPEND _camera_toolkit_install_targets camera_toolkit)
endif()
install(TARGETS ${_camera_toolkit_install_targets}
    EXPORT camera_toolkit-targets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

# 安装整棵公共头文件树
install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/include/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.h"
)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/include/camera_toolkit/config.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/camera_toolkit
)

if(TARGET camtool)
    install(TARGETS camtool RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

# ==============================================================================
# CMake 包配置（find_package）
# ==============================================================================
install(EXPORT camera_toolkit-targets
    FILE camera_toolkit-targets.cmake
    NAMESPACE camera_toolkit::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/camera_toolkit
)

include(CMakePackageConfigHelpers)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/camera_toolkit-config-version.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/camera_toolkit-config.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/camera_toolkit-config.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/camera_toolkit
)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/camera_toolkit-config.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/camera_toolkit-config-version.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/camera_toolkit
)

# pkg-config（仅完整库；core-only 构建不生成指向不存在库的 .pc）
if(TARGET camera_toolkit)
    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/camera_toolkit.pc.in
        ${CMAKE_CURRENT_BINARY_DIR}/camera_toolkit.pc
        @ONLY
    )
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/camera_toolkit.pc
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
    )
endif()

# ==============================================================================
# 测试
# ==============================================================================
if(BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# ==============================================================================
# 示例（in-tree 复用 alias 目标；find_package 闭环见 examples/consumer/README.md）
# ==============================================================================
if(BUILD_EXAMPLES)
    add_subdirectory(examples/consumer)
endif()

# ==============================================================================
# 摘要
# ==============================================================================
message(STATUS "")
message(STATUS "=== camera_toolkit ${PROJECT_VERSION} ===")
message(STATUS "Build type:   ${CMAKE_BUILD_TYPE}")
message(STATUS "Shared libs:  ${BUILD_SHARED_LIBS}")
message(STATUS "FFmpeg:       ${CAMERA_TOOLKIT_HAS_FFMPEG}")
message(STATUS "Build tool:   ${BUILD_TOOL}")
message(STATUS "Build tests:  ${BUILD_TESTS}")
message(STATUS "Build examples: ${BUILD_EXAMPLES}")
message(STATUS "Install:      ${CMAKE_INSTALL_PREFIX}")
message(STATUS "====================================")
message(STATUS "")
