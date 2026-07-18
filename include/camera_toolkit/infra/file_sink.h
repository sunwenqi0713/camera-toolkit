/**
 * @file file_sink.h
 * @brief IByteSink 的基础设施实现：文件落盘 / 丢弃
 *
 * FileSink 依赖 <fstream>（故归属基础设施层）；NullSink 为无输出目标时的
 * 空实现，与 FileSink 成对提供，便于组合根按配置二选一。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>

#include "camera_toolkit/core/error.h"
#include "camera_toolkit/domain/interfaces.h"

namespace camera_toolkit {

/**
 * @brief 丢弃型 sink（无输出目标时）
 */
class NullSink : public IByteSink {
 public:
  void write(const uint8_t*, size_t) override {}
};

/**
 * @brief 文件 sink（线程安全追加写）
 */
class FileSink : public IByteSink {
 public:
  static Result<std::shared_ptr<FileSink>> create(const std::string& path) {
    auto ofs = std::make_unique<std::ofstream>(path, std::ios::binary);
    if (!ofs->is_open()) {
      return makeError(ErrorCode::InvalidArgument, "cannot open output file: " + path);
    }
    return std::shared_ptr<FileSink>(new FileSink(std::move(ofs)));
  }

  void write(const uint8_t* data, size_t size) override {
    if (!data || size == 0) return;
    std::lock_guard<std::mutex> lk(mutex_);
    ofs_->write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
  }

 private:
  explicit FileSink(std::unique_ptr<std::ofstream> ofs) : ofs_(std::move(ofs)) {}
  std::unique_ptr<std::ofstream> ofs_;
  std::mutex mutex_;
};

}  // namespace camera_toolkit
