#include "core/payload.h"

#include <windows.h>

#include <vector>

#include "core/fs.h"
#include "core/paths.h"

namespace winter::payload {
namespace {

struct Descriptor {
    int resourceId;
    int expectedSize;
    const wchar_t* fileName;
};

// Sizes are the byte counts of the payloads as they were embedded. They are
// used as a cheap integrity check against a truncated on-disk copy; an rc build
// that changed a payload without updating this table simply rewrites the file.
Descriptor Describe(Id id) {
    switch (id) {
        case Id::Aria2c: return {1, 6006798, L"aria2c.exe"};
        case Id::SevenZipr: return {2, 584704, L"7zr.exe"};
        case Id::Converter7z: return {3, 1686886, L"uup-converter-wimlib.7z"};
    }
    return {0, 0, L""};
}

const void* Resource(int id, DWORD& size) {
    const HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(id), (LPCWSTR)RT_RCDATA);
    if (!res) return nullptr;
    const HGLOBAL loaded = LoadResource(nullptr, res);
    if (!loaded) return nullptr;
    size = SizeofResource(nullptr, res);
    return LockResource(loaded);
}

bool WriteBytes(const std::wstring& path, const void* data, DWORD size) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const char* p = static_cast<const char*>(data);
    DWORD left = size;
    bool ok = true;
    while (left > 0) {
        DWORD written = 0;
        const DWORD chunk = left > (1u << 20) ? (1u << 20) : left;
        if (!WriteFile(h, p, chunk, &written, nullptr) || written == 0) {
            ok = false;
            break;
        }
        p += written;
        left -= written;
    }
    CloseHandle(h);
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

}  // namespace

bool Materialise(Id id, const std::wstring& dest) {
    const Descriptor d = Describe(id);
    if (d.resourceId == 0) return false;

    // Already extracted and intact.
    if (fs::FileExists(dest) && fs::Size(dest) == (long long)d.expectedSize) return true;

    DWORD size = 0;
    const void* data = Resource(d.resourceId, size);
    if (!data || size == 0) return false;

    paths::Ensure(paths::Tools());
    return WriteBytes(dest, data, size) && fs::Size(dest) == (long long)size;
}

std::wstring Aria2cPath() { return paths::Join(paths::Tools(), L"aria2c.exe"); }
std::wstring SevenZipPath() { return paths::Join(paths::Tools(), L"7zr.exe"); }
std::wstring ConverterArchivePath() {
    return paths::Join(paths::Tools(), L"uup-converter-wimlib.7z");
}

std::wstring Tool(Id id) {
    const std::wstring dest = (id == Id::Aria2c)        ? Aria2cPath()
                              : (id == Id::SevenZipr)   ? SevenZipPath()
                                                        : ConverterArchivePath();
    return Materialise(id, dest) ? dest : std::wstring();
}

}  // namespace winter::payload
