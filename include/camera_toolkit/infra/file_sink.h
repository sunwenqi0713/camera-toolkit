/**
 * @file file_sink.h
 * @brief IByteSink 的基础设施实现：文件落盘 / 丢弃
 *
 * FileSink 依赖 <fstream>（故归属基础设施层）；NullSink 为无输出目标时的
 * 空实现，与 FileSink 成对提供，便于组合根按配置二选一。
 * write/finish 均返回 Result：失败保留原始错误码（WriteFailed），不抛异常。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "camera_toolkit/core/error.h"
#include "camera_toolkit/domain/interfaces.h"

namespace camera_toolkit {

/**
 * @brief 丢弃型 sink（无输出目标时）
 */
class NullSink : public IByteSink {
 public:
  Result<void> write(const uint8_t*, size_t) override { return ok(); }
  Result<void> finish() override { return ok(); }
};

/**
 * @brief 文件 sink（线程安全追加写，显式 finish 刷新并关闭）
 */
class FileSink : public IByteSink {
 public:
  /**
   * @brief 创建/打开输出文件
   * @param overwrite 显式覆盖已有文件；false 时已存在文件返回 InvalidArgument 且不截断
   */
  static Result<std::shared_ptr<FileSink>> create(const std::string& path, bool overwrite = false) {
    if (!overwrite) {
      std::ifstream probe(path, std::ios::binary);
      if (probe.good()) {
        return makeError(ErrorCode::InvalidArgument,
                         "output file already exists (set overwrite to replace): " + path);
      }
    }
    const std::ios::openmode mode = std::ios::binary | (overwrite ? std::ios::trunc : std::ios::out);
    auto ofs = std::make_unique<std::ofstream>(path, mode);
    if (!ofs->is_open()) {
      return makeError(ErrorCode::InvalidArgument, "cannot open output file: " + path);
    }
    return std::shared_ptr<FileSink>(new FileSink(std::move(ofs), path));
  }

  Result<void> write(const uint8_t* data, size_t size) override {
    if (size == 0) return ok();
    if (!data) {
      return makeError(ErrorCode::WriteFailed, "write failed: null buffer for " + path_);
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (finished_) {
      return makeError(ErrorCode::WriteFailed, "write after finish: " + path_);
    }
    if (!ofs_) {
      return makeError(ErrorCode::WriteFailed, "file not open: " + path_);
    }
    ofs_->write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    if (!ofs_->good()) {
      return makeError(ErrorCode::WriteFailed, "write failed: " + path_);
    }
    return ok();
  }

  Result<void> finish() override {
    std::lock_guard<std::mutex> lk(mutex_);
    if (finished_) {
      return finishError_ ? Result<void>(*finishError_) : ok();
    }
    finished_ = true;
    if (!ofs_) {
      finishError_ = makeError(ErrorCode::WriteFailed, "file not open: " + path_);
      return *finishError_;
    }
    ofs_->flush();
    const bool flushOk = ofs_->good();
    ofs_->close();
    const bool closeOk = !ofs_->fail();
    if (!flushOk || !closeOk) {
      finishError_ = makeError(ErrorCode::WriteFailed,
                               std::string("finish failed (") + (flushOk ? "flush ok" : "flush failed") + ", " +
                                   (closeOk ? "close ok" : "close failed") + "): " + path_);
      return *finishError_;
    }
    return ok();
  }

  ~FileSink() override {
    std::lock_guard<std::mutex> lk(mutex_);
    if (ofs_ && !finished_) {
      if (ofs_->is_open()) {
        ofs_->flush();
        ofs_->close();
      }
    }
  }

 private:
  FileSink(std::unique_ptr<std::ofstream> ofs, std::string path) : ofs_(std::move(ofs)), path_(std::move(path)) {}
  std::unique_ptr<std::ofstream> ofs_;
  std::string path_;
  std::mutex mutex_;
  bool finished_ = false;
  std::optional<Error> finishError_;
};

}  // namespace camera_toolkit
