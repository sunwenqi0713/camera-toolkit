/**
 * @file logger.h
 * @brief 日志抽象：ILogger + 全局日志门面
 *
 * 取代旧的硬编码 std::cout/cerr（log.h）。支持级别、sink 注入、结构化。
 * 库内部通过 CT_LOG_* 宏或 log::* 门面输出；调用方可注入自定义 ILogger
 * （如写入 syslog、文件、静音等），测试时可注入捕获型 logger 断言日志。
 */
#pragma once

#include <iostream>
#include <memory>
#include <mutex>
#include <string>

namespace camera_toolkit {

/**
 * @brief 日志级别
 */
enum class LogLevel { Trace = 0, Debug, Info, Warn, Error, Off };

inline const char* toString(LogLevel lvl) {
  switch (lvl) {
    case LogLevel::Trace: return "TRACE";
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Info: return "INFO";
    case LogLevel::Warn: return "WARN";
    case LogLevel::Error: return "ERROR";
    case LogLevel::Off: return "OFF";
  }
  return "?";
}

/**
 * @brief 日志接口（可注入）
 */
class ILogger {
 public:
  virtual ~ILogger() = default;
  virtual void log(LogLevel level, const std::string& msg) = 0;
};

/**
 * @brief 控制台 logger（线程安全，默认实现）
 */
class ConsoleLogger : public ILogger {
 public:
  explicit ConsoleLogger(LogLevel minLevel = LogLevel::Info) : minLevel_(minLevel) {}

  void log(LogLevel level, const std::string& msg) override {
    if (level < minLevel_) return;
    std::lock_guard<std::mutex> lk(mutex_);
    std::ostream& os = (level >= LogLevel::Warn) ? std::cerr : std::cout;
    os << "[" << toString(level) << "] " << msg << std::endl;
  }

  void setMinLevel(LogLevel lvl) { minLevel_ = lvl; }

 private:
  LogLevel minLevel_;
  std::mutex mutex_;
};

/**
 * @brief 静默 logger（测试用）
 */
class NullLogger : public ILogger {
 public:
  void log(LogLevel, const std::string&) override {}
};

/**
 * @brief 全局日志门面：库内部默认输出目标，可被替换
 */
namespace log {

inline std::shared_ptr<ILogger>& sink() {
  static std::shared_ptr<ILogger> instance = std::make_shared<ConsoleLogger>();
  return instance;
}

/** @brief 替换全局日志 sink（调用方/测试注入） */
inline void setSink(std::shared_ptr<ILogger> logger) {
  sink() = logger ? std::move(logger) : std::make_shared<NullLogger>();
}

inline void trace(const std::string& m) { sink()->log(LogLevel::Trace, m); }
inline void debug(const std::string& m) { sink()->log(LogLevel::Debug, m); }
inline void info(const std::string& m) { sink()->log(LogLevel::Info, m); }
inline void warn(const std::string& m) { sink()->log(LogLevel::Warn, m); }
inline void error(const std::string& m) { sink()->log(LogLevel::Error, m); }

}  // namespace log
}  // namespace camera_toolkit
