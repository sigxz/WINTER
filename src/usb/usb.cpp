#include "usb/usb.h"

#include <windows.h>
#include <winioctl.h>
#include <ntdddisk.h>
#include <ntddstor.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/fs.h"
#include "core/log.h"
#include "core/paths.h"
#include "core/proc.h"
#include "core/text.h"
#include "iso/iso_build.h"
#include "iso/uup_convert.h"

namespace winter::usb {
namespace {

// FAT32 refuses a single file above 4 GiB. The margin keeps the decision away
// from the exact boundary, where cluster overhead on a full stick still trips it.
const long long kFat32Limit = 4LL * 1024 * 1024 * 1024;
const long long kFat32Margin = 64LL * 1024 * 1024;
const long long kSwmPart = 3800LL * 1024 * 1024;

std::wstring PhysicalDrive(int number) {
    return L"\\\\.\\PhysicalDrive" + std::to_wstring(number);
}

std::wstring BusName(int type) {
    switch (type) {
        case BusTypeUsb:
            return L"USB";
        case BusTypeSata:
            return L"SATA";
        case BusTypeNvme:
            return L"NVMe";
        case BusTypeScsi:
            return L"SCSI";
        case BusTypeSd:
            return L"SD";
        case BusTypeMmc:
            return L"MMC";
        default:
            return L"Bus " + std::to_wstring(type);
    }
}

std::string TrimAscii(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\0' || s.back() == '\r')) s.pop_back();
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\0')) ++a;
    return s.substr(a);
}

// The physical disk holding the running Windows. Writing to it would destroy
// the machine this program runs on, so it is never a candidate.
int SystemDisk() {
    wchar_t windows[MAX_PATH] = L"";
    if (!GetWindowsDirectoryW(windows, MAX_PATH) || windows[0] == L'\0') return -1;

    const std::wstring root = std::wstring(1, windows[0]) + L":";
    HANDLE h = CreateFileW((L"\\\\.\\" + root).c_str(), 0,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return -1;

    STORAGE_DEVICE_NUMBER info{};
    DWORD returned = 0;
    const bool ok = DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &info,
                                    sizeof(info), &returned, nullptr) != 0;
    CloseHandle(h);
    return ok ? (int)info.DeviceNumber : -1;
}

// Model string lives at a byte offset inside the same response buffer rather
// than in the fixed struct.
std::wstring ModelOf(HANDLE disk) {
    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageDeviceProperty;
    query.QueryType = PropertyStandardQuery;

    std::vector<BYTE> buffer(sizeof(STORAGE_DEVICE_DESCRIPTOR) + 512, 0);
    DWORD returned = 0;
    if (!DeviceIoControl(disk, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), buffer.data(),
                         (DWORD)buffer.size(), &returned, nullptr)) {
        return std::wstring();
    }

    const auto* desc = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(buffer.data());
    if (desc->ProductIdOffset == 0 || desc->ProductIdOffset >= buffer.size()) return std::wstring();

    const char* raw = reinterpret_cast<const char*>(buffer.data() + desc->ProductIdOffset);
    const size_t room = buffer.size() - desc->ProductIdOffset;
    return text::Widen(TrimAscii(std::string(raw, strnlen(raw, room))));
}

// Reads one disk's model, size and bus without trusting it for anything else.
bool Describe(int number, std::wstring& model, long long& bytes, int& bus, bool& removable) {
    HANDLE h = CreateFileW(PhysicalDrive(number).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    GET_LENGTH_INFORMATION length{};
    DWORD returned = 0;
    const bool sized = DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0, &length,
                                       sizeof(length), &returned, nullptr) != 0;
    if (sized) bytes = length.Length.QuadPart;

    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageDeviceProperty;
    query.QueryType = PropertyStandardQuery;
    STORAGE_DEVICE_DESCRIPTOR descriptor{};
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &descriptor,
                        sizeof(descriptor), &returned, nullptr)) {
        bus = (int)descriptor.BusType;
        removable = descriptor.RemovableMedia != 0;
    }
    model = ModelOf(h);
    CloseHandle(h);
    return sized;
}

