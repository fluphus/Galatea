#include "common/log.h"

#include <format>
#include <utility>

#include "common/win32_util.h"

namespace wlp {

namespace {

const wchar_t kLevelLetters[] = L"TDIWEC?";

wchar_t LevelLetter(LogLevel level) noexcept {
  const int index = static_cast<int>(level);
  if (index < 0 || index > 5) {
    return L'?';
  }
  return kLevelLetters[index];
}

std::wstring BuildLine(LogLevel level, std::wstring_view message) {
  SYSTEMTIME local{};
  ::GetLocalTime(&local);
  std::wstring line = std::format(
      L"[{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03}] [{}] [{}] ", local.wYear, local.wMonth,
      local.wDay, local.wHour, local.wMinute, local.wSecond, local.wMilliseconds,
      LevelLetter(level), ::GetCurrentProcessId());
  line.append(message);
  return line;
}

}  // namespace

const wchar_t* ToString(LogLevel level) noexcept {
  switch (level) {
    case LogLevel::Trace:
      return L"trace";
    case LogLevel::Debug:
      return L"debug";
    case LogLevel::Info:
      return L"info";
    case LogLevel::Warn:
      return L"warn";
    case LogLevel::Error:
      return L"error";
    case LogLevel::Critical:
      return L"critical";
    case LogLevel::Off:
      return L"off";
    default:
      return L"unknown";
  }
}

std::optional<LogLevel> ParseLogLevel(std::wstring_view text) {
  std::wstring lower(text);
  for (wchar_t& ch : lower) {
    if (ch >= L'A' && ch <= L'Z') {
      ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
  }
  if (lower == L"trace") return LogLevel::Trace;
  if (lower == L"debug") return LogLevel::Debug;
  if (lower == L"info") return LogLevel::Info;
  if (lower == L"warn" || lower == L"warning") return LogLevel::Warn;
  if (lower == L"error") return LogLevel::Error;
  if (lower == L"critical" || lower == L"fatal") return LogLevel::Critical;
  if (lower == L"off" || lower == L"none") return LogLevel::Off;
  return std::nullopt;
}

Logger& Logger::Instance() {
  static Logger logger;
  return logger;
}

Logger::~Logger() { Shutdown(); }

Status Logger::Initialize(const LogOptions& options) {
  std::lock_guard<std::mutex> lock(mutex_);
  level_ = options.level;
  to_debugger_ = options.to_debugger;
  file_.reset();
  file_path_.clear();
  if (!options.to_file) {
    return Status::Ok();
  }
  if (options.file_path.empty()) {
    return Status(Error::FromWin32(ERROR_INVALID_PARAMETER, L"Logger::Initialize: empty file path"));
  }
  file_path_ = win32::ExpandEnvironment(options.file_path);
  const size_t slash = file_path_.find_last_of(L"\\/");
  if (slash != std::wstring::npos) {
    const Status dir_status = win32::EnsureDirectoryExists(file_path_.substr(0, slash));
    if (!dir_status.ok()) {
      file_path_.clear();
      return dir_status;
    }
  }
  // Keep simultaneous wallpaper hosts and read-only diagnostics independent.
  // Append-only handles issue one WriteFile per complete UTF-8 record.
  file_.reset(::CreateFileW(file_path_.c_str(),
                            options.truncate_file ? GENERIC_WRITE : FILE_APPEND_DATA,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            options.truncate_file ? CREATE_ALWAYS : OPEN_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!file_) {
    const DWORD last_error = ::GetLastError();
    file_path_.clear();
    return Status(Error::FromWin32(last_error, L"Logger::Initialize: CreateFileW"));
  }
  return Status::Ok();
}

void Logger::Shutdown() {
  std::lock_guard<std::mutex> lock(mutex_);
  file_.reset();
  file_path_.clear();
}

bool Logger::enabled(LogLevel level) const noexcept {
  return level_ != LogLevel::Off && level >= level_ && level != LogLevel::Off;
}

void Logger::Write(LogLevel level, std::wstring_view message) {
  if (!enabled(level)) {
    return;
  }
  const std::wstring line = BuildLine(level, message);
  std::lock_guard<std::mutex> lock(mutex_);
  if (to_debugger_) {
    std::wstring debug_line = line;
    debug_line.push_back(L'\n');
    ::OutputDebugStringW(debug_line.c_str());
  }
  if (file_) {
    std::string utf8 = win32::WideToUtf8(line);
    if (!utf8.empty()) {
      utf8 += "\r\n";
      DWORD written = 0;
      (void)::WriteFile(file_.get(), utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }
  }
}

void LogMessage(LogLevel level, std::wstring_view message) {
  Logger::Instance().Write(level, message);
}

void LogError(const Error& error) { LogMessage(LogLevel::Error, error.ToString()); }

void LogStatus(const Status& status) {
  if (!status.ok()) {
    LogError(status.error());
  }
}

}  // namespace wlp
