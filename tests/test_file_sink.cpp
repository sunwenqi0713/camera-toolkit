/**
 * @file test_file_sink.cpp
 * @brief FileSink / NullSink 单元测试：写入、显式 finish、失败语义
 */
#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "camera_toolkit/infra/file_sink.h"

using namespace camera_toolkit;

namespace {

std::string tempPath(const std::string& name) {
  auto p = std::filesystem::temp_directory_path() / ("camera_toolkit_" + name);
  std::error_code ec;
  std::filesystem::remove(p, ec);
  return p.string();
}

}  // namespace

TEST(FileSinkTest, NullSinkAcceptsWritesAndFinish) {
  NullSink sink;
  const uint8_t data[] = {1, 2, 3};
  EXPECT_TRUE(sink.write(data, sizeof(data)).has_value());
  EXPECT_TRUE(sink.finish().has_value());
}

TEST(FileSinkTest, WritesBytesAndFinishFlushesToDisk) {
  const std::string path = tempPath("sink_ok.h264");
  auto created = FileSink::create(path);
  ASSERT_TRUE(created.has_value());
  auto sink = created.value();

  const std::vector<uint8_t> a = {0x00, 0x00, 0x00, 0x01, 0x67};
  const std::vector<uint8_t> b = {0x00, 0x00, 0x01, 0x65, 0xAA, 0xBB};
  ASSERT_TRUE(sink->write(a.data(), a.size()).has_value());
  ASSERT_TRUE(sink->write(b.data(), b.size()).has_value());
  ASSERT_TRUE(sink->finish().has_value());
  // finish 幂等
  EXPECT_TRUE(sink->finish().has_value());

  std::ifstream ifs(path, std::ios::binary);
  ASSERT_TRUE(ifs.is_open());
  std::vector<uint8_t> content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  std::vector<uint8_t> expected = a;
  expected.insert(expected.end(), b.begin(), b.end());
  EXPECT_EQ(content, expected);

  // finish 之后禁止再写
  auto after = sink->write(a.data(), a.size());
  ASSERT_FALSE(after.has_value());
  EXPECT_EQ(after.error().code, ErrorCode::WriteFailed);

  std::error_code ec;
  std::filesystem::remove(path, ec);
}

TEST(FileSinkTest, RejectsNullBufferAndInvalidPath) {
  const std::string path = tempPath("sink_null.h264");
  auto created = FileSink::create(path);
  ASSERT_TRUE(created.has_value());
  auto sink = created.value();
  auto r = sink->write(nullptr, 4);
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, ErrorCode::WriteFailed);
  EXPECT_TRUE(sink->write(nullptr, 0).has_value());
  EXPECT_TRUE(sink->finish().has_value());

  std::error_code ec;
  std::filesystem::remove(path, ec);

  auto bad = FileSink::create((std::filesystem::temp_directory_path() / "camera_toolkit_no_such_dir" /
                               "nested" / "out.h264")
                                  .string());
  ASSERT_FALSE(bad.has_value());
  EXPECT_EQ(bad.error().code, ErrorCode::InvalidArgument);
}

TEST(FileSinkTest, RefusesExistingFileWithoutOverwriteAndTruncatesWhenRequested) {
  const std::string path = tempPath("sink_exists.h264");
  {
    std::ofstream ofs(path, std::ios::binary);
    ofs << "old-content";
  }

  // 默认拒绝覆盖已存在文件，且不截断/不清空原内容
  auto refused = FileSink::create(path);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code, ErrorCode::InvalidArgument);
  {
    std::ifstream ifs(path, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    EXPECT_EQ(content, "old-content");
  }

  // 显式 overwrite=true 才允许覆盖并截断旧内容
  auto replaced = FileSink::create(path, true);
  ASSERT_TRUE(replaced.has_value());
  auto sink = replaced.value();
  const uint8_t data[] = {1, 2, 3};
  ASSERT_TRUE(sink->write(data, sizeof(data)).has_value());
  ASSERT_TRUE(sink->finish().has_value());
  {
    std::ifstream ifs(path, std::ios::binary);
    std::vector<uint8_t> content((std::istreambuf_iterator<char>(ifs)),
                                 std::istreambuf_iterator<char>());
    std::vector<uint8_t> expected = {1, 2, 3};
    EXPECT_EQ(content, expected);
  }

  std::error_code ec;
  std::filesystem::remove(path, ec);
}