// Copies the tree, reporting bytes as they land. Folders are created first so
// an empty directory in the media still exists on the stick.
//
// One file at a time leaves a cheap USB 2.0 link mostly idle: the per-file
// latency of tens of thousands of small entries costs far more than their bytes
// do. Small files are therefore spread over a few workers, while the handful of
// large image files are written one after another, because interleaving big
// sequential writes on the same stick only adds seeking.
bool CopyTreeWithProgress(const std::wstring& from, const std::wstring& to,
                          const Progress& progress, std::string& error) {
    const std::vector<std::wstring> files = fs::FindRecursive(from, L"*");

    std::vector<std::wstring> dirs;
    std::vector<std::pair<std::wstring, std::wstring>> stack{{from, L""}};
    while (!stack.empty()) {
        const auto entry = stack.back();
        stack.pop_back();

        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((entry.first + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;

            const std::wstring childRel = entry.second.empty() ? name : entry.second + L"\\" + name;
            dirs.push_back(childRel);
            stack.push_back({entry.first + L"\\" + name, childRel});
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    for (const std::wstring& rel : dirs) {
        CreateDirectoryW((to + L"\\" + rel).c_str(), nullptr);
    }

    // Sizes are read once here rather than inside every worker: on a stick the
    // per-file metadata query is not free, and the total is needed anyway.
    std::vector<std::pair<long long, std::wstring>> sized;
    sized.reserve(files.size());
    long long total = 0;
    for (const std::wstring& file : files) {
        const long long size = fs::Size(file);
        if (size < 0) continue;
        sized.push_back({size, file});
        total += size;
    }
    // Largest first, so every big file is finished before the small-file phase
    // starts and never shares the stick with a hundred parallel writers.
    std::sort(sized.begin(), sized.end(),
              [](const std::pair<long long, std::wstring>& a,
                 const std::pair<long long, std::wstring>& b) { return a.first > b.first; });

    struct Shared {
        long long total = 0;
        std::atomic<long long> done{0};
        std::atomic<size_t> next{0};
        std::atomic<bool> failed{false};
        std::mutex errorLock;
        std::string errorRel;
        const Progress* progress = nullptr;
    } shared;
    shared.total = total;
    shared.progress = &progress;

    auto report = [&shared](long long value) {
        if (shared.progress->bytes) {
            shared.progress->bytes(value, shared.total, shared.progress->ctx);
        }
    };

    // A file is either written whole by a worker or, when it is large, streamed
    // by this thread so its progress still moves every few megabytes.
    const long long kBigFile = 32LL * 1024 * 1024;

    long long committed = 0;
    auto fail = [&shared](const std::wstring& rel) {
        std::lock_guard<std::mutex> guard(shared.errorLock);
        if (shared.errorRel.empty()) shared.errorRel = text::Narrow(rel);
        shared.failed.store(true);
    };

    size_t index = 0;

    // Phase one: the large files, one at a time, with live byte progress.
    for (; index < sized.size() && sized[index].first >= kBigFile; ++index) {
        if (shared.failed.load()) break;
        const std::wstring& file = sized[index].second;
        const std::wstring rel = file.substr(from.size() + 1);

        struct Live {
            Shared* shared;
            long long base;
        } live{&shared, committed};

        const bool ok = fs::CopyFileWithProgress(
            file, to + L"\\" + rel,
            [](long long done, long long, void* ctx) {
                auto* l = static_cast<Live*>(ctx);
                if (l->shared->progress->bytes) {
                    l->shared->progress->bytes(l->base + done, l->shared->total,
                                               l->shared->progress->ctx);
                }
            },
            &live);
        if (!ok) {
            fail(rel);
            break;
        }
        committed += sized[index].first;
        shared.done.store(committed);
        report(committed);
    }

    // Phase two: everything else, spread over a small pool. Four is enough to
    // hide the write latency of a cheap stick without turning the copy into a
    // seek storm on a 4 GB image that Phase one already handled.
    const size_t firstSmall = index;
    shared.next.store(firstSmall);

    if (!shared.failed.load() && firstSmall < sized.size()) {
        const int workerCount = 4;
        std::vector<std::thread> workers;
        workers.reserve((size_t)workerCount);

        for (int w = 0; w < workerCount; ++w) {
            workers.emplace_back([&sized, &from, &to, &shared]() {
                for (;;) {
                    if (shared.failed.load()) return;
                    const size_t i = shared.next.fetch_add(1);
                    if (i >= sized.size()) return;

                    const std::wstring& file = sized[i].second;
                    const std::wstring rel = file.substr(from.size() + 1);

                    if (!fs::CopyFileWithProgress(file, to + L"\\" + rel, nullptr, nullptr)) {
                        std::lock_guard<std::mutex> guard(shared.errorLock);
                        if (shared.errorRel.empty()) shared.errorRel = text::Narrow(rel);
                        shared.failed.store(true);
                        return;
                    }
                    shared.done.fetch_add(sized[i].first);
                }
            });
        }
        for (std::thread& worker : workers) worker.join();
    }

    if (shared.failed.load()) {
        std::lock_guard<std::mutex> guard(shared.errorLock);
        error = "could not write " +
                (shared.errorRel.empty() ? std::string("a staged file") : shared.errorRel);
        return false;
    }

    report(total);
    return true;
}

std::wstring Wimlib() {
    std::string error;
    const std::wstring root = uup::EnsureConverter(error);
    return root.empty() ? std::wstring()
                        : paths::Join(paths::Join(root, L"bin"), L"wimlib-imagex.exe");
}

// Runs a diskpart script. Its output is the only place a refused command says
// why, so it is kept for the error message.
bool RunDiskpart(const std::wstring& script, std::string& output) {
    paths::Ensure(paths::Output());
    const std::wstring file = paths::Join(paths::Output(), L"usb-diskpart.txt");
    if (!fs::WriteAtomic(file, script)) {
        output = "the diskpart script could not be written";
        return false;
    }

    const proc::Result result = proc::Run(L"diskpart.exe", {L"/s", file}, std::wstring(), true);
    fs::RemoveFile(file);
    output = result.stdoutText + result.stderrText;
    return result.exitCode == 0;
}

// Drive letter of the volume that sits on `disk`, or empty when the letter
// is not published yet. Every mounted letter is asked directly which disk it
// belongs to, which is the same check the erase used, so a letter on another
// device can never be mistaken for the new one.
std::wstring LetterForDisk(int disk) {
    const DWORD mask = GetLogicalDrives();
    for (wchar_t letter = L'D'; letter <= L'Z'; ++letter) {
        if ((mask & (1u << (letter - L'A'))) == 0) continue;

        const std::wstring root = std::wstring(1, letter) + L":";
        HANDLE h = CreateFileW((L"\\\\.\\" + root).c_str(), 0,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                               nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;

        STORAGE_DEVICE_NUMBER info{};
        DWORD returned = 0;
        const bool same = DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &info,
                                          sizeof(info), &returned, nullptr) != 0 &&
                          (int)info.DeviceNumber == disk;
        CloseHandle(h);
        if (same) return root;
    }
    return std::wstring();
}

// The disk's current partition table style. `diskpart clean` wipes the table
// but keeps the style, and `convert` refuses to run when the disk already has
// the requested style, so the write has to know this before scripting.
// 0 = unknown, 1 = MBR, 2 = GPT.
int PartitionStyleOf(int number) {
    HANDLE h = CreateFileW(PhysicalDrive(number).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;

    DWORD returned = 0;
    const DWORD size =
        (DWORD)(sizeof(DRIVE_LAYOUT_INFORMATION_EX) + (8 * sizeof(PARTITION_INFORMATION_EX)));
    std::vector<BYTE> buffer(size, 0);
    auto* info = reinterpret_cast<PDRIVE_LAYOUT_INFORMATION_EX>(buffer.data());
    const bool ok = DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, nullptr, 0, info, size,
                                    &returned, nullptr) != 0;
    CloseHandle(h);
    if (!ok) return 0;

    if (info->PartitionStyle == PARTITION_STYLE_GPT) return 2;
    if (info->PartitionStyle == PARTITION_STYLE_MBR) return 1;
    return 0;
}

// Removes every letter a volume of this disk still holds, so no stale drive is
// left pointing at half of the stick after the erase.
void DropLetters(int disk) {
    for (wchar_t letter = L'D'; letter <= L'Z'; ++letter) {
        const std::wstring root = std::wstring(1, letter) + L":";
        if (GetDriveTypeW((root + L"\\").c_str()) == DRIVE_NO_ROOT_DIR) continue;

        HANDLE h = CreateFileW((L"\\\\.\\" + root).c_str(), 0,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                               nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;

        STORAGE_DEVICE_NUMBER info{};
        DWORD returned = 0;
        const bool same = DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &info,
                                          sizeof(info), &returned, nullptr) != 0 &&
                          (int)info.DeviceNumber == disk;
        CloseHandle(h);
        if (same) DeleteVolumeMountPointW((root + L"\\").c_str());
    }
}

// One entry block of `7z l -slt`: a path, whether it is a folder, and its
// size. The block format is stable, unlike the column-aligned default table.
struct ListingEntry {
    std::string path;
    long long size = 0;
    bool folder = false;
};

std::string LowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    return s;
}

std::vector<ListingEntry> ParseListing(const std::string& text) {
    std::vector<ListingEntry> out;
    ListingEntry current;
    bool open = false;

    auto flush = [&]() {
        if (open && !current.path.empty()) out.push_back(current);
        current = ListingEntry();
        open = false;
    };

    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();

        std::string line = text.substr(start, end - start);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        const size_t lead = line.find_first_not_of(' ');
        if (lead != std::string::npos) line = line.substr(lead);

        if (line == "----------") {
            flush();
        } else {
            const size_t eq = line.find(" = ");
            if (eq != std::string::npos) {
                const std::string key = LowerAscii(line.substr(0, eq));
                const std::string value = line.substr(eq + 3);

                if (key == "path") {
                    // A new path closes whatever block was open: 7-Zip repeats
                    // the header block above the entries with a blank Path.
                    flush();
                    open = true;
                    current.path = value;
                } else if (key == "size") {
                    current.size = _strtoi64(value.c_str(), nullptr, 10);
                } else if (key == "folder") {
                    current.folder = value == "+";
                } else if (key == "attributes") {
                    // Directories are marked with D in the attribute string,
                    // which is the only folder signal some builds emit.
                    if (value.find('D') != std::string::npos) current.folder = true;
                }
            }
        }
        start = end + 1;
    }
    flush();
    return out;
}

// True when the entry path is this file, under either separator.
bool SamePath(const std::string& path, const char* wanted) {
    const std::string lower = LowerAscii(path);
    std::string a(wanted);
    std::replace(a.begin(), a.end(), '/', '\\');
    if (lower == a) return true;
    std::replace(a.begin(), a.end(), '\\', '/');
    return lower == a;
}

}  // namespace

