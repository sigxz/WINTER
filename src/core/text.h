#pragma once
// UTF-8 <-> UTF-16 conversion and small formatting helpers.
//
// Wide strings are the internal path type; UTF-8 narrow strings are used for
// JSON, HTTP bodies and child process output.
#include <string>

namespace winter::text {

std::wstring Widen(const std::string& utf8);
std::string Narrow(const std::wstring& wide);

std::wstring Format(const wchar_t* fmt, ...);
std::string FormatA(const char* fmt, ...);

// Lowercases ASCII in place (JSON keys, edition names, title filters).
std::string Lower(std::string s);

std::wstring Trim(std::wstring s);
bool StartsWith(const std::string& hay, const char* needle);

// "12.4 MB" / "1.06 GB" — base 1024, one decimal from MB up.
std::wstring HumanBytes(long long bytes);

// Case-insensitive compare for ASCII identifiers such as editions.
bool IEquals(const std::string& a, const std::string& b);

// Lowercase hex, no separators.
std::string Hex(const unsigned char* data, size_t len);

}  // namespace winter::text
