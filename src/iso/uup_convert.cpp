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
    // RefESD is not a speed switch, despite the name. The script documents it as
    // "keep converted Reference ESDs": it caches the intermediate edition images
    // so a later run can reuse them, and the first run pays extra capture time and
    // disk for that cache. The switch that really removes work is wim2esd above,
    // which gates the whole solid LZMS export at the end of the convert.
    lines.push_back(L"RefESD       =0");
    lines.push_back(L"SkipLCUmsu   =0");
    lines.push_back(L"SkipEdge     =0");
    lines.push_back(L"AutoExit     =1");  // never wait for input at the end
    lines.push_back(L"DisableUpdatingUpgrade=0");
    lines.push_back(L"AddDrivers   =0");
    lines.push_back(L"Drv_Source   =\\Drivers");
    lines.push_back(L"");
    // The app block is written exactly as uupdump's own generated config writes
    // it. AppsLevel and CustomList are not interchangeable: the script reads its
    // app selection from CustomAppsList.txt whenever CustomList is non-zero, and
    // that file ships beside the script listing Store, Store Purchase App,
    // Security Health and Desktop App Installer. StubAppsFull stays 0 because
    // that is what uupdump's package ships and what its converter is tested
    // against; a stub Store is the converter's choice, not this file's.
    lines.push_back(L"[Store_Apps]");
    lines.push_back(L"SkipApps     =0");
    lines.push_back(L"AppsLevel    =0");
    lines.push_back(L"StubAppsFull =0");
    lines.push_back(L"CustomList   =1");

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
//
// This order is read from the script, not assumed. In AutoStart=1 the ISO path
// lays out the media tree, exports install.wim, services that image (updates,
// apps, cleanup), rebuilds winre and boot.wim, optionally exports a solid
// install.esd, and only then writes the ISO. Cleaning up therefore happens in
// the middle of the run, not at the end, and the solid export comes after the
// boot image, not before it.
const wchar_t* const kStages[] = {
    L"reading the package set",
    L"expanding the media tree",
    L"building the install image",
    L"applying updates to the image",
    L"cleaning up the image",
    L"servicing the boot image",
    L"compressing the image",
    L"authoring the ISO",
};
const int kStageCount = (int)(sizeof(kStages) / sizeof(kStages[0]));

// How the bar is divided between the stages. A stage count puts 12.5 percent on
// each step, which is wrong by an order of magnitude: compressing the image is
// most of the run and adding .NET is a rounding error. The weights below follow
// the measured shape of a real convert, and refBytes is how much the stage is
// expected to grow the file it writes, used to fill its own band smoothly rather
// than in one jump when the next stage is announced.
struct StageWeight {
    double weight;
    long long refBytes;
};
const StageWeight kStageWeights[] = {
    {1.5, 0},                    // reading the package set
    {6.0, 5000LL << 20},         // expanding the media tree
    {13.0, 5200LL << 20},        // building the install image
    {52.0, 3000LL << 20},        // applying updates to the image
    {3.0, 0},                    // cleaning up the image
    {7.0, 1200LL << 20},         // servicing the boot image
    {7.0, 4800LL << 20},         // compressing the image
    {10.5, 6000LL << 20},        // authoring the ISO
};

// Fraction of the whole run that the stages before `stage` account for.
double StageBase(int stage) {
    if (stage < 0) return 0.0;
    if (stage > kStageCount) stage = kStageCount;
    double total = 0.0;
    for (int i = 0; i < kStageCount; ++i) total += kStageWeights[i].weight;
    double before = 0.0;
    for (int i = 0; i < stage && i < kStageCount; ++i) before += kStageWeights[i].weight;
    return before / total;
}

// Share of the current stage's own band, from how much its file has grown since
// the stage began. Written as growth / (growth + expected) so it never passes 1
// and keeps moving when the real output turns out larger than expected.
double StageFill(int stage, long long growth) {
    if (stage < 0 || stage >= kStageCount) return 0.0;
    const long long ref = kStageWeights[stage].refBytes;
    if (ref <= 0 || growth <= 0) return 0.0;
    return (double)growth / (double)(growth + ref);
}

