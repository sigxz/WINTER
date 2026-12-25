#include "core/log.h"

#include <windows.h>

#include <mutex>

#include "core/paths.h"
#include "core/text.h"

namespace winter::log {
namespace {

std::mutex g_lock;
std::wstring g_file;
bool g_ready = false;

std::wstring Today() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    return text::Format(L"%04u%02u%02u", st.wYear, st.wMonth, st.wDay);
}

std::wstring Now() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    return text::Format(L"%02u:%02u:%02u.%03u", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
}

void Write(Level level, const std::wstring& body) {
    if (!g_ready) Init();

    const wchar_t* tag = L"INFO ";
    switch (level) {
        case Level::Step: tag = L"STEP "; break;
        case Level::Warn: tag = L"WARN "; break;
        case Level::Error: tag = L"ERROR"; break;
        default: break;
    }

    const std::wstring line = text::Format(L"%s [%s] %s\r\n", Now().c_str(), tag, body.c_str());

    std::lock_guard<std::mutex> guard(g_lock);
    HANDLE h = CreateFileW(g_file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    const std::string utf8 = text::Narrow(line);
    DWORD written = 0;
    WriteFile(h, utf8.data(), (DWORD)utf8.size(), &written, nullptr);
    FlushFileBuffers(h);
    CloseHandle(h);
}

}  // namespace

void Init() {
    paths::Init();
    const std::wstring dir = paths::Logs();
    paths::Ensure(dir);
    g_file = dir + L"\\winter-" + Today() + L".log";
    g_ready = true;

    // The header marks a new process run inside the same day file.
    Write(Level::Info, text::Format(L"--- WINTER start  exe=%s  workspace=%s", paths::ExePath().c_str(),
                                    paths::Root().c_str()));
}

void Step(const std::wstring& name, int code, const std::wstring& note) {
    std::wstring body = text::Format(L"%s  exit=%d", name.c_str(), code);
    if (!note.empty()) body += L"  " + note;
    Write(code == 0 ? Level::Step : Level::Error, body);
}

void Info(const std::wstring& message) { Write(Level::Info, message); }
void Warn(const std::wstring& message) { Write(Level::Warn, message); }
void Error(const std::wstring& message) { Write(Level::Error, message); }

const std::wstring& CurrentFile() { return g_file; }

}  // namespace winter::log
