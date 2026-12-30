/**
 * @file error.h
 * @brief 统一错误模型：ErrorCode / Error / Result<T>
 *
 * 采用 std::expected 思想（C++17 自研 Result<T,Error>）。
 * - 可恢复的运行期失败 → 返回 Result（不抛异常）
 * - 编程/契约错误       → assert 或抛异常
 * - 构造期不可用        → 工厂返回 Result<unique_ptr>
 */
#pragma once

#include <cassert>
#include <optional>
#include <string>
#include <utility>

namespace camera_toolkit {

/**
 * @brief 统一错误码
 */
enum class ErrorCode {
  Ok = 0,             /**< 成功 */
  Timeout,            /**< 超时（无数据但非错误） */
  Again,              /**< 暂时无输出，稍后重试（如编码器延迟） */
  DeviceNotFound,     /**< 设备不存在或无法识别 */
  DeviceError,        /**< 设备 I/O 错误 */
  UnsupportedFormat,  /**< 不支持的像素格式 */
  CodecInitFailed,    /**< 编解码器初始化失败 */
  EncodeFailed,       /**< 编码失败 */
  ConvertFailed,      /**< 色彩转换失败 */
  BufferOverflow,     /**< 缓冲区溢出 */
  OutOfBuffers,       /**< 帧池耗尽 */
  ConnectionFailed,   /**< 网络连接失败 */
  SendFailed,         /**< 发送失败 */
  InvalidArgument,    /**< 非法参数 */
  InvalidState,       /**< 非法状态转移 */
  Cancelled,          /**< 主动取消（不算故障） */
  WriteFailed,        /**< 文件/字节 sink 写入、刷新或关闭失败 */
  PacketizeFailed,    /**< RTP 打包/码流解析失败 */
  AccessUnitTooLarge, /**< 单个编码访问单元超过配置上限 */
  Unknown             /**< 未分类错误 */
};

/**
 * @brief 将错误码转为可读字符串
 */
inline const char* toString(ErrorCode code) {
  switch (code) {
    case ErrorCode::Ok: return "Ok";
    case ErrorCode::Timeout: return "Timeout";
    case ErrorCode::Again: return "Again";
    case ErrorCode::DeviceNotFound: return "DeviceNotFound";
    case ErrorCode::DeviceError: return "DeviceError";
    case ErrorCode::UnsupportedFormat: return "UnsupportedFormat";
    case ErrorCode::CodecInitFailed: return "CodecInitFailed";
    case ErrorCode::EncodeFailed: return "EncodeFailed";
    case ErrorCode::ConvertFailed: return "ConvertFailed";
    case ErrorCode::BufferOverflow: return "BufferOverflow";
    case ErrorCode::OutOfBuffers: return "OutOfBuffers";
    case ErrorCode::ConnectionFailed: return "ConnectionFailed";
    case ErrorCode::SendFailed: return "SendFailed";
    case ErrorCode::InvalidArgument: return "InvalidArgument";
    case ErrorCode::InvalidState: return "InvalidState";
    case ErrorCode::Cancelled: return "Cancelled";
    case ErrorCode::WriteFailed: return "WriteFailed";
    case ErrorCode::PacketizeFailed: return "PacketizeFailed";
    case ErrorCode::AccessUnitTooLarge: return "AccessUnitTooLarge";
    case ErrorCode::Unknown: return "Unknown";
  }
  return "Unknown";
}

/**
 * @brief 错误严重级别：决定统一的恢复策略
 *
 * - Transient：本次操作无数据/暂时失败，直接重试即可（不重建组件）。
 * - Recoverable：组件底层资源可能已失效，应触发 reset()/reconnect() 恢复流程。
 * - Fatal：配置或契约错误，恢复无意义，流水线应进入 Faulted。
 */
enum class ErrorSeverity { Transient, Recoverable, Fatal };

/**
 * @brief 错误码 → 严重级别的统一映射（所有阶段共用，避免各处 ad-hoc 判断）
 */
inline ErrorSeverity severityOf(ErrorCode code) {
  switch (code) {
    case ErrorCode::Ok:
    case ErrorCode::Timeout:
    case ErrorCode::Again:
    case ErrorCode::OutOfBuffers:
    case ErrorCode::BufferOverflow:
    case ErrorCode::Cancelled:
      return ErrorSeverity::Transient;
    case ErrorCode::DeviceError:
    case ErrorCode::EncodeFailed:
    case ErrorCode::ConnectionFailed:
    case ErrorCode::SendFailed:
      return ErrorSeverity::Recoverable;
    case ErrorCode::DeviceNotFound:
    case ErrorCode::UnsupportedFormat:
    case ErrorCode::CodecInitFailed:
    case ErrorCode::ConvertFailed:
    case ErrorCode::InvalidArgument:
    case ErrorCode::InvalidState:
    case ErrorCode::WriteFailed:
    case ErrorCode::PacketizeFailed:
    case ErrorCode::AccessUnitTooLarge:
    case ErrorCode::Unknown:
      return ErrorSeverity::Fatal;
  }
  return ErrorSeverity::Fatal;
}

/**
 * @brief 错误对象：错误码 + 详情
 */
struct Error {
  ErrorCode code = ErrorCode::Unknown; /**< 错误码 */
  std::string detail;                  /**< 人类可读的错误详情 */

