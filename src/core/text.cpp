#include "core/text.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cwchar>

namespace winter::text {

std::wstring Widen(const std::string& utf8) {
    if (utf8.empty()) return std::wstring();
    int need = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), nullptr, 0);
    if (need <= 0) return std::wstring();
    std::wstring out((size_t)need, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), &out[0], need);
    return out;
}

std::string Narrow(const std::wstring& wide) {
    if (wide.empty()) return std::string();
    int need = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), (int)wide.size(), nullptr, 0, nullptr, nullptr);
    if (need <= 0) return std::string();
    std::string out((size_t)need, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), (int)wide.size(), &out[0], need, nullptr, nullptr);
    return out;
}

std::wstring Format(const wchar_t* fmt, ...) {
    wchar_t buf[2048];
    va_list args;
    va_start(args, fmt);
    const int n = _vsnwprintf_s(buf, _TRUNCATE, fmt, args);
    va_end(args);
    if (n < 0) return std::wstring();
    return std::wstring(buf, (size_t)n);
}

std::string FormatA(const char* fmt, ...) {
    char buf[2048];
    va_list args;
    va_start(args, fmt);
    const int n = _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, args);
    va_end(args);
    if (n < 0) return std::string();
    return std::string(buf, (size_t)n);
}

std::string Lower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    return s;
}

std::wstring Trim(std::wstring s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == L' ' || s[b] == L'\t' || s[b] == L'\r' || s[b] == L'\n')) ++b;
    while (e > b && (s[e - 1] == L' ' || s[e - 1] == L'\t' || s[e - 1] == L'\r' || s[e - 1] == L'\n')) --e;
    return s.substr(b, e - b);
}

bool StartsWith(const std::string& hay, const char* needle) {
    const size_t n = strlen(needle);
    return hay.size() >= n && hay.compare(0, n, needle) == 0;
}

std::wstring HumanBytes(long long bytes) {
    if (bytes < 0) return L"?";
    const double b = (double)bytes;
    if (bytes < 1024) return Format(L"%lld B", bytes);
    if (bytes < 1024LL * 1024) return Format(L"%.1f KB", b / 1024.0);
    if (bytes < 1024LL * 1024 * 1024) return Format(L"%.1f MB", b / (1024.0 * 1024.0));
    if (bytes < 1024LL * 1024 * 1024 * 1024) return Format(L"%.2f GB", b / (1024.0 * 1024.0 * 1024.0));
    return Format(L"%.2f TB", b / (1024.0 * 1024.0 * 1024.0 * 1024.0));
}

bool IEquals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

std::string Hex(const unsigned char* data, size_t len) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(digits[data[i] >> 4]);
        out.push_back(digits[data[i] & 0x0F]);
    }
    return out;
}

}  // namespace winter::text
