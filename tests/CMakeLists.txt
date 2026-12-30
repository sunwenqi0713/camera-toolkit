# ==============================================================================
# 单元测试
# ==============================================================================
include(FetchContent)

FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.15.2
)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

include(GoogleTest)

# 集成测试：链接完整库（含基础设施实现 + FFmpeg）。fakes 头位于 tests/ 下。
function(add_ct_test name)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE camera_toolkit GTest::gtest_main)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    gtest_discover_tests(${name})   # 按 TEST() 粒度注册到 CTest
endfunction()

# 核心原语测试：仅链接 header-only 的 camera_toolkit_core，不牵入 FFmpeg，
# 印证"核心/领域层可脱离基础设施独立测试"的分层主张。
function(add_core_test name)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE camera_toolkit_core GTest::gtest_main)
    gtest_discover_tests(${name})
endfunction()

# 集成测试：链接完整库（含基础设施实现 + FFmpeg）。fakes 头位于 tests/ 下。
# 缺少 FFmpeg 时只构建下方核心原语测试。
if(TARGET camera_toolkit)
    add_ct_test(test_rtp_packetizer)
    add_ct_test(test_bitmap_overlay)
    add_ct_test(test_pipeline)
    add_ct_test(test_factory_validation)
    # 配置校验测试需要内部校验头文件
    target_include_directories(test_factory_validation PRIVATE ${CMAKE_SOURCE_DIR}/src)
    # Pipeline 测试直接验证内部 StreamOutput 的重连/旧数据清理语义
    target_include_directories(test_pipeline PRIVATE ${CMAKE_SOURCE_DIR}/src)
endif()
add_core_test(test_file_sink)

add_core_test(test_bounded_queue)
add_core_test(test_frame_pool)
add_core_test(test_retry)

# 端到端延迟分位统计（header-only，不依赖 FFmpeg）
add_core_test(test_latency_tracker)

# 内部 Annex B NAL 解析器（header-only，不依赖 FFmpeg）
add_core_test(test_h264_nal)
target_include_directories(test_h264_nal PRIVATE ${CMAKE_SOURCE_DIR}/src)

# 内部 H.264 AU 组装器（header-only，不依赖 FFmpeg）
add_core_test(test_au_assembler)
target_include_directories(test_au_assembler PRIVATE ${CMAKE_SOURCE_DIR}/src)

# 内部采集媒体时间跟踪器（header-only，不依赖 V4L2）
add_core_test(test_capture_time)
target_include_directories(test_capture_time PRIVATE ${CMAKE_SOURCE_DIR}/src)