  Error() = default;
  Error(ErrorCode c, std::string d = {}) : code(c), detail(std::move(d)) {}

  /** @brief 组合为完整消息，如 "EncodeFailed: could not open codec" */
  std::string message() const {
    std::string m = toString(code);
    if (!detail.empty()) m += ": " + detail;
    return m;
  }
};

/**
 * @brief 便捷构造错误
 */
inline Error makeError(ErrorCode code, std::string detail = {}) { return Error(code, std::move(detail)); }

/**
 * @brief 结果类型：要么持有值 T，要么持有 Error
 *
 * 用法：
 * @code
 *   Result<int> f() {
 *     if (bad) return makeError(ErrorCode::InvalidArgument, "x");
 *     return 42;                       // 隐式转为成功
 *   }
 *   auto r = f();
 *   if (!r) log(r.error().message());
 *   else use(r.value());
 * @endcode
 */
template <class T>
class Result {
 public:
  // 成功：从值隐式构造
  Result(T value) : value_(std::move(value)), ok_(true) {}
  // 失败：从 Error 隐式构造（便于 `return makeError(...)`）
  Result(Error error) : error_(std::move(error)), ok_(false) {}

  bool has_value() const noexcept { return ok_; }
  explicit operator bool() const noexcept { return ok_; }

  T& value() & {
    assert(ok_ && "Result::value() called on an error result");
    return *value_;
  }
  const T& value() const& {
    assert(ok_ && "Result::value() called on an error result");
    return *value_;
  }
  T&& value() && {
    assert(ok_ && "Result::value() called on an error result");
    return std::move(*value_);
  }

  const Error& error() const noexcept { return error_; }

  T value_or(T fallback) const { return ok_ ? *value_ : std::move(fallback); }

 private:
  std::optional<T> value_;
  Error error_;
  bool ok_ = false;
};

/**
 * @brief Result<void> 特化：只表达成功/失败
 */
template <>
class Result<void> {
 public:
  Result() : ok_(true) {}                       // 成功
  Result(Error error) : error_(std::move(error)), ok_(false) {}  // 失败

  bool has_value() const noexcept { return ok_; }
  explicit operator bool() const noexcept { return ok_; }
  const Error& error() const noexcept { return error_; }

 private:
  Error error_;
  bool ok_ = false;
};

/** @brief 显式的成功结果（用于 Result<void>） */
inline Result<void> ok() { return Result<void>(); }

}  // namespace camera_toolkit
