// Error / Status / Result types shared by every module.
//
// Conventions:
//   * Error carries an HRESULT (S_OK means "no error"), a short ASCII context
//     string ("SetParent(Progman)") and a human readable message.
//   * Status models a fallible void operation.
//   * Result<T> models a fallible value-producing operation.
//   * No exceptions are thrown across module boundaries.
#pragma once

#include <windows.h>

#include <optional>
#include <string>
#include <type_traits>
#include <utility>

namespace wlp {

class Error {
 public:
  Error() noexcept = default;
  Error(HRESULT code, std::wstring context, std::wstring message);

  [[nodiscard]] static Error FromHresult(HRESULT hr, std::wstring context);
  [[nodiscard]] static Error FromWin32(DWORD win32_code, std::wstring context);
  [[nodiscard]] static Error FromLastError(std::wstring context);

  [[nodiscard]] bool ok() const noexcept { return SUCCEEDED(code_); }
  [[nodiscard]] HRESULT code() const noexcept { return code_; }
  [[nodiscard]] const std::wstring& context() const noexcept { return context_; }
  [[nodiscard]] const std::wstring& message() const noexcept { return message_; }

  [[nodiscard]] std::wstring ToString() const;
  [[nodiscard]] std::string ToUtf8() const;

 private:
  HRESULT code_ = S_OK;
  std::wstring context_;
  std::wstring message_;
};

class Status {
 public:
  Status() noexcept = default;
  explicit Status(Error error) noexcept : error_(std::move(error)) {}

  [[nodiscard]] static Status Ok() noexcept { return Status{}; }

  [[nodiscard]] bool ok() const noexcept { return error_.ok(); }
  explicit operator bool() const noexcept { return ok(); }
  [[nodiscard]] const Error& error() const noexcept { return error_; }

 private:
  Error error_{};
};

template <typename T>
class Result {
 public:
  Result(T value) : value_(std::move(value)) {}
  Result(Error error) noexcept : error_(std::move(error)) {}

  [[nodiscard]] bool ok() const noexcept { return value_.has_value(); }
  explicit operator bool() const noexcept { return ok(); }

  [[nodiscard]] T& value() & { return value_.value(); }
  [[nodiscard]] const T& value() const& { return value_.value(); }
  [[nodiscard]] T&& value() && { return std::move(value_.value()); }

  [[nodiscard]] const Error& error() const& noexcept { return error_; }
  [[nodiscard]] Error&& error() && noexcept { return std::move(error_); }

 private:
  std::optional<T> value_;
  Error error_{};
};

}  // namespace wlp
