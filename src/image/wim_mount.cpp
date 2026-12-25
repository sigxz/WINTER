#include "image/wim_mount.h"

#include <windows.h>

#include <algorithm>
#include <map>

#include "core/fs.h"
#include "core/log.h"
#include "core/paths.h"
#include "core/proc.h"
#include "core/text.h"

namespace winter::mount {
namespace {

// DISM lives beside the system directory, never on PATH: this program may run
// from a folder that carries its own dism.exe.
std::wstring DismExe() {
    wchar_t buffer[MAX_PATH] = {};
    if (GetSystemDirectoryW(buffer, MAX_PATH) == 0) return L"C:\\Windows\\system32\\Dism.exe";
    return std::wstring(buffer) + L"\\Dism.exe";
}

// /English keeps the labels stable on every machine, whatever the UI language.
proc::Result RunDism(const std::vector<std::wstring>& args) {
    std::vector<std::wstring> full = {L"/English"};
    full.insert(full.end(), args.begin(), args.end());
    return proc::Run(DismExe(), full, std::wstring(), true);
}

std::string Trim(const std::string& s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
    return s.substr(a, b - a);
}

std::vector<std::string> Lines(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : text) {
        if (c == '\n') {
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

bool After(const std::string& line, const char* prefix, std::string& value) {
    const size_t n = strlen(prefix);
    if (line.compare(0, n, prefix) != 0) return false;
    value = Trim(line.substr(n));
    return true;
}

// The error tail of a failed DISM call, with its banner removed so the message
// starts at the actual complaint.
std::string DismError(const proc::Result& result) {
    std::string text = Trim(result.stdoutText);
    if (!result.stderrText.empty()) {
        if (!text.empty()) text += "\n";
        text += Trim(result.stderrText);
    }
    const std::vector<std::string> lines = Lines(text);
    std::string tail;
    // The last few lines are the real complaint; DISM always prints its version
    // banner first, which is noise in an error message.
    const size_t keep = 6;
    const size_t from = lines.size() > keep ? lines.size() - keep : 0;
    for (size_t i = from; i < lines.size(); ++i) {
        const std::string line = Trim(lines[i]);
        if (line.empty()) continue;
        if (line.find("Deployment Image Servicing") != std::string::npos) continue;
        if (line.compare(0, 8, "Version:") == 0) continue;
        tail += line;
        tail += "\n";
    }
    if (tail.empty()) tail = "DISM failed without a message";
    while (!tail.empty() && (tail.back() == '\n' || tail.back() == '\r')) tail.pop_back();
    return tail;
}

std::wstring Stem(const std::wstring& path) {
    const size_t cut = path.find_last_of(L"\\/");
    std::wstring name = cut == std::wstring::npos ? path : path.substr(cut + 1);
    const size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) name = name.substr(0, dot);
    return name;
}

}  // namespace

std::wstring MountPointFor(const std::wstring& imageFile, int index) {
    // One folder per image and index, so two mounts of the same wim cannot
    // collide and a leftover folder names the image it belongs to.
    const std::wstring name = text::Format(L"%d-%s", index, Stem(imageFile).c_str());
    return paths::Join(paths::Mount(), name);
}

bool List(std::vector<Entry>& out, std::string& error) {
    out.clear();

    const proc::Result result = RunDism({L"/Get-MountedImageInfo"});
    if (!result.launched) {
        error = "could not run " + text::Narrow(DismExe());
        return false;
    }

    const std::string joined = result.stdoutText + result.stderrText;
    if (joined.find("No mounted images found") != std::string::npos) return true;

    if (result.exitCode != 0) {
        error = DismError(result);
        return false;
    }

    // One block per entry, in this order:
    //   Mount Dir : C:\...\mount\1-install
    //   Image File : C:\...\install.wim
    //   Image Index : 1
    //   Mounted Read/Write : Yes
    //   Status : Ok
    Entry current;
    auto flush = [&]() {
        if (!current.mountDir.empty()) out.push_back(current);
        current = Entry();
    };

    for (const std::string& raw : Lines(joined)) {
        const std::string line = Trim(raw);
        std::string value;
        if (After(line, "Mount Dir :", value)) {
            flush();
            current.mountDir = text::Widen(value);
        } else if (After(line, "Image File :", value)) {
            current.imageFile = text::Widen(value);
        } else if (After(line, "Image Index :", value)) {
            current.index = (int)strtol(value.c_str(), nullptr, 10);
        } else if (After(line, "Mounted Read/Write :", value)) {
            current.readWrite = text::IEquals(value, "Yes");
        } else if (After(line, "Status :", value)) {
            current.ok = text::IEquals(value, "Ok");
        }
    }
    flush();

    return true;
}

Recovery Inspect() {
    Recovery recovery;

    std::vector<Entry> entries;
    std::string error;
    if (!List(entries, error)) {
        log::Error(L"mount: could not read the DISM mount table: " + text::Widen(error));
        // A table that cannot be read is not proof that nothing is mounted, so
        // this is reported as a problem instead of a clean state.
        recovery.clean = false;
        return recovery;
    }

    recovery.entries = entries;

    // Folders this program created that DISM no longer knows about. The table
    // is authoritative: anything not listed there cannot be unmounted and can
    // only be deleted.
    for (const std::wstring& name : fs::ListDirs(paths::Mount())) {
        const std::wstring folder = paths::Join(paths::Mount(), name);
        const bool claimed =
            std::any_of(entries.begin(), entries.end(), [&](const Entry& e) {
                return _wcsicmp(e.mountDir.c_str(), folder.c_str()) == 0;
            });
        if (!claimed) recovery.orphans.push_back(folder);
    }

    recovery.clean = recovery.entries.empty() && recovery.orphans.empty();
    return recovery;
}

bool Mount(const std::wstring& imageFile, int index, const std::wstring& mountPoint,
           bool readWrite, std::string& error) {
    paths::Ensure(mountPoint);

    // Recorded before the call, because a crash mid-mount leaves a table entry
    // and this line is what explains where it came from.
    log::Step(L"mount: mounting " + imageFile + L" index " + std::to_wstring(index) +
                  (readWrite ? L" read-write" : L" read-only"),
              0, mountPoint);

    // DISM has no read-only switch: the only way to get one is a second
    // /Remount /ReadOnly pass after a full expand, which re-expands the whole
    // image for a guarantee already covered by refusing to commit. A read-only
    // session therefore mounts read-write and is always unmounted with
    // /Discard, so the image on disk cannot change either way.
    const proc::Result result = RunDism({L"/Mount-Image",
                                         L"/ImageFile:" + imageFile,
                                         L"/Index:" + std::to_wstring(index),
                                         L"/MountDir:" + mountPoint});
    if (result.exitCode != 0) {
        error = DismError(result);
        log::Step(L"mount: mount", result.exitCode, text::Widen(error));
        // A failed mount can still leave an entry behind; report the folder
        // state so the message is actionable rather than just "failed".
        if (fs::DirExists(mountPoint) && fs::ListDirs(mountPoint).empty() &&
            fs::ListFiles(mountPoint).empty()) {
            fs::RemoveTree(mountPoint);
        }
        return false;
    }

    log::Step(L"mount: mounted", 0, mountPoint);
    return true;
}

bool Unmount(const std::wstring& mountPoint, bool commit, std::string& error) {
    const std::wstring action = commit ? L"/Commit" : L"/Discard";
    log::Step(L"mount: unmounting " + mountPoint + (commit ? L" (commit)" : L" (discard)"), 0);

    proc::Result result = RunDism({L"/Unmount-Image", L"/MountDir:" + mountPoint, action});

    // A servicing session that has just written an image can still have a scan
    // or an antivirus hold on the folder for a moment; retrying costs seconds
    // and avoids leaving the table dirty.
    for (int attempt = 0; result.exitCode != 0 && attempt < 3; ++attempt) {
        log::Warn(L"mount: unmount retry " + std::to_wstring(attempt + 1) + L" after " +
                  text::Widen(DismError(result)));
        Sleep(2000);
        result = RunDism({L"/Unmount-Image", L"/MountDir:" + mountPoint, action});
    }

    if (result.exitCode != 0) {
        error = DismError(result);
        log::Step(L"mount: unmount", result.exitCode, text::Widen(error));
        return false;
    }

    // The folder survives a successful unmount; removing it keeps mount\ from
    // filling with empty shells that look like leftovers.
    fs::RemoveTree(mountPoint);
    log::Step(L"mount: unmounted", 0, mountPoint);
    return true;
}

bool ClearOrphan(const std::wstring& mountPoint, std::string& error) {
    if (!fs::DirExists(mountPoint)) return true;
    if (!fs::RemoveTree(mountPoint)) {
        error = text::Narrow(fs::LastErrorText(GetLastError()));
        if (error.empty()) error = "the folder could not be removed";
        log::Step(L"mount: orphan", 1, text::Widen(error));
        return false;
    }
    log::Step(L"mount: orphan cleared", 0, mountPoint);
    return true;
}

}  // namespace winter::mount