std::wstring StagingDir() { return paths::Join(paths::Output(), L"usb-media"); }

bool ListDisks(std::vector<Disk>& out, std::string& error) {
    out.clear();
    const int system = SystemDisk();

    for (int number = 0; number < 32; ++number) {
        std::wstring model;
        long long bytes = 0;
        int bus = -1;
        bool removable = false;
        if (!Describe(number, model, bytes, bus, removable)) continue;
        if (bytes <= 0) continue;

        Disk disk;
        disk.number = number;
        disk.model = model.empty() ? L"unknown model" : model;
        disk.bytes = bytes;
        disk.bus = BusName(bus);
        disk.removable = removable;
        disk.system = number == system;

        // Unusable disks stay in the list with the reason: an empty list reads
        // as a bug, while "not a USB device" explains itself.
        if (disk.system) {
            disk.problem = L"holds the running Windows";
        } else if (disk.bus != L"USB") {
            disk.problem = L"not a USB device";
        } else if (bytes < kMinStick) {
            disk.problem = L"smaller than 8 GB";
        }

        out.push_back(disk);
    }

    if (out.empty()) {
        error = "no physical disks were found";
        return false;
    }
    return true;
}

Plan Inspect(const std::wstring& mediaRoot, const std::wstring& label) {
    Plan plan;
    plan.media = mediaRoot;
    plan.label = label;

    if (!fs::DirExists(mediaRoot)) {
        plan.error = "the media tree is gone";
        return plan;
    }
    if (!fs::FileExists(paths::Join(mediaRoot, L"bootmgr"))) {
        plan.error = "the media tree has no bootmgr, so it is not Windows setup media";
        return plan;
    }
    const std::wstring sources = paths::Join(mediaRoot, L"sources");
    if (!fs::FileExists(paths::Join(sources, L"boot.wim"))) {
        plan.error = "the media tree has no sources\\boot.wim";
        return plan;
    }

    // The install image decides the filesystem. A plain .wim is judged by its
    // size up front; an .esd is expanded by Prepare before its size is known,
    // so the plan is re-decided there once the expanded image exists.
    const std::wstring wim = paths::Join(sources, L"install.wim");
    const std::wstring esd = paths::Join(sources, L"install.esd");
    const std::wstring swm = paths::Join(sources, L"install.swm");

    if (fs::FileExists(esd)) {
        plan.installBytes = fs::Size(esd);
        plan.layout = Layout::Mbr;
    } else if (fs::FileExists(swm)) {
        plan.installBytes = fs::Size(swm);
        plan.layout = Layout::Mbr;
    } else if (fs::FileExists(wim)) {
        plan.installBytes = fs::Size(wim);
        // Both boot modes use FAT32, so only the file limit decides.
        plan.needsSplit = plan.installBytes + kFat32Margin > kFat32Limit;
        plan.layout = Layout::Mbr;
    } else {
        plan.error = "the media tree has no install.wim, install.esd or install.swm";
        return plan;
    }

    long long total = 0;
    for (const std::wstring& file : fs::FindRecursive(mediaRoot, L"*")) total += fs::Size(file);
    plan.need = total + (64LL * 1024 * 1024);

    plan.ok = true;
    return plan;
}

