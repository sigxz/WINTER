#include "core/paths.h"

#include <windows.h>

namespace winter::paths {
namespace {

std::wstring g_exe, g_exeDir, g_root;
std::wstring g_iso, g_uup, g_output, g_tools, g_logs, g_mount;
bool g_ready = false;

std::wstring TrimTrailingSlash(std::wstring p) {
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    return p;
}

bool Exists(const std::wstring& p) {
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// The private workspace lives under %LOCALAPPDATA% so the tree never clutters
// the folder the user launched WINTER from: they see finished images only.
// Local app data is used rather than %TEMP% because a temp sweep would throw
// away gigabytes of already verified packages between runs.
std::wstring LocalAppData() {
    wchar_t buf[MAX_PATH * 4] = {0};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf,
                                            (DWORD)(sizeof(buf) / sizeof(buf[0])));
    if (n > 0 && n < sizeof(buf) / sizeof(buf[0])) return TrimTrailingSlash(buf);

    wchar_t profile[MAX_PATH * 4] = {0};
    if (GetEnvironmentVariableW(L"USERPROFILE", profile,
                                (DWORD)(sizeof(profile) / sizeof(profile[0]))) > 0) {
        return Join(TrimTrailingSlash(profile), L"AppData\\Local");
    }
    return std::wstring();
}

}  // namespace

std::wstring Join(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (a.back() == L'\\' || a.back() == L'/') return a + b;
    return a + L"\\" + b;
}

void Init() {
    if (g_ready) return;

    wchar_t exe[MAX_PATH * 4] = {0};
    GetModuleFileNameW(nullptr, exe, (DWORD)(sizeof(exe) / sizeof(exe[0])));
    g_exe = exe;

    std::wstring dir = g_exe;
    const size_t slash = dir.find_last_of(L"\\/");
    dir = (slash == std::wstring::npos) ? L"." : dir.substr(0, slash);
    g_exeDir = TrimTrailingSlash(dir);

    // Images go where the user can see them, right beside WINTER.exe.
    // Everything else is machinery and stays out of sight in the workspace.
    g_root = Join(LocalAppData(), L"WINTER");
    g_root = TrimTrailingSlash(g_root);

    g_iso = Ensure(g_exeDir);
    g_uup = EnsureRel(L"uup");
    g_output = EnsureRel(L"output");
    g_tools = EnsureRel(L"tools");
    g_logs = EnsureRel(L"logs");
    g_mount = EnsureRel(L"mount");

    g_ready = true;
}

const std::wstring& ExePath() { return g_exe; }
const std::wstring& ExeDir() { return g_exeDir; }
const std::wstring& Root() { return g_root; }

std::wstring Rel(const std::wstring& relative) { return Join(g_root, relative); }

const std::wstring& Iso() { return g_iso; }
const std::wstring& Uup() { return g_uup; }
const std::wstring& Output() { return g_output; }
const std::wstring& Tools() { return g_tools; }
const std::wstring& Logs() { return g_logs; }
const std::wstring& Mount() { return g_mount; }

std::wstring Ensure(const std::wstring& absolute) {
    if (absolute.empty()) return absolute;
    if (!Exists(absolute)) {
        // CreateDirectoryW only makes the last component; walk the parents.
        for (size_t i = 3; i < absolute.size(); ++i) {
            if (absolute[i] == L'\\' || absolute[i] == L'/') {
                const std::wstring part = absolute.substr(0, i);
                if (!Exists(part)) CreateDirectoryW(part.c_str(), nullptr);
            }
        }
        CreateDirectoryW(absolute.c_str(), nullptr);
    }
    return absolute;
}

std::wstring EnsureRel(const std::wstring& relative) { return Ensure(Rel(relative)); }

}  // namespace winter::paths