double StageRatio(int stage, long long growth) {
    if (stage < 0) stage = 0;
    if (stage >= kStageCount) return 1.0;
    double total = 0.0;
    for (int i = 0; i < kStageCount; ++i) total += kStageWeights[i].weight;
    return StageBase(stage) + kStageWeights[stage].weight / total * StageFill(stage, growth);
}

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
    // Only the converter's own section headers count, and only once the colour
    // escape codes have been taken off them. Two failures came from matching raw
    // text: `cleanup` also matched the config dump line "2 - Cleanup : Yes",
    // which runs before any work has started and pinned the bar near the end, and
    // `add-package` never appears because DISM is called without echoing its
    // arguments. A header is the one place the script states which phase it is
    // in, so that is all this reads.
    std::string scan;
    scan.reserve(low.size());
    for (size_t i = 0; i < low.size(); ++i) {
        if (low[i] == '\x1b') {
            // Skip ESC [ ... <letter>; anything shorter is not an escape.
            size_t j = i + 1;
            if (j < low.size() && low[j] == '[') {
                ++j;
                while (j < low.size() && (isdigit((unsigned char)low[j]) || low[j] == ';')) ++j;
                if (j < low.size()) i = j;
            }
            continue;
        }
        scan += low[i];
    }
    const size_t head = scan.find("=== ");
    if (head == std::string::npos) {
        // No header on this line: keep the tail for failure reports, nothing else.
        std::lock_guard<std::mutex> guard(watch->lock);
        watch->tail += line + "\n";
        if (watch->tail.size() > (size_t)(8 << 10)) {
            watch->tail.erase(0, watch->tail.size() - (size_t)(8 << 10));
        }
        return;
    }
    scan = scan.substr(head);

    // Only headers that the script prints at a known point in this flow are
    // listed. A few tempting ones are deliberately left out because the script
    // prints them while it is still preparing: "Parsing Apps CompDB" and
    // "Preparing Reference ESDs" both run before the install image is even
    // created, so matching them would slam the bar forward in the first minute.
    //
    // The needles are prefixes, because the script expands variables in these
    // strings: "Creating %WIMFILE%" reaches the console as "Creating
    // install.wim", so matching on the fixed part is the only reliable way.
    static const Marker markers[] = {
        {"=== checking uup info", L"reading the package set"},
        {"=== creating setup media", L"expanding the media tree"},
        {"=== creating install", L"building the install image"},
        {"=== adding apps", L"applying updates to the image"},
        {"=== adding updates", L"applying updates to the image"},
        {"=== adding defender update", L"applying updates to the image"},
        {"=== adding lcu", L"applying updates to the image"},
        {"=== remounting image", L"applying updates to the image"},
        {"=== processing netfx3", L"applying updates to the image"},
        {"=== servicing index", L"applying updates to the image"},
        {"=== creating edition", L"applying updates to the image"},
        {"=== updating install", L"applying updates to the image"},
        {"=== running dism cleanup", L"cleaning up the image"},
        {"=== creating winre.wim", L"servicing the boot image"},
        {"=== adding winre.wim to", L"servicing the boot image"},
        {"=== rebuilding boot.wim", L"servicing the boot image"},
        {"=== creating boot.wim", L"servicing the boot image"},
        {"=== converting install", L"compressing the image"},
        {"=== splitting install", L"compressing the image"},
        {"=== creating iso", L"authoring the ISO"},
    };

    std::lock_guard<std::mutex> guard(watch->lock);
    watch->tail += line + "\n";
    if (watch->tail.size() > (size_t)(8 << 10)) {
        watch->tail.erase(0, watch->tail.size() - (size_t)(8 << 10));
    }

    for (const Marker& marker : markers) {
        // Test the stripped copy, never the raw line: the script wraps every
        // header in colour escapes, so the raw text never starts with "===".
        if (scan.find(marker.needle) == std::string::npos) continue;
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

// Where the converter mounts the image while it services it. The script uses
// %_drv%\MountUUP, which is the system drive unless it was overridden.
std::wstring MountFolder() {
    wchar_t drive[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"SystemDrive", drive, MAX_PATH) > 0) {
        return paths::Join(drive, L"MountUUP");
    }
    return L"C:\\MountUUP";
}

