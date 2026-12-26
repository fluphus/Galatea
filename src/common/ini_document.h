// Shared UTF-8 / legacy-ANSI INI document model and bounded text reader.
//
// Single source of truth for ui-profiles.ini, ui-settings.ini, layout-*.ini,
// admin-request.ini, and host hotkey status files.
// Always writes UTF-8 with BOM via PID-scoped atomic file replacement; accepts
// both UTF-8 (with or without BOM) and legacy ANSI files on read, with a strict
// maximum file size cap (default 4 MiB).
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace wlp {

inline constexpr size_t kMaxIniBytes = 4u * 1024u * 1024u;

struct IniKeyValue {
  std::wstring key;
  std::wstring value;
};

struct IniSection {
  std::wstring name;
  std::vector<IniKeyValue> values;
};

[[nodiscard]] std::wstring LowerAscii(std::wstring_view text);
[[nodiscard]] std::wstring TrimIni(std::wstring_view text);
[[nodiscard]] std::wstring DecodeTextAutoEncoding(std::string_view bytes);

// Reads at most max_bytes from path and decodes as UTF-8 (BOM optional) or ACP.
// Returns false if the file cannot be opened or exceeds max_bytes.
[[nodiscard]] bool ReadTextFileLimited(const std::wstring& path, std::wstring* out,
                                       size_t max_bytes = kMaxIniBytes);

[[nodiscard]] bool ParseIniText(std::wstring_view text, std::vector<IniSection>* sections);
[[nodiscard]] bool LoadIniDocument(const std::wstring& path, std::vector<IniSection>* sections,
                                   size_t max_bytes = kMaxIniBytes);

// A missing file may be created. Never overwrite an existing unreadable document.
[[nodiscard]] bool LoadIniForUpdate(const std::wstring& path, std::vector<IniSection>* sections);

[[nodiscard]] IniSection* FindIniSection(std::vector<IniSection>* sections, std::wstring_view name);
[[nodiscard]] const IniSection* FindIniSection(const std::vector<IniSection>& sections,
                                               std::wstring_view name);

[[nodiscard]] std::wstring IniGetValue(const std::vector<IniSection>& sections,
                                       std::wstring_view section_name, std::wstring_view key,
                                       std::wstring_view fallback = {});

[[nodiscard]] std::vector<std::wstring> IniGetAllValues(const std::vector<IniSection>& sections,
                                                        std::wstring_view section_name,
                                                        std::wstring_view key);

void SetIniValue(std::vector<IniSection>& sections, std::wstring_view section_name,
                 std::wstring_view key, std::wstring_view value);

[[nodiscard]] bool SaveIniDocument(const std::wstring& path,
                                   const std::vector<IniSection>& sections);

[[nodiscard]] std::wstring ReadIni(const std::wstring& path, std::wstring_view section,
                                   std::wstring_view key, std::wstring_view fallback = {});

[[nodiscard]] bool WriteIni(const std::wstring& path, std::wstring_view section,
                            std::wstring_view key, std::wstring_view value);

}  // namespace wlp
