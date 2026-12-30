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

add_ct_test(test_rtp_packetizer)
add_ct_test(test_bitmap_overlay)
add_ct_test(test_pipeline)
add_ct_test(test_factory_validation)
# 配置校验测试需要内部校验头文件
target_include_directories(test_factory_validation PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_core_test(test_file_sink)

add_core_test(test_bounded_queue)
add_core_test(test_frame_pool)
add_core_test(test_retry)