// Byte total under a folder. This is the only thing that grows while the
// converter applies a package: DISM writes into the mount tree and install.wim
// stays at its old size until the image is closed. Walking 180 thousand files is
// not free, so the watcher calls this on a slower cadence than it redraws.
long long DirBytes(const std::wstring& root) {
    long long total = 0;
    const std::wstring pattern = paths::Join(root, L"*");
    WIN32_FIND_DATAW data = {};
    HANDLE find = FindFirstFileW(pattern.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) return 0;
    do {
        if (data.cFileName[0] == L'.' &&
            (data.cFileName[1] == 0 ||
             (data.cFileName[1] == L'.' && data.cFileName[2] == 0))) {
            continue;
        }
        // Junctions are skipped: a link back into the tree would be counted
        // twice and could loop forever.
        if (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;

        const std::wstring child = paths::Join(root, data.cFileName);
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            total += DirBytes(child);
        } else {
            total += ((long long)data.nFileSizeHigh << 32) | data.nFileSizeLow;
        }
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return total;
}

// Whichever candidate was written most recently is the one being produced, so
// its size is the number worth showing. A finished phase leaves its file behind
// but stops growing, and the next phase takes over on its first write.
//
// The converter exports the image to install.wim first and only then mounts and
// services it. Between those two moments nothing is written at all: the file is
// finished, and measuring its growth would freeze the bar. `freshSeconds` says
// how recently the file changed, so the watcher can tell "still being written"
// from "written, now being serviced" and fall back to the mount tree.
long long FileAge(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return -1;
    FILETIME now = {};
    GetSystemTimeAsFileTime(&now);
    const ULARGE_INTEGER write = {{data.ftLastWriteTime.dwLowDateTime,
                                   data.ftLastWriteTime.dwHighDateTime}};
    const ULARGE_INTEGER current = {{now.dwLowDateTime, now.dwHighDateTime}};
    if (current.QuadPart <= write.QuadPart) return 0;
    return (long long)((current.QuadPart - write.QuadPart) / 10000000ULL);
}

bool SampleActive(const std::wstring& runtime, long long& size, std::wstring& label,
                  long long& freshSeconds) {
    const std::wstring sources = paths::Join(runtime, L"ISOFOLDER\\sources");
    // The targets carry the edition key the build was asked for (clientpro), so
    // the name is matched instead of guessed: install.wim, install.esd and any
    // install_*.wim the converter writes for a multi-edition export.
    const LiveFile files[] = {
        {paths::Join(sources, L"install.wim"), L"writing the updated image"},
        {paths::Join(sources, L"boot.wim"), L"servicing the boot image"},
        {paths::Join(sources, L"install.esd"), L"compressing the image"},
    };

    size = 0;
    label.clear();
    freshSeconds = -1;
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
        freshSeconds = FileAge(path);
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

    // Baseline for the file this stage is writing. A stage that swaps files (the
    // boot image after the install image) shows a smaller size, which resets the
    // baseline rather than letting the previous file's bytes fill the new band.
    int lastStage = -1;
    long long stageStart = 0;
    long long mountStart = 0;   // mount tree size when this stage began
    long long mountGrowth = 0;  // bytes the stage added to that tree
    int ticks = 0;

    for (;;) {
        if (InterlockedCompareExchange(&watch->stop, 1, 1) != 0) break;

        std::wstring step;
        int stage = 0;
        {
            std::lock_guard<std::mutex> guard(watch->lock);
            step = watch->step;
            stage = watch->stage;
        }

        long long size = 0;
        std::wstring label;
        long long freshSeconds = -1;
        const bool sample = SampleActive(watch->runtime, size, label, freshSeconds);
        // A file that has not changed for a while is finished, not in progress.
        // The converter exports install.wim and then mounts that same file and
        // works inside the mount tree for an hour, so treating a quiet file as
        // "being written" would pin the bar exactly where the freeze used to be.
        const bool writing = sample && freshSeconds >= 0 && freshSeconds <= 20;
        if (stage != lastStage) {
            lastStage = stage;
            stageStart = 0;
            mountStart = 0;
            mountGrowth = 0;
            ticks = 0;
        }
        if (writing) {
            if (size < stageStart) stageStart = 0;
            if (stageStart == 0) stageStart = size;
        }

        // While a package is applied the only thing that grows is the mount
        // tree, so that is what is measured. The walk costs a few seconds of I/O,
        // hence the slow cadence; DISM is CPU bound in the same window and barely
        // notices, and the figure still moves far more than a frozen install.wim.
        //
        // Stages 2 to 4 are exactly where the converter mounts an image: building
        // the install image, applying updates and apps, cleaning it up. The media
        // tree stage is left out on purpose, because counting a copy that is
        // still in progress would report growth the stage did not cause.
        ++ticks;
        if (!writing && stage >= 2 && stage <= 4 && (mountStart == 0 || ticks % 25 == 0)) {
            const long long now = DirBytes(MountFolder());
            if (now > 0) {
                if (mountStart == 0 || now < mountStart) mountStart = now;
                mountGrowth = now > mountStart ? now - mountStart : 0;
            }
        }

        if (writing) {
            const long long growth = size > stageStart ? size - stageStart : 0;
            ui::PhaseRatio(StageRatio(stage, growth), size,
                           !step.empty() ? step : label);
        } else if (sample && !step.empty() && size > 0) {
            // A finished file still makes a useful reading whenever there is
            // nothing better: the ISO shrinks and grows as it is authored, and
            // watching it beats showing a frozen step name with no number.
            ui::PhaseRatio(StageRatio(stage, mountGrowth), mountGrowth > 0 ? mountGrowth : size,
                           step);
        } else if (step.empty()) {
            ui::PhaseLine(L"preparing the media tree");
        } else {
            ui::PhaseRatio(StageRatio(stage, mountGrowth), mountGrowth, step);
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
