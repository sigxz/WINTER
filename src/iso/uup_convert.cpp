#include "iso/uup_convert.h"

#include <windows.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

#include "core/fs.h"
#include "core/log.h"
#include "core/paths.h"
#include "core/payload.h"
#include "core/proc.h"
#include "core/text.h"
#include "ui/prompts.h"

namespace winter::uup {
namespace {

std::wstring ConverterDir() { return paths::Join(paths::Tools(), L"converter"); }

std::wstring SafeName(std::string s) {
    for (char& c : s) {
        if (c == ' ' || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' ||
            c == '<' || c == '>' || c == '|') {
            c = '_';
        }
    }
    return text::Widen(s);
}

// The converter reads its options from ConvertConfig.ini; writing our own copy
// means the run is unattended and never stops on its built-in menu.
//
// AddUpdates accepts 0, 1 or 2, and the two non-zero values are not variations
// of the same thing:
//   1 = offline servicing. DISM installs each update into install.wim, so the
//       image itself reports the new build. This is what official media is.
//   2 = external. The updates are copied into sources\$OEM$\$1\UUP\ with a
//       setup hook, and Windows installs them on first boot. The image keeps
//       the base build and the ISO grows by the whole update payload, so it is
//       not what a user asking for "the latest build" wants.
// With 0 the base media tree is copied untouched.
bool WriteConverterConfig(const std::wstring& dir, const ConvertOptions& options, std::string& error) {
    const std::wstring ini = paths::Join(dir, L"ConvertConfig.ini");

    const bool withUpdates = options.level != ConvertLevel::Base;
    const bool withEsd = options.level == ConvertLevel::UpdatesAndEsd;

    std::vector<std::wstring> lines;
    lines.push_back(L"[convert-UUP]");
    lines.push_back(L"AutoStart    =1");  // 1 = ISO holding install.wim
    lines.push_back(withUpdates ? L"AddUpdates   =1" : L"AddUpdates   =0");
    lines.push_back(L"Cleanup      =1");
    lines.push_back(L"ResetBase    =0");
    lines.push_back(withEsd ? L"NetFx3       =1" : L"NetFx3       =0");
    lines.push_back(L"StartVirtual =0");
    lines.push_back(withEsd ? L"wim2esd      =1" : L"wim2esd      =0");
    lines.push_back(L"wim2swm      =0");
    lines.push_back(L"SkipISO      =0");
    lines.push_back(L"SkipWinRE    =0");
    lines.push_back(L"LCUwinre     =0");
    lines.push_back(L"LCUmsuExpand =0");
    lines.push_back(L"UpdtBootFiles=0");
    lines.push_back(L"ForceDism    =0");
    lines.push_back(L"RefESD       =0");
    lines.push_back(L"SkipLCUmsu   =0");
    lines.push_back(L"SkipEdge     =0");
    lines.push_back(L"AutoExit     =1");  // never wait for input at the end
    lines.push_back(L"DisableUpdatingUpgrade=0");
    lines.push_back(L"AddDrivers   =0");
    lines.push_back(L"Drv_Source   =\\Drivers");
    lines.push_back(L"");
    lines.push_back(L"[Store_Apps]");
    lines.push_back(L"SkipApps     =0");
    lines.push_back(L"AppsLevel    =0");
    lines.push_back(L"CustomList   =");

    std::wstring text;
    for (const std::wstring& line : lines) {
        text += line;
        text += L"\n";
    }

    if (!fs::WriteAtomic(ini, text)) {
        error = "cannot write ConvertConfig.ini";
        return false;
    }
    return true;
}

std::wstring CmdExe() { return paths::Join(L"C:\\Windows\\System32", L"cmd.exe"); }

// ---------------------------------------------------------------- converter run
//
// The converter draws a full console UI and then goes silent for the long DISM
// passes. Running it hidden and reporting from here means WINTER keeps one
// honest line on screen: elapsed time, the phase, and the size of the file that
// is actually being written right now.

struct ConvertWatch {
    std::mutex lock;
    std::wstring step;        // phase named by the converter's own output
    int stage = 0;            // how far along the ordered stage list we are
    std::string tail;         // last lines, shown when the run fails
    std::wstring runtime;     // workspace holding ISOFOLDER and the created ISO
    volatile LONG stop = 0;
};

// The converter's phases, in the order it announces them, so the live line can
// say "3 / 8 steps" instead of a step name with no sense of how far along it is.
const wchar_t* const kStages[] = {
    L"reading the package set",
    L"expanding the media tree",
    L"adding .NET to the image",
    L"applying updates to the image",
    L"servicing the boot image",
    L"compressing the image",
    L"authoring the ISO",
    L"cleaning up the image",
};
const int kStageCount = (int)(sizeof(kStages) / sizeof(kStages[0]));

int StageIndex(const std::wstring& step) {
    for (int i = 0; i < kStageCount; ++i) {
        if (step == kStages[i]) return i;
    }
    return -1;
}

// Steps the converter announces as plain text. Anything else is ignored on
// purpose: the UI chatter of the script would only fight the live line.
//
// The stage index only ever moves forward: the converter repeats many of
// these lines (once per package it services), and a later repeat of an early
// line must not make the counter walk backwards.
void SinkLine(void* ctx, const std::string& line) {
    auto* watch = static_cast<ConvertWatch*>(ctx);
    const std::string low = text::Lower(line);
    if (low.empty()) return;

    struct Marker {
        const char* needle;
        const wchar_t* step;
    };
    static const Marker markers[] = {
        {"detecting uup", L"reading the package set"},
        {"extracting", L"expanding the media tree"},
        {"netfx3", L"adding .NET to the image"},
        {"add-package", L"applying updates to the image"},
        {"boot.wim", L"servicing the boot image"},
        {"wimlib", L"compressing the image"},
        {"creating iso", L"authoring the ISO"},
        {"cleanup", L"cleaning up the image"},
    };

    std::lock_guard<std::mutex> guard(watch->lock);
    watch->tail += line + "\n";
    if (watch->tail.size() > (size_t)(8 << 10)) {
        watch->tail.erase(0, watch->tail.size() - (size_t)(8 << 10));
    }

    for (const Marker& marker : markers) {
        if (low.find(marker.needle) == std::string::npos) continue;
        const int stage = StageIndex(marker.step);
        if (stage < 0) continue;
        if (stage > watch->stage) watch->stage = stage;
        watch->step = marker.step;
        break;
    }
}

struct LiveFile {
    std::wstring path;
    const wchar_t* label;
};

// Whichever candidate was written most recently is the one being produced, so
// its size is the number worth showing. A finished phase leaves its file behind
// but stops growing, and the next phase takes over on its first write.
bool SampleActive(const std::wstring& runtime, long long& size, std::wstring& label) {
    const std::wstring sources = paths::Join(runtime, L"ISOFOLDER\\sources");
    const LiveFile files[] = {
        {paths::Join(sources, L"install.wim"), L"writing the updated image"},
        {paths::Join(sources, L"boot.wim"), L"servicing the boot image"},
        {paths::Join(sources, L"install.esd"), L"compressing the image"},
    };

    size = 0;
    label.clear();
    ULARGE_INTEGER newestWrite = {};
    bool found = false;

    auto consider = [&](const std::wstring& path, const std::wstring& name) {
        WIN32_FILE_ATTRIBUTE_DATA data = {};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return;
        if (data.nFileSizeHigh == 0 && data.nFileSizeLow < (64u << 20)) return;

        const ULARGE_INTEGER write = {{data.ftLastWriteTime.dwLowDateTime,
                                       data.ftLastWriteTime.dwHighDateTime}};
        if (found && write.QuadPart < newestWrite.QuadPart) return;

        newestWrite = write;
        found = true;
        size = ((long long)data.nFileSizeHigh << 32) | data.nFileSizeLow;
        label = name;
    };

    for (const LiveFile& file : files) consider(file.path, file.label);
    for (const std::wstring& name : fs::ListFiles(runtime)) {
        const size_t dot = name.find_last_of(L'.');
        if (dot == std::wstring::npos || _wcsicmp(name.c_str() + dot + 1, L"iso") != 0) continue;
        consider(paths::Join(runtime, name), L"authoring the ISO");
    }
    return found;
}

DWORD WINAPI WatchProc(LPVOID param) {
    auto* watch = static_cast<ConvertWatch*>(param);
    for (;;) {
        if (InterlockedCompareExchange(&watch->stop, 1, 1) != 0) break;

        long long size = 0;
        std::wstring label;
        if (SampleActive(watch->runtime, size, label)) {
            ui::PhaseProgress(size, 0, label);
        } else {
            std::wstring step;
            int stage = 0;
            {
                std::lock_guard<std::mutex> guard(watch->lock);
                step = watch->step;
                stage = watch->stage;
            }
            if (step.empty()) {
                ui::PhaseLine(L"preparing the media tree");
            } else {
                // A known stage counts; an unfamiliar one still gets the clock
                // and its name rather than a bar that would have to guess.
                ui::PhaseCount(stage + 1, kStageCount, step);
            }
        }
        Sleep(400);
    }
    return 0;
}

// The converter expects the packages in a folder named UUPs beside the script.
// A junction keeps them where they already are instead of copying gigabytes.
//
// The archive ships its own UUPs\ folder holding a .README, so "a UUPs folder
// exists" does not mean one of ours is there. A real folder is replaced, and
// only a reparse point is removed with rmdir (never /s), so the packages
// themselves can never be deleted by the cleanup.
bool LinkPackages(const std::wstring& runtimeDir, const std::wstring& packagesDir) {
    const std::wstring link = paths::Join(runtimeDir, L"UUPs");
    if (fs::DirExists(link)) {
        if (fs::IsReparsePoint(link)) {
            const std::vector<std::wstring> args = {L"/c", L"rmdir", link};
            proc::Run(CmdExe(), args, runtimeDir, true);
        } else {
            fs::RemoveTree(link);
        }
        if (fs::DirExists(link)) return false;
    }

    const std::vector<std::wstring> args = {L"/c", L"mklink", L"/J", link, packagesDir};
    const proc::Result result = proc::Run(CmdExe(), args, runtimeDir, true);
    return result.exitCode == 0;
}

// Removes only the junction. Called on every exit path, before the runtime copy
// is deleted, so the package tree is detached while it is still recognisable.
void UnlinkPackages(const std::wstring& runtimeDir) {
    const std::wstring link = paths::Join(runtimeDir, L"UUPs");
    if (!fs::DirExists(link) || !fs::IsReparsePoint(link)) return;
    const std::vector<std::wstring> args = {L"/c", L"rmdir", link};
    proc::Run(CmdExe(), args, runtimeDir, true);
}

}  // namespace

std::wstring EnsureConverter(std::string& error) {
    const std::wstring dir = ConverterDir();
    const std::wstring script = paths::Join(dir, L"convert-UUP.cmd");
    const std::wstring bin = paths::Join(dir, L"bin\\wimlib-imagex.exe");
    const std::wstring dll = paths::Join(dir, L"bin\\libwim-15.dll");

    // wimlib fails with 0xC0000135 unless its DLL sits beside it, so both must
    // be present before the converter is considered usable.
    if (fs::FileExists(script) && fs::FileExists(bin) && fs::FileExists(dll)) return dir;

    const std::wstring sevenZip = payload::Tool(payload::Id::SevenZipr);
    const std::wstring archive = payload::Tool(payload::Id::Converter7z);
    if (sevenZip.empty() || archive.empty()) {
        error = "the converter payloads are missing from the binary";
        return std::wstring();
    }

    paths::Ensure(dir);
    // Extract into the converter folder itself; the archive holds the script at
    // its root plus a bin\ tree.
    const std::vector<std::wstring> args = {L"x", archive, L"-y", L"-o" + dir, L"-bso0", L"-bsp0"};
    const proc::Result result = proc::Run(sevenZip, args, dir, true);
    if (result.exitCode != 0 || !fs::FileExists(script)) {
        error = "cannot unpack the converter archive: " +
                text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 6));
        return std::wstring();
    }

    if (!fs::FileExists(bin) || !fs::FileExists(dll)) {
        error = "the unpacked converter is missing wimlib or its DLL";
        return std::wstring();
    }
    return dir;
}

