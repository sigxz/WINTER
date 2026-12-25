#include "core/fs.h"

#include <windows.h>
#include <shellapi.h>

#include <algorithm>

#include "core/text.h"

namespace winter::fs {
namespace {

std::wstring BaseName(const std::wstring& p) {
    const size_t s = p.find_last_of(L"\\/");
    return (s == std::wstring::npos) ? p : p.substr(s + 1);
}

bool EnsureParent(const std::wstring& path) {
    const size_t s = path.find_last_of(L"\\/");
    if (s == std::wstring::npos) return true;
    const std::wstring dir = path.substr(0, s);
    if (DirExists(dir)) return true;
    for (size_t i = 3; i < dir.size(); ++i) {
        if (dir[i] == L'\\' || dir[i] == L'/') {
            const std::wstring part = dir.substr(0, i);
            if (!DirExists(part)) CreateDirectoryW(part.c_str(), nullptr);
        }
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return DirExists(dir);
}

bool WriteRaw(const std::wstring& path, const void* data, size_t len) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const char* p = static_cast<const char*>(data);
    size_t left = len;
    bool ok = true;
    while (left > 0) {
        const DWORD chunk = (DWORD)std::min<size_t>(left, 1u << 20);
        DWORD written = 0;
        if (!WriteFile(h, p, chunk, &written, nullptr) || written == 0) {
            ok = false;
            break;
        }
        p += written;
        left -= written;
    }
    CloseHandle(h);
    return ok;
}

}  // namespace

bool FileExists(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool DirExists(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool IsReparsePoint(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

long long Size(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA info;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) return -1;
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return -1;
    return ((long long)info.nFileSizeHigh << 32) | info.nFileSizeLow;
}

bool ReadAll(const std::wstring& path, std::string& out) {
    out.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER size;
    if (!GetFileSizeEx(h, &size)) {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)size.QuadPart);
    size_t left = out.size(), at = 0;
    while (left > 0) {
        const DWORD chunk = (DWORD)std::min<size_t>(left, 1u << 20);
        DWORD got = 0;
        if (!ReadFile(h, &out[at], chunk, &got, nullptr) || got == 0) break;
        at += got;
        left -= got;
    }
    CloseHandle(h);
    out.resize(at);
    return true;
}

bool ReadAll(const std::wstring& path, std::wstring& out) {
    std::string raw;
    if (!ReadAll(path, raw)) return false;
    out = text::Widen(raw);
    return true;
}

bool WriteAtomic(const std::wstring& path, const std::string& data) {
    if (!EnsureParent(path)) return false;
    const std::wstring tmp = path + L".tmp";
    if (!WriteRaw(tmp, data.data(), data.size())) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (!MoveOverwrite(tmp, path)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

bool WriteAtomic(const std::wstring& path, const std::wstring& data) {
    return WriteAtomic(path, text::Narrow(data));
}

bool RemoveFile(const std::wstring& path) {
    if (!FileExists(path)) return true;
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (DeleteFileW(path.c_str())) return true;
    return false;
}

bool RemoveTree(const std::wstring& path) {
    if (!DirExists(path)) return !FileExists(path);
    // Clear read-only attributes, which block deletion of some tool archives.
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((path + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            SetFileAttributesW((path + L"\\" + name).c_str(), FILE_ATTRIBUTE_NORMAL);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    SHFILEOPSTRUCTW op = {};
    std::wstring from = path;
    from.push_back(L'\0');
    from.push_back(L'\0');
    op.wFunc = FO_DELETE;
    op.pFrom = from.c_str();
    op.fFlags = FOF_NO_UI | FOF_NOCONFIRMATION | FOF_SILENT;
    return SHFileOperationW(&op) == 0 && !DirExists(path);
}

bool MoveOverwrite(const std::wstring& from, const std::wstring& to) {
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    // Cross-volume or locked: fall back to copy + delete.
    if (CopyFileW(from.c_str(), to.c_str(), FALSE)) {
        DeleteFileW(from.c_str());
        return true;
    }
    return false;
}

bool Rename(const std::wstring& from, const std::wstring& to) {
    if (FileExists(to)) RemoveFile(to);
    return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH) != 0;
}

bool CopyTree(const std::wstring& from, const std::wstring& to) {
    if (!DirExists(from)) return false;
    if (!DirExists(to) && !CreateDirectoryW(to.c_str(), nullptr) && !DirExists(to)) return false;

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((from + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    do {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        const std::wstring src = from + L"\\" + name;
        const std::wstring dst = to + L"\\" + name;

        // Never follow a link: a junction inside the source would otherwise
        // pull an unrelated tree into the copy.
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!CopyTree(src, dst)) ok = false;
        } else if (!CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
            ok = false;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

bool CopyFileWithProgress(const std::wstring& from, const std::wstring& to,
                          void (*progress)(long long, long long, void*), void* ctx) {
    HANDLE src = CreateFileW(from.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (src == INVALID_HANDLE_VALUE) return false;
    if (!EnsureParent(to)) {
        CloseHandle(src);
        return false;
    }
    HANDLE dst = CreateFileW(to.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (dst == INVALID_HANDLE_VALUE) {
        CloseHandle(src);
        return false;
    }

    LARGE_INTEGER total;
    GetFileSizeEx(src, &total);

    std::vector<char> buf(8u << 20);
    long long done = 0;
    bool ok = true;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(src, buf.data(), (DWORD)buf.size(), &got, nullptr)) {
            ok = false;
            break;
        }
        if (got == 0) break;
        DWORD put = 0;
        if (!WriteFile(dst, buf.data(), got, &put, nullptr) || put != got) {
            ok = false;
            break;
        }
        done += put;
        if (progress) progress(done, total.QuadPart, ctx);
    }

    CloseHandle(dst);
    CloseHandle(src);
    if (!ok) DeleteFileW(to.c_str());
    return ok;
}

std::vector<std::wstring> ListFiles(const std::wstring& dir) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        out.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

std::vector<std::wstring> ListDirs(const std::wstring& dir) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        out.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

std::vector<std::wstring> FindRecursive(const std::wstring& dir, const std::wstring& pattern) {
    std::vector<std::wstring> out;
    if (!DirExists(dir)) return out;

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            out.push_back(dir + L"\\" + fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    for (const std::wstring& sub : ListDirs(dir)) {
        const std::vector<std::wstring> deeper = FindRecursive(dir + L"\\" + sub, pattern);
        out.insert(out.end(), deeper.begin(), deeper.end());
    }
    return out;
}

long long FreeSpace(const std::wstring& path) {
    ULARGE_INTEGER freeBytes;
    if (!GetDiskFreeSpaceExW(path.c_str(), &freeBytes, nullptr, nullptr)) return -1;
    return (long long)freeBytes.QuadPart;
}

std::wstring LastErrorText(unsigned long code) {
    wchar_t* msg = nullptr;
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                       FORMAT_MESSAGE_IGNORE_INSERTS,
                                   nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                                   (LPWSTR)&msg, 0, nullptr);
    std::wstring text = (n && msg) ? text::Trim(msg) : L"(no description)";
    if (msg) LocalFree(msg);
    return text::Format(L"0x%08X: %s", code, text.c_str());
}

}  // namespace winter::fs
