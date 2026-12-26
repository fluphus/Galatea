#include "common/ini_document.h"

#include <windows.h>

#include <filesystem>
#include <fstream>

#include "common/win32_raii.h"

namespace wlp {

std::wstring LowerAscii(std::wstring_view text) {
  std::wstring result(text);
  for (wchar_t& ch : result) {
    if (ch >= L'A' && ch <= L'Z') {
      ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
  }
  return result;
}

std::wstring TrimIni(std::wstring_view text) {
  const size_t begin = text.find_first_not_of(L" \t\r\n");
  if (begin == std::wstring_view::npos) return {};
  const size_t end = text.find_last_not_of(L" \t\r\n");
  return std::wstring(text.substr(begin, end - begin + 1));
}

std::wstring DecodeTextAutoEncoding(std::string_view bytes) {
  size_t offset = 0;
  if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
      static_cast<unsigned char>(bytes[1]) == 0xBB &&
      static_cast<unsigned char>(bytes[2]) == 0xBF) {
    offset = 3;
  }
  if (offset >= bytes.size()) return {};
  const int length = static_cast<int>(bytes.size() - offset);
  const char* data = bytes.data() + offset;
  int wide_length = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, length, nullptr, 0);
  if (wide_length > 0) {
    std::wstring result(static_cast<size_t>(wide_length), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, data, length, result.data(), wide_length);
    return result;
  }
  // Legacy ANSI code page fallback for files written by older Win32 INI APIs.
  wide_length = ::MultiByteToWideChar(CP_ACP, 0, data, length, nullptr, 0);
  if (wide_length <= 0) return {};
  std::wstring result(static_cast<size_t>(wide_length), L'\0');
  ::MultiByteToWideChar(CP_ACP, 0, data, length, result.data(), wide_length);
  return result;
}

bool ReadTextFileLimited(const std::wstring& path, std::wstring* out, size_t max_bytes) {
  if (out == nullptr || path.empty()) return false;
  out->clear();
  win32::UniqueHandle file(::CreateFileW(path.c_str(), GENERIC_READ,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                         nullptr, OPEN_EXISTING,
                                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                                         nullptr));
  if (!file.valid()) return false;
  LARGE_INTEGER size{};
  if (::GetFileSizeEx(file.get(), &size) &&
      (size.QuadPart < 0 || static_cast<uint64_t>(size.QuadPart) > max_bytes)) {
    return false;
  }
  std::string bytes;
  if (size.QuadPart > 0) bytes.reserve(static_cast<size_t>(size.QuadPart));
  char buffer[8192];
  for (;;) {
    DWORD read = 0;
    if (::ReadFile(file.get(), buffer, sizeof(buffer), &read, nullptr) == FALSE) return false;
    if (read == 0) break;
    if (bytes.size() + read > max_bytes) return false;
    bytes.append(buffer, read);
  }
  *out = DecodeTextAutoEncoding(bytes);
  return true;
}

bool ParseIniText(std::wstring_view text, std::vector<IniSection>* sections) {
  if (sections == nullptr) return false;
  sections->clear();
  if (!text.empty() && text.front() == L'\xFEFF') text.remove_prefix(1);
  IniSection* current = nullptr;
  size_t start = 0;
  while (start <= text.size()) {
    size_t end = text.find(L'\n', start);
    const bool last = (end == std::wstring_view::npos);
    if (last) end = text.size();
    std::wstring line = TrimIni(text.substr(start, end - start));
    start = last ? text.size() + 1 : end + 1;
    if (line.empty() || line[0] == L';' || line[0] == L'#') continue;
    if (line.front() == L'[') {
      const size_t close = line.find(L']');
      if (close == std::wstring::npos) continue;
      IniSection section;
      section.name = TrimIni(line.substr(1, close - 1));
      sections->push_back(std::move(section));
      current = &sections->back();
      continue;
    }
    const size_t equals = line.find(L'=');
    if (equals == std::wstring::npos) continue;
    if (current == nullptr) {
      sections->push_back(IniSection{});
      current = &sections->back();
    }
    IniKeyValue entry;
    entry.key = TrimIni(line.substr(0, equals));
    entry.value = TrimIni(line.substr(equals + 1));
    current->values.push_back(std::move(entry));
  }
  return true;
}

bool LoadIniDocument(const std::wstring& path, std::vector<IniSection>* sections,
                     size_t max_bytes) {
  if (sections == nullptr) return false;
  sections->clear();
  std::wstring text;
  if (!ReadTextFileLimited(path, &text, max_bytes)) return false;
  return ParseIniText(text, sections);
}

bool LoadIniForUpdate(const std::wstring& path, std::vector<IniSection>* sections) {
  if (!sections || path.empty()) return false;
  if (LoadIniDocument(path, sections)) return true;
  std::error_code error;
  return !std::filesystem::exists(path, error) && !error;
}

IniSection* FindIniSection(std::vector<IniSection>* sections, std::wstring_view name) {
  if (sections == nullptr) return nullptr;
  const std::wstring wanted = LowerAscii(name);
  for (IniSection& section : *sections) {
    if (LowerAscii(section.name) == wanted) return &section;
  }
  return nullptr;
}