Plan InspectIso(const std::wstring& mediaIso, const std::wstring& label) {
    Plan plan;
    plan.media = mediaIso;
    plan.label = label;

    if (!fs::FileExists(mediaIso)) {
        plan.error = "the source media ISO is gone";
        return plan;
    }

    std::string toolError;
    const std::wstring tools = uup::EnsureConverter(toolError);
    if (tools.empty()) {
        plan.error = toolError.empty() ? "the tool folder is not available" : toolError;
        return plan;
    }
    const std::wstring sevenZip = paths::Join(paths::Join(tools, L"bin"), L"7z.exe");
    if (!fs::FileExists(sevenZip)) {
        plan.error = "7-Zip is not available";
        return plan;
    }

    // Listing only: 7-Zip reads the file table, never the payload, so this
    // costs a few seconds even on an 8 GB image.
    const proc::Result result = proc::Run(sevenZip, {L"l", L"-slt", mediaIso}, std::wstring(), true);
    if (result.exitCode != 0) {
        plan.error = "the ISO could not be read: " +
                     text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 6));
        return plan;
    }

    const std::vector<ListingEntry> entries = ParseListing(result.stdoutText);
    if (entries.empty()) {
        plan.error = "the ISO has no readable file table";
        return plan;
    }

    bool hasBootMgr = false;
    bool hasBootWim = false;
    bool hasWim = false;
    bool hasEsd = false;
    bool hasSwm = false;
    long long total = 0;

    for (const ListingEntry& entry : entries) {
        if (entry.folder) continue;
        total += entry.size;

        if (SamePath(entry.path, "bootmgr")) hasBootMgr = true;
        if (SamePath(entry.path, "sources/boot.wim")) hasBootWim = true;

        // Sizes stay separate: an .esd decides the layout differently from a
        // .wim, and a pre-split .swm has no single image to measure.
        if (SamePath(entry.path, "sources/install.wim")) {
            hasWim = true;
            plan.installBytes = entry.size;
        } else if (SamePath(entry.path, "sources/install.esd")) {
            hasEsd = true;
            plan.installBytes += entry.size;
        } else if (SamePath(entry.path, "sources/install.swm")) {
            hasSwm = true;
            plan.installBytes += entry.size;
        }
    }

    if (!hasBootMgr || !hasBootWim) {
        plan.error = "that ISO is not Windows setup media: it has no bootmgr or sources\\boot.wim";
        return plan;
    }

    // A listing that produced no bytes means the parse failed rather than the
    // media being empty, and a wrong total would pick the wrong filesystem.
    if (total <= 0) {
        plan.error = "the ISO file table listed no files, so it cannot be measured";
        return plan;
    }

    if (hasEsd) {
        plan.layout = Layout::Mbr;
        plan.needsSplit = true;
    } else if (hasSwm) {
        plan.layout = Layout::Mbr;
    } else if (hasWim) {
        plan.needsSplit = plan.installBytes + kFat32Margin > kFat32Limit;
        plan.layout = Layout::Mbr;
    } else {
        plan.error = "the media carries no install.wim, install.esd or install.swm";
        return plan;
    }

    // The unpacked tree is copied as it stands plus the image captured from the
    // mount, which replaces the source image at roughly its own size.
    plan.need = total + (256LL * 1024 * 1024);
    plan.ok = true;
    return plan;
}

