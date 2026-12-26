#include "common/error.h"

#include <utility>

#include "common/win32_util.h"

namespace wlp {

Error::Error(HRESULT code, std::wstring context, std::wstring message)
    : code_(code), context_(std::move(context)), message_(std::move(message)) {}

Error Error::FromHresult(HRESULT hr, std::wstring context) {
  return Error(hr, std::move(context), win32::FormatHresult(hr));
}

Error Error::FromWin32(DWORD win32_code, std::wstring context) {
  return Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(win32_code)), std::move(context),
               win32::FormatWin32Message(win32_code));
}

Error Error::FromLastError(std::wstring context) {
  return FromWin32(::GetLastError(), std::move(context));
}

std::wstring Error::ToString() const {
  std::wstring result;
  result.reserve(context_.size() + message_.size() + 32);
  if (!context_.empty()) {
    result.append(context_);
    result.append(L": ");
  }
  result.append(win32::HresultToHex(code_));
  if (!message_.empty()) {
    result.append(L" ");
    result.append(message_);
  }
  return result;
}

std::string Error::ToUtf8() const { return win32::WideToUtf8(ToString()); }

}  // namespace wlp