const IniSection* FindIniSection(const std::vector<IniSection>& sections, std::wstring_view name) {
  const std::wstring wanted = LowerAscii(name);
  for (const IniSection& section : sections) {
    if (LowerAscii(section.name) == wanted) return &section;
  }
  return nullptr;
}

std::wstring IniGetValue(const std::vector<IniSection>& sections, std::wstring_view section_name,
                         std::wstring_view key, std::wstring_view fallback) {
  const std::wstring wanted_section = LowerAscii(section_name);
  const std::wstring wanted_key = LowerAscii(key);
  for (const IniSection& section : sections) {
    if (LowerAscii(section.name) != wanted_section) continue;
    for (const IniKeyValue& entry : section.values) {
      if (LowerAscii(entry.key) == wanted_key) return entry.value;
    }
  }
  return std::wstring(fallback);
}

std::vector<std::wstring> IniGetAllValues(const std::vector<IniSection>& sections,
                                          std::wstring_view section_name, std::wstring_view key) {
  std::vector<std::wstring> values;
  const std::wstring wanted_section = LowerAscii(section_name);
  const std::wstring wanted_key = LowerAscii(key);
  for (const IniSection& section : sections) {
    if (LowerAscii(section.name) != wanted_section) continue;
    for (const IniKeyValue& entry : section.values) {
      if (LowerAscii(entry.key) == wanted_key) values.push_back(entry.value);
    }
  }
  return values;
}

void SetIniValue(std::vector<IniSection>& sections, std::wstring_view section_name,
                 std::wstring_view key, std::wstring_view value) {
  IniSection* target = FindIniSection(&sections, section_name);
  if (target == nullptr) {
    IniSection created;
    created.name = std::wstring(section_name);
    sections.push_back(std::move(created));
    target = &sections.back();
  }
  const std::wstring wanted_key = LowerAscii(key);
  for (IniKeyValue& entry : target->values) {
    if (LowerAscii(entry.key) == wanted_key) {
      entry.value = std::wstring(value);
      return;
    }
  }
  target->values.push_back(IniKeyValue{std::wstring(key), std::wstring(value)});
}

bool SaveIniDocument(const std::wstring& path, const std::vector<IniSection>& sections) {
  if (path.empty()) return false;
  std::wstring text;
  for (const IniSection& section : sections) {
    if (!section.name.empty()) {
      text += L"[" + section.name + L"]\r\n";
    }
    for (const IniKeyValue& entry : section.values) {
      text += entry.key + L"=" + entry.value + L"\r\n";
    }
    text += L"\r\n";
  }
  const int utf8_length = text.empty()
                              ? 0
                              : ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                                                      static_cast<int>(text.size()), nullptr, 0,
                                                      nullptr, nullptr);
  if (!text.empty() && utf8_length <= 0) return false;
  std::string bytes;
  const char bom[3] = {static_cast<char>(0xEF), static_cast<char>(0xBB), static_cast<char>(0xBF)};
  if (static_cast<size_t>(utf8_length) + sizeof(bom) > kMaxIniBytes) return false;
  bytes.append(bom, 3);
  if (utf8_length > 0) {
    bytes.resize(3 + static_cast<size_t>(utf8_length));
    ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), bytes.data() + 3,
                          utf8_length, nullptr, nullptr);
  }
  std::error_code dir_error;
  const std::filesystem::path target_path(path);
  if (target_path.has_parent_path()) {
    std::filesystem::create_directories(target_path.parent_path(), dir_error);
  }
  const std::wstring temp = path + L"." + std::to_wstring(::GetCurrentProcessId()) + L".tmp";
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    if (!out) {
      ::DeleteFileW(temp.c_str());
      return false;
    }
  }
  // A reader can briefly deny deletion during atomic replacement. Retry only
  // the completed temporary file, never truncate the destination. The five
  // possible waits total 62 ms even if permissions permanently deny a rename.
  for (DWORD delay = 2;; delay *= 2) {
    if (::MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
      return true;
    const DWORD error = ::GetLastError();
    if (delay > 32 || (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION &&
                       error != ERROR_ACCESS_DENIED)) {
      ::DeleteFileW(temp.c_str());
      ::SetLastError(error);
      return false;
    }
    ::Sleep(delay);
  }
}

std::wstring ReadIni(const std::wstring& path, std::wstring_view section, std::wstring_view key,
                     std::wstring_view fallback) {
  std::vector<IniSection> sections;
  if (!LoadIniDocument(path, &sections)) {
    return std::wstring(fallback);
  }
  return IniGetValue(sections, section, key, fallback);
}

bool WriteIni(const std::wstring& path, std::wstring_view section, std::wstring_view key,
              std::wstring_view value) {
  std::vector<IniSection> sections;
  if (!LoadIniForUpdate(path, &sections)) return false;
  SetIniValue(sections, section, key, value);
  return SaveIniDocument(path, sections);
}

}  // namespace wlp