bool Prepare(Plan& plan, std::string& error) {
    const std::wstring sources = paths::Join(plan.media, L"sources");
    const std::wstring esd = paths::Join(sources, L"install.esd");
    const std::wstring wim = paths::Join(sources, L"install.wim");
    // A solid .esd cannot be split, so it becomes a plain .wim first. Keeping
    // both would double the space the staging tree needs.
    if (fs::FileExists(esd)) {
        const std::wstring wimlib = Wimlib();
        if (wimlib.empty()) {
            error = "wimlib is not available, so the .esd cannot be expanded";
            return false;
        }
        const std::wstring temp = paths::Join(sources, L"install.tmp.wim");
        fs::RemoveFile(temp);
        log::Step(L"usb: expand esd", 0, esd);
        const proc::Result result = proc::Run(
            wimlib, {L"export", esd, L"all", temp, L"--compress=LZX", L"--threads=0"},
            std::wstring(), true);
        if (result.exitCode != 0) {
            error = "the .esd could not be expanded: " +
                    text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 8));
            log::Step(L"usb: expand esd", 1, esd);
            fs::RemoveFile(temp);
            return false;
        }
        fs::RemoveFile(esd);
        if (!fs::MoveOverwrite(temp, wim)) {
            error = "the expanded image could not be put in place";
            return false;
        }
        plan.installBytes = fs::Size(wim);
        // One rule for both boot modes: FAT32 refuses a file above 4 GiB, so
        // an image that large is split. The approved boot mode is untouched.
        plan.needsSplit = plan.installBytes + kFat32Margin > kFat32Limit;
        if (!plan.layoutPinned) plan.layout = Layout::Mbr;
    }

    // The plan's byte count has to follow the tree that will actually be
    // copied, which changed if an .esd was expanded above.
    auto measure = [&]() {
        plan.need = 64LL * 1024 * 1024;
        for (const std::wstring& file : fs::FindRecursive(plan.media, L"*")) {
            plan.need += fs::Size(file);
        }
    };

    if (!plan.needsSplit || !fs::FileExists(wim)) {
        measure();
        return true;
    }

    // FAT32 with an image above the file limit: setup reads .swm parts exactly
    // like a single .wim, so splitting is transparent to the installer.
    const std::wstring wimlib = Wimlib();
    if (wimlib.empty()) {
        error = "wimlib is not available, so the image cannot be split";
        return false;
    }
    const std::wstring firstPart = paths::Join(sources, L"install.swm");
    for (const std::wstring& file : fs::ListFiles(sources)) {
        const std::wstring lower = text::Widen(text::Lower(text::Narrow(file)));
        if (lower.rfind(L"install", 0) == 0 && lower.find(L".swm") != std::wstring::npos) {
            fs::RemoveFile(paths::Join(sources, file));
        }
    }

    log::Step(L"usb: split image", 0, wim);
    const proc::Result result = proc::Run(
        wimlib, {L"split", wim, firstPart, std::to_wstring(kSwmPart / (1024 * 1024))},
        std::wstring(), true);
    if (result.exitCode != 0) {
        error = "the install image could not be split: " +
                text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 8));
        log::Step(L"usb: split image", 1, wim);
        return false;
    }

    fs::RemoveFile(wim);
    long long parts = 0;
    for (const std::wstring& file : fs::ListFiles(sources)) {
        const std::wstring lower = text::Widen(text::Lower(text::Narrow(file)));
        if (lower.rfind(L"install", 0) == 0 && lower.find(L".swm") != std::wstring::npos) {
            parts += fs::Size(paths::Join(sources, file));
        }
    }
    plan.installBytes = parts;
    plan.needsSplit = false;
    measure();
    return true;
}

