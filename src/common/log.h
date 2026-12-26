// Process-wide logger: OutputDebugStringW + append-only UTF-8 file.
//
// NOTE: this logger is synchronous (mutex + one append). It is intended
// for startup, UI and state-machine threads. The composition thread must not
// log per frame because file I/O can block rendering.
#pragma once

#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "common/error.h"
#include "common/format.h"
#include "common/win32_raii.h"

namespace wlp {

enum class LogLevel : int {
  Trace = 0,
  Debug = 1,
  Info = 2,
  Warn = 3,
  Error = 4,
  Critical = 5,
  Off = 6,
};

[[nodiscard]] const wchar_t* ToString(LogLevel level) noexcept;
[[nodiscard]] std::optional<LogLevel> ParseLogLevel(std::wstring_view text);

struct LogOptions {
  LogLevel level = LogLevel::Info;
  bool to_debugger = true;
  bool to_file = true;
  std::wstring file_path;  // full path; environment variables are expanded
  bool truncate_file = false;
};

class Logger {
 public:
  [[nodiscard]] static Logger& Instance();

  Logger(const Logger&) = delete;
  Logger& operator=(const Logger&) = delete;

  // Re-initializes the logger. Returns an error when the file cannot be
  // opened; callers may continue with debugger-only output.
  Status Initialize(const LogOptions& options);
  void Shutdown();

  [[nodiscard]] bool enabled(LogLevel level) const noexcept;
  void Write(LogLevel level, std::wstring_view message);

  [[nodiscard]] const std::wstring& file_path() const noexcept { return file_path_; }

 private:
  Logger() = default;
  ~Logger();

  mutable std::mutex mutex_;
  LogLevel level_ = LogLevel::Info;
  bool to_debugger_ = true;
  win32::UniqueHandle file_;
  std::wstring file_path_;
};

void LogMessage(LogLevel level, std::wstring_view message);

template <typename... Args>
void LogFmt(LogLevel level, std::wstring_view fmt, Args&&... args) {
  Logger::Instance().Write(level, Format(fmt, std::forward<Args>(args)...));
}

template <typename... Args>
void LogTrace(std::wstring_view fmt, Args&&... args) {
  LogFmt(LogLevel::Trace, fmt, std::forward<Args>(args)...);
}
template <typename... Args>
void LogDebug(std::wstring_view fmt, Args&&... args) {
  LogFmt(LogLevel::Debug, fmt, std::forward<Args>(args)...);
}
template <typename... Args>
void LogInfo(std::wstring_view fmt, Args&&... args) {
  LogFmt(LogLevel::Info, fmt, std::forward<Args>(args)...);
}
template <typename... Args>
void LogWarn(std::wstring_view fmt, Args&&... args) {
  LogFmt(LogLevel::Warn, fmt, std::forward<Args>(args)...);
}
template <typename... Args>
void LogError(std::wstring_view fmt, Args&&... args) {
  LogFmt(LogLevel::Error, fmt, std::forward<Args>(args)...);
}
template <typename... Args>
void LogCritical(std::wstring_view fmt, Args&&... args) {
  LogFmt(LogLevel::Critical, fmt, std::forward<Args>(args)...);
}

void LogError(const Error& error);
void LogStatus(const Status& status);  // logs at error level only on failure

}  // namespace wlp