ConvertResult Convert(const Build& build, const KeyName& language, const KeyName& edition,
                      const std::wstring& packagesDir, const ConvertOptions& options) {
    ConvertResult outcome;

    std::string error;
    const std::wstring converter = EnsureConverter(error);
    if (converter.empty()) {
        outcome.tail = error;
        return outcome;
    }

    // A dedicated workspace per build keeps stale ISOFOLDER trees from being
    // reused, which is what makes DISM append to an old ISO. The converter is
    // copied in and runs there, so tools\converter itself is never modified:
    // its own UUPs\ folder and its stray ISOs stay pristine between runs.
    const std::wstring work = paths::Join(paths::Output(), SafeName(build.build + "-" + build.arch));
    fs::RemoveTree(work);
    paths::Ensure(work);

    const std::wstring runtime = paths::Join(work, L"converter");
    if (!fs::CopyTree(converter, runtime)) {
        outcome.tail = "cannot copy the converter into the output workspace";
        fs::RemoveTree(work);
        return outcome;
    }

    if (!WriteConverterConfig(runtime, options, error)) {
        outcome.tail = error;
        fs::RemoveTree(work);
        return outcome;
    }
    if (!LinkPackages(runtime, packagesDir)) {
        outcome.tail = "cannot link the package folder into the converter";
        fs::RemoveTree(work);
        return outcome;
    }

    log::Step(L"convert: starting " + text::Widen(build.build) + L" " + text::Widen(language.key) +
                  L" " + text::Widen(edition.key),
              0);

    // The converter runs hidden: it draws a console UI of its own, and the long
    // DISM passes print nothing at all, so handing the screen over would leave
    // WINTER looking dead for half an hour. Instead its output is read line by
    // line and a watcher reports the file being written.
    ConvertWatch watch;
    watch.runtime = runtime;

    const std::vector<std::wstring> args = {L"/c", L"convert-UUP.cmd", L"x", L"-y"};

    // Scope guard: the watcher must never outlive this function, including on
    // the early returns below, or it would keep drawing over the next screen.
    struct WatchGuard {
        ConvertWatch* watch;
        HANDLE thread;
        ~WatchGuard() {
            InterlockedExchange(&watch->stop, 1);
            if (thread) {
                WaitForSingleObject(thread, 2000);
                CloseHandle(thread);
            }
            ui::PhaseDone();
        }
    };

    WatchGuard guard{&watch, nullptr};
    guard.thread = CreateThread(nullptr, 0, WatchProc, &watch, 0, nullptr);
    if (!guard.thread) ui::PhaseLine(L"starting the converter");

    const int code = proc::RunHidden(CmdExe(), args, runtime, SinkLine, &watch);

    UnlinkPackages(runtime);
    outcome.exitCode = code;

    if (code != 0) {
        outcome.tail = "the converter exited with code " + std::to_string(code);
        {
            std::lock_guard<std::mutex> lock(watch.lock);
            if (!watch.tail.empty()) outcome.tail += "\n" + watch.tail;
        }
        log::Step(L"convert", code, text::Widen(outcome.tail));
        fs::RemoveTree(work);
        return outcome;
    }

    // Locate the produced image. The converter writes it at the root of its own
    // folder, so the search stays there: an ISO picked up from anywhere else
    // would silently ship a stale image. Only files with real content count.
    const std::vector<std::wstring> names = fs::ListFiles(runtime);
    std::vector<std::wstring> found;
    for (const std::wstring& name : names) {
        const size_t dot = name.find_last_of(L'.');
        if (dot == std::wstring::npos || _wcsicmp(name.c_str() + dot + 1, L"iso") != 0) continue;

        const std::wstring path = paths::Join(runtime, name);
        const long long size = fs::Size(path);
        if (size < (long long)(64LL << 20)) {
            log::Warn(L"convert: ignoring implausible ISO " + path + L" (" + text::HumanBytes(size) +
                      L")");
            fs::RemoveFile(path);
            continue;
        }
        found.push_back(path);
    }

    if (found.empty()) {
        outcome.tail = "the converter reported success but produced no ISO";
        log::Step(L"convert", 1, text::Widen(outcome.tail));
        fs::RemoveTree(work);
        return outcome;
    }

    std::sort(found.begin(), found.end(), [](const std::wstring& a, const std::wstring& b) {
        return fs::Size(a) > fs::Size(b);
    });

    const std::wstring source = found.front();
    const std::wstring name = source.substr(source.find_last_of(L"\\/") + 1);
    const std::wstring destination = paths::Join(paths::Iso(), name);

    // Never leave a partial ISO in ISO\: move into a temp name, then rename.
    const std::wstring staging = destination + L".moving";
    fs::RemoveFile(staging);
    if (!fs::MoveOverwrite(source, staging)) {
        outcome.tail = "the ISO was built but could not be moved into the ISO folder";
        log::Step(L"convert: move", 1, text::Widen(outcome.tail));
        return outcome;
    }
    if (!fs::Rename(staging, destination)) {
        outcome.tail = "the ISO was built but could not be finalised";
        log::Step(L"convert: finalise", 1, text::Widen(outcome.tail));
        return outcome;
    }

    // The image is safe in ISO\, so the whole workspace goes: copied converter,
    // expanded media tree and any companion image the run produced. The package
    // tree was never inside it — only a junction pointed at it, removed above.
    fs::RemoveTree(work);

    outcome.ok = true;
    outcome.isoPath = destination;
    log::Step(L"convert: iso", 0, destination);
    return outcome;
}

}  // namespace winter::uup