bool Write(const Disk& target, const Plan& plan, const Progress& progress, std::string& error,
           std::wstring& report) {
    auto step = [&](const wchar_t* name) {
        if (progress.step) progress.step(name, progress.ctx);
    };

    // Re-read the disk before touching it. The user confirmed a disk number a
    // moment ago; if that stick was pulled and another device took the number,
    // this is the only place that can notice before the erase.
    std::wstring model;
    long long bytes = 0;
    int bus = -1;
    bool removable = false;
    const std::wstring number = std::to_wstring(target.number);
    if (!Describe(target.number, model, bytes, bus, removable)) {
        error = "disk " + text::Narrow(number) + " is no longer present";
        return false;
    }
    if (model != target.model || bytes != target.bytes) {
        error = "disk " + text::Narrow(number) +
                " changed since it was chosen, so nothing was erased";
        return false;
    }
    if (bus != BusTypeUsb || target.number == SystemDisk()) {
        error = "disk " + text::Narrow(number) +
                " is not a removable USB disk, so nothing was erased";
        return false;
    }
    if (plan.need + (16LL * 1024 * 1024) > bytes) {
        error = "the media needs " + text::Narrow(text::HumanBytes(plan.need)) +
                " and the stick holds " + text::Narrow(text::HumanBytes(bytes));
        return false;
    }

    // A last check that the staged tree really is written the way the user
    // approved. It is cheap, it runs before anything is erased, and it is the
    // one place that can catch a staging step which changed the image shape
    // after the plan screen was confirmed.
    if (plan.layoutPinned) {
        const std::wstring sources = paths::Join(plan.media, L"sources");
        bool hasWim = false;
        bool hasSwm = false;
        bool hasEsd = false;
        long long imageBytes = 0;
        for (const std::wstring& name : fs::ListFiles(sources)) {
            const std::wstring lower = text::Widen(text::Lower(text::Narrow(name)));
            if (lower == L"install.wim") {
                hasWim = true;
                imageBytes = fs::Size(paths::Join(sources, name));
            } else if (lower.rfind(L"install", 0) == 0 && lower.find(L".swm") != std::wstring::npos) {
                hasSwm = true;
            } else if (lower == L"install.esd") {
                hasEsd = true;
            }
        }
        // Both boot modes are FAT32, so the same two rules apply to each: no
        // solid .esd, since setup cannot read one from a stick, and no single
        // file above the limit. A missing image is caught after the copy, where
        // the staged tree and the stick can be compared file by file.
        if (hasEsd) {
            error = "the staged media still holds a solid .esd, so the stick would install nothing";
            return false;
        }
        if (!hasWim && !hasSwm) {
            error = "the staged media has no install image at all";
            return false;
        }
        if (hasWim && imageBytes + (64LL * 1024 * 1024) > 4LL * 1024 * 1024 * 1024) {
            error = "the staged install.wim is above the FAT32 file limit and was not split";
            return false;
        }
    }

    // diskpart owns the erase, the partition table and the format. It is the
    // documented path for both filesystems and handles FAT32 past 32 GB, which
    // the shell's own format command refuses.
    DropLetters(target.number);

    const bool gpt = plan.layout == Layout::UefiGpt;
    std::wstring label = plan.label.empty() ? std::wstring(L"WINTER") : plan.label;
    if (label.size() > 11) label.resize(11);   // both modes are FAT32

    std::wstring script;
    script += L"select disk " + std::to_wstring(target.number) + L"\r\n";
    script += L"clean\r\n";
    // `clean` wipes the table but keeps the style, and `convert` is refused
    // when the disk already has the requested style. Asking first is what
    // makes the same script work on a stick that arrived FAT32 or GPT.
    const int style = PartitionStyleOf(target.number);
    const bool needConvert = style == 0 || (gpt ? style != 2 : style != 1);
    if (needConvert) script += gpt ? L"convert gpt\r\n" : L"convert mbr\r\n";
    script += L"create partition primary\r\n";
    if (!gpt) script += L"active\r\n";
    script += L"exit\r\n";

    step(L"erasing the stick");
    std::string output;
    const bool scriptOk = RunDiskpart(script, output);
    // diskpart reports a refused command in its text and still exits 0, so the
    // run counts as failed when either the exit code or the text says so.
    const bool refused = output.find("no volume selected") != std::string::npos ||
                         output.find("no volume specified") != std::string::npos ||
                         output.find("failed to") != std::string::npos ||
                         output.find("Invalid") != std::string::npos ||
                         output.find("The arguments") != std::string::npos;
    if (!scriptOk || refused) {
        error = "diskpart could not prepare the stick: " + text::Narrow(proc::ErrorTail(output, 6));
        log::Step(L"usb: diskpart", 1, PhysicalDrive(target.number));
        log::Error(L"usb: diskpart output " + proc::ErrorTail(output, 12));
        return false;
    }

    // The format is a second script on purpose. `format` acts on a volume, and
    // whether a freshly created partition already has one is not something the
    // caller can predict: inside a single script diskpart sometimes answered
    // "there is no volume specified" and formatted nothing. Once the partition
    // is committed to the disk, the letter is asked for, assigned, and the
    // volume is selected by that letter, so the format cannot land on a volume
    // belonging to another disk.
    step(L"formatting the stick");
    // A partition created a moment ago is published to the system with a letter
    // before it carries a filesystem. Probing it as a directory asks the wrong
    // question: an unformatted volume has a letter and no root directory, so the
    // wait would time out on a stick that is perfectly ready to be formatted.
    // What is wanted is only that Windows has published the mount point, which
    // is what makes `select volume <letter>` resolve.
    std::wstring drive;
    for (int attempt = 0; attempt < 240; ++attempt) {
        if (attempt > 0) Sleep(250);
        drive = LetterForDisk(target.number);
        if (drive.empty()) continue;
        wchar_t volume[MAX_PATH] = L"";
        if (GetVolumeNameForVolumeMountPointW((drive + L"\\").c_str(), volume, MAX_PATH)) break;
        drive.clear();
    }
    if (drive.empty()) {
        error = "disk " + text::Narrow(number) +
                " was partitioned but Windows never published a volume for it";
        log::Step(L"usb: format", 1, PhysicalDrive(target.number));
        return false;
    }

    std::wstring format;
    format += L"select volume " + drive + L"\r\n";
    format += L"format fs=fat32 quick label=\"" + label + L"\"\r\n";
    format += L"exit\r\n";

    std::string formatOutput;
    const bool formatOk = RunDiskpart(format, formatOutput);
    // The same trap as above: a refused `format` still lets the script exit 0.
    const bool formatRefused = formatOutput.find("no volume selected") != std::string::npos ||
                               formatOutput.find("no volume specified") != std::string::npos ||
                               formatOutput.find("failed to") != std::string::npos ||
                               formatOutput.find("Invalid") != std::string::npos ||
                               formatOutput.find("The arguments") != std::string::npos;
    if (!formatOk || formatRefused) {
        error = "diskpart could not format " + text::Narrow(drive) + ": " +
                text::Narrow(proc::ErrorTail(formatOutput, 6));
        log::Step(L"usb: format", 1, drive + L":");
        log::Error(L"usb: format output " + proc::ErrorTail(formatOutput, 12));
        return false;
    }

    // The exit code and the text both lie often enough that the volume is asked
    // what it actually carries. A freshly created partition can get a letter
    // while still holding no filesystem, and copying onto that produces a stick
    // that boots into setup and finds nothing.
    step(L"checking the new filesystem");
    wchar_t fsName[MAX_PATH] = L"";
    if (!GetVolumeInformationW((drive + L"\\").c_str(), nullptr, 0, nullptr, nullptr, nullptr,
                               fsName, MAX_PATH)) {
        error = "disk " + text::Narrow(number) + " holds a volume whose filesystem cannot be read";
        log::Step(L"usb: filesystem", 1, drive + L":");
        return false;
    }
    const std::wstring filesystem = fsName;
    if (text::Lower(text::Narrow(filesystem)) != "fat32") {
        error = "disk " + text::Narrow(number) + " was formatted " +
                text::Narrow(filesystem.empty() ? std::wstring(L"with no filesystem") : filesystem) +
                ", not FAT32, so nothing was copied";
        log::Step(L"usb: filesystem", 1, drive + L": " + filesystem);
        return false;
    }
    log::Step(L"usb: format", 0, drive + L": " + (gpt ? L"FAT32/GPT" : L"FAT32/MBR"));
    log::Step(L"usb: filesystem", 0, drive + L": " + filesystem);
    log::Step(L"usb: diskpart", 0,
              PhysicalDrive(target.number) + L" " + (gpt ? L"FAT32/GPT" : L"FAT32/MBR"));

    // Boot code, so a BIOS machine finds the partition. UEFI reads the files
    // directly, but leaving this out breaks half the machines that see the
    // stick.
    step(L"writing the boot sector");
    wchar_t systemDir[MAX_PATH] = L"";
    GetSystemDirectoryW(systemDir, MAX_PATH);
    const std::wstring own = paths::Join(systemDir, L"bootsect.exe");
    const std::wstring inMedia = paths::Join(plan.media, L"boot\\bootsect.exe");
    const std::wstring bootsect = fs::FileExists(own) ? own : inMedia;

    // bootsect takes the target as a bare drive like `G:` and rejects `G:\`
    // with its usage text, so the trailing backslash must not be appended.
    //
    // /mbr rewrites sector 0 of the disk. On an MBR stick that is the boot code
    // a BIOS machine needs, but on a GPT disk sector 0 is the protective MBR and
    // the boot path is the files themselves. Writing MBR code there is pointless
    // at best, so it is sent only for the MBR mode.
    std::vector<std::wstring> bootArgs{L"/nt60", drive, L"/force"};
    if (!gpt) bootArgs.push_back(L"/mbr");

    const proc::Result booted = proc::Run(bootsect, bootArgs, std::wstring(), true);
    if (booted.exitCode != 0) {
        error = "bootsect failed: " +
                text::Narrow(proc::ErrorTail(booted.stdoutText + booted.stderrText, 6));
        log::Step(L"usb: bootsect", 1, drive + L":");
        return false;
    }
    log::Step(L"usb: bootsect", 0, drive + L":");

    // Copy last: it is the only stage that can run for a long time on a slow
    // stick, and everything before it is cheap to redo.
    step(L"copying the media");
    if (!CopyTreeWithProgress(plan.media, drive + L"\\", progress, error)) {
        log::Step(L"usb: copy", 1, drive + L":");
        return false;
    }
    log::Step(L"usb: copy", 0, drive + L":");

    // The copy is the one stage that can silently write nothing: a volume that
    // lost its letter, was replugged, or is write-protected fails one file at a
    // time in ways a retry hides. So the stick is measured against the staged
    // tree afterwards, and the image the installer needs is named directly,
    // because a stick without install.wim or install.swm boots into setup and
    // then has nothing to install.
    const std::wstring root = drive + L"\\";
    const std::wstring stickSources = paths::Join(root, L"sources");
    long long staged = 0;
    long long copied = 0;
    for (const std::wstring& file : fs::FindRecursive(plan.media, L"*")) staged += fs::Size(file);
    for (const std::wstring& file : fs::FindRecursive(root, L"*")) copied += fs::Size(file);

    bool hasImage = false;
    for (const std::wstring& name : fs::ListFiles(stickSources)) {
        const std::wstring lower = text::Widen(text::Lower(text::Narrow(name)));
        if (lower == L"install.wim" ||
            (lower.rfind(L"install", 0) == 0 && lower.find(L".swm") != std::wstring::npos)) {
            hasImage = true;
            break;
        }
    }

    if (!hasImage) {
        error = "the copy finished but the stick has no install.wim or install.swm in "
                "sources, so setup would find no image. The staged tree was kept at " +
                text::Narrow(plan.media);
        log::Step(L"usb: verify", 1, drive + L":");
        return false;
    }
    if (copied < staged) {
        error = "only " + text::Narrow(text::HumanBytes(copied)) + " of " +
                text::Narrow(text::HumanBytes(staged)) +
                " reached the stick, so it is incomplete";
        log::Step(L"usb: verify", 1, drive + L":");
        return false;
    }
    log::Step(L"usb: verify", 0, drive + L": " + text::HumanBytes(copied));

    report = text::HumanBytes(copied);
    return true;
}

}  // namespace winter::usb
