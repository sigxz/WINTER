#include "iso/iso_build.h"

#include <windows.h>

#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>

#include "core/fs.h"
#include "core/log.h"
#include "core/paths.h"
#include "core/proc.h"
#include "core/text.h"
#include "image/debloat.h"
#include "iso/uup_convert.h"

namespace winter::isobuild {
namespace {

std::wstring ToolDir(std::string& error) {
    const std::wstring root = uup::EnsureConverter(error);
    if (root.empty()) return std::wstring();
    return paths::Join(root, L"bin");
}

std::wstring Tool(const std::wstring& dir, const wchar_t* name, std::string& error) {
    const std::wstring exe = paths::Join(dir, name);
    if (!fs::FileExists(exe)) {
        error = std::string("the converter folder has no ") + text::Narrow(name);
        return std::wstring();
    }
    return exe;
}

void Stage(const wchar_t* text, Notify notify, void* ctx) {
    if (notify) notify(text, ctx);
}

// 7-Zip extraction of a whole ISO. Its progress lines are not parseable per
// entry, so the stage itself is the unit of feedback.
bool UnpackIso(const std::wstring& sevenZip, const std::wstring& iso, const std::wstring& outDir,
               std::string& error) {
    const std::vector<std::wstring> args = {L"x", L"-y", L"-bd", L"-bso0", L"-bsp0", iso,
                                            L"-o" + outDir};
    const proc::Result result = proc::Run(sevenZip, args, std::wstring(), true);
    if (result.exitCode != 0) {
        error = text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 8));
        return false;
    }
    return true;
}

// Captures the serviced tree exactly as it stands in the mount folder. Capture
// is a plain filesystem read, so it works whether or not DISM would still
// consider the base image editable.
bool CaptureMount(const std::wstring& wimlib, const std::wstring& mountDir,
                  const std::wstring& target, const wchar_t* name, const wchar_t* desc,
                  std::string& error) {
    // wimlib takes the name and description as positionals after the target
    // file; they are not options.
    const std::vector<std::wstring> args = {
        L"capture", mountDir, target, name, desc,
        L"--compress=LZX",
        L"--check",
        L"--threads=0",   // 0 means one per core
        L"--boot",
    };
    const proc::Result result = proc::Run(wimlib, args, std::wstring(), true);
    if (result.exitCode != 0) {
        error = text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 8));
        return false;
    }
    return fs::FileExists(target);
}

// Converts the captured .wim into the layout the chosen mode calls for. The
// source .wim is removed afterwards so a 6 GB image is never held twice.
bool ApplyMode(const std::wstring& wimlib, const std::wstring& wim, const std::wstring& sourcesDir,
               const Options& options, std::string& error) {
    if (options.mode == ImageMode::Keep) return true;

    if (options.mode == ImageMode::Esd) {
        const std::wstring esd = paths::Join(sourcesDir, L"install.esd");
        const std::vector<std::wstring> args = {
            L"export",      wim, L"1", esd,
            L"--compress=LZMS",
            L"--solid",     L"--check",
            L"--threads=0",
        };
        const proc::Result result = proc::Run(wimlib, args, std::wstring(), true);
        if (result.exitCode != 0) {
            error = text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 8));
            return false;
        }
        fs::RemoveFile(wim);
        return fs::FileExists(esd);
    }

    // Split mode. wimlib writes install.swm, install2.swm, ... which is exactly
    // the naming setup expects to find beside a missing install.wim.
    const std::wstring first = paths::Join(sourcesDir, L"install.swm");
    const std::vector<std::wstring> args = {
        L"split", wim, first, std::to_wstring(options.partMb), L"--check",
    };
    const proc::Result result = proc::Run(wimlib, args, std::wstring(), true);
    if (result.exitCode != 0) {
        error = text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 8));
        return false;
    }
    fs::RemoveFile(wim);
    return fs::FileExists(first);
}

// Boot sector and boot catalogue files, matched to what the source media has.
// A media tree without them still images fine, it just will not boot.
struct BootFiles {
    std::wstring bootImage;    // etfsboot.com, BIOS El Torito
    std::wstring efiImage;     // efisys.bin, UEFI El Torito
    bool hasBios = false;
    bool hasEfi = false;
};

BootFiles FindBoot(const std::wstring& root) {
    BootFiles out;
    const wchar_t* bios[] = {L"boot\\etfsboot.com"};
    const wchar_t* efi[] = {L"efi\\microsoft\\boot\\efisys.bin",
                            L"efi\\microsoft\\boot\\efisys_noprompt.bin",
                            L"boot\\efisys.bin"};
    for (const wchar_t* rel : bios) {
        const std::wstring path = paths::Join(root, rel);
        if (fs::FileExists(path)) {
            out.bootImage = path;
            out.hasBios = true;
            break;
        }
    }
    for (const wchar_t* rel : efi) {
        const std::wstring path = paths::Join(root, rel);
        if (fs::FileExists(path)) {
            out.efiImage = path;
            out.hasEfi = true;
            break;
        }
    }
    return out;
}

// UDF-only media with both El Torito loaders, which is the same shape
// Microsoft's own images use. The single documented multi-boot switch is used
// rather than assembling separate -b/-p flags, because the two entry forms
// cannot be combined.
bool ImageIt(const std::wstring& cdimage, const std::wstring& root, const std::wstring& target,
             const BootFiles& boot, const std::wstring& label, std::string& error) {
    std::vector<std::wstring> args = {L"-m", L"-o", L"-u2", L"-udfver102", L"-h"};

    if (boot.hasBios && boot.hasEfi) {
        args.push_back(L"-bootdata:2#p0,e,b" + boot.bootImage + L"#pEF,e,b" + boot.efiImage);
    } else if (boot.hasBios) {
        args.push_back(L"-bootdata:1#p0,e,b" + boot.bootImage);
    } else if (boot.hasEfi) {
        args.push_back(L"-bootdata:1#pEF,e,b" + boot.efiImage);
    }
    if (!label.empty()) args.push_back(L"-l" + label);
    args.push_back(root);
    args.push_back(target);

    const proc::Result result = proc::Run(cdimage, args, std::wstring(), true);
    if (result.exitCode != 0) {
        error = text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 8));
        return false;
    }
    return fs::FileExists(target);
}

// Volume labels are uppercase, at most 32 characters, and tolerate no spaces in
// practice on some firmware, so anything else is folded to an underscore.
std::wstring MakeLabel(const std::wstring& raw) {
    std::wstring out;
    for (wchar_t c : raw) {
        if (c == L' ' || c == L'-' || c == L'.') {
            if (!out.empty() && out.back() != L'_') out.push_back(L'_');
        } else if ((c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') ||
                   (c >= L'a' && c <= L'z')) {
            out.push_back((wchar_t)towupper(c));
        }
        if (out.size() >= 32) break;
    }
    while (!out.empty() && out.back() == L'_') out.pop_back();
    return out.empty() ? std::wstring(L"WINTER") : out;
}

// True when a 7-Zip listing line names this media path. The listing uses the
// archive's own separators, so both are accepted.
bool Lists(const std::string& lowerListing, const char* path) {
    std::string a(path);
    std::replace(a.begin(), a.end(), '/', '\\');
    if (lowerListing.find(a) != std::string::npos) return true;
    std::replace(a.begin(), a.end(), '\\', '/');
    return lowerListing.find(a) != std::string::npos;
}

// ASCII-only trim, for text that came back from a tool rather than the console.
std::string TrimAscii(const std::string& s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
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

}  // namespace

std::wstring StagingDir() { return paths::Join(paths::Iso(), L"WINTER-BUILD"); }

bool UnpackMedia(const std::wstring& mediaIso, const std::wstring& outDir, std::string& error) {
    std::string toolError;
    const std::wstring tools = ToolDir(toolError);
    if (tools.empty()) {
        error = toolError;
        return false;
    }
    const std::wstring sevenZip = Tool(tools, L"7z.exe", toolError);
    if (sevenZip.empty()) {
        error = toolError;
        return false;
    }
    paths::Ensure(outDir);
    return UnpackIso(sevenZip, mediaIso, outDir, error);
}

bool CaptureMedia(const std::wstring& mountDir, const std::wstring& target,
                  const Options& options, std::string& error) {
    // A capture only means anything if the mount really holds Windows. A mount
    // that failed part way, or one whose folder was emptied underneath DISM,
    // still has a directory tree but no kernel, and capturing it produces a
    // few-hundred-megabyte "image" that installs nothing. Checking the two
    // files an image cannot exist without costs milliseconds.
    if (!fs::FileExists(paths::Join(mountDir, L"Windows\\System32\\ntoskrnl.exe"))) {
        error = "the mount has no Windows\\System32\\ntoskrnl.exe, so it is not a bootable image";
        return false;
    }
    if (!fs::FileExists(paths::Join(mountDir, L"Windows\\System32\\winload.exe")) &&
        !fs::FileExists(paths::Join(mountDir, L"Windows\\System32\\winload.efi"))) {
        error = "the mount has no Windows loader, so the image would not boot";
        return false;
    }

    std::string toolError;
    const std::wstring tools = ToolDir(toolError);
    if (tools.empty()) {
        error = toolError;
        return false;
    }
    const std::wstring wimlib = Tool(tools, L"wimlib-imagex.exe", toolError);
    if (wimlib.empty()) {
        error = toolError;
        return false;
    }

    // The captured image keeps the name and description of the image that was
    // mounted. wimlib rejects an empty name, so the neutral default stands in
    // when the mount was resumed from recovery and no index table was read.
    const std::wstring name = options.imageName.empty() ? L"Windows" : options.imageName;
    const std::wstring desc = options.imageDesc.empty() ? name : options.imageDesc;
    return CaptureMount(wimlib, mountDir, target, name.c_str(), desc.c_str(), error);
}

// Exports the serviced image straight from the file it was mounted from.
//
// A DISM mount folder is a tree of sparse files: the data lives in the backing
// image, and the folder mostly records where each hole belongs. Capturing that
// folder therefore copies the holes and produces a wim the size of the empty
// space. Exporting reads the image itself, so the result carries every byte
// that was ever serviced into it.
bool ExportMedia(const std::wstring& imageFile, int index, const std::wstring& target,
                 std::string& error) {
    if (!fs::FileExists(imageFile)) {
        error = "the image this mount came from is no longer on disk";
        return false;
    }

    std::string toolError;
    const std::wstring tools = ToolDir(toolError);
    if (tools.empty()) {
        error = toolError;
        return false;
    }
    const std::wstring wimlib = Tool(tools, L"wimlib-imagex.exe", toolError);
    if (wimlib.empty()) {
        error = toolError;
        return false;
    }

    fs::RemoveFile(target);
    // `all` keeps every index the source carries, which is what setup expects
    // from retail media. A single-index source exports identically either way.
    const std::vector<std::wstring> args = {
        L"export", imageFile, L"all", target,
        L"--compress=LZX",
        L"--check",
        L"--threads=0",
    };
    (void)index;
    log::Step(L"usb: export image", 0, imageFile);
    const proc::Result result = proc::Run(wimlib, args, std::wstring(), true);
    if (result.exitCode != 0) {
        error = text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 8));
        log::Step(L"usb: export image", 1, imageFile);
        return false;
    }
    if (!fs::FileExists(target)) {
        error = "the export produced no image";
        return false;
    }
    log::Step(L"usb: export image", 0, text::HumanBytes(fs::Size(target)));
    return true;
}

// Deletes whole paths from an image file.
//
// The live mount is the wrong place for this. DISM keeps every serviced file
// open, so DeleteFileW answers access denied for all of them, and a debloat run
// that reported nine leftovers could not remove a single one. The image file
// itself carries no such lock, and wimlib rewrites it in one pass.
//
// Each path is checked before it is deleted, because wimlib stops the whole
// batch at the first path that is not there. A trimmed image that never carried
// one of these is clean, not broken, so an absent path is skipped quietly.
bool StripImagePaths(const std::wstring& imageFile, const std::vector<std::wstring>& imagePaths,
                     std::vector<std::wstring>& removed, std::vector<std::wstring>& failed,
                     std::string& error) {
    removed.clear();
    failed.clear();

    if (!fs::FileExists(imageFile)) {
        error = "the image file is gone";
        return false;
    }

    std::string toolError;
    const std::wstring tools = ToolDir(toolError);
    if (tools.empty()) {
        error = toolError;
        return false;
    }
    const std::wstring wimlib = Tool(tools, L"wimlib-imagex.exe", toolError);
    if (wimlib.empty()) {
        error = toolError;
        return false;
    }

    // One update call per path. A batch through stdin is faster, but it cannot
    // say which path failed and stops at the first one, which would leave the
    // rest of a real removal undone because of a path that was never there.
    for (const std::wstring& path : imagePaths) {
        std::wstring probe = L"--path=\\";
        probe += path;

        const std::vector<std::wstring> present = {L"dir", imageFile, L"1", probe};
        const proc::Result found = proc::Run(wimlib, present, std::wstring(), true);
        if (found.exitCode != 0) continue;  // not in this image: nothing to remove

        std::wstring slashed = path;
        for (wchar_t& c : slashed) {
            if (c == L'\\') c = L'/';
        }
        // wimlib parses the update command on whitespace. A path with spaces
        // (the Start Menu shortcuts) has to be quoted, or wimlib reads the rest
        // of the path as extra arguments and the delete fails.
        std::wstring command = L"--command=delete --recursive ";
        const bool quoted = slashed.find_first_of(L" \t") != std::wstring::npos;
        if (quoted) command += L'"';
        command += L'/';
        command += slashed;
        if (quoted) command += L'"';

        const std::vector<std::wstring> args = {L"update", imageFile, command, L"--check"};
        const proc::Result result = proc::Run(wimlib, args, std::wstring(), true);
        if (result.exitCode != 0) {
            failed.push_back(path);
            log::Step(L"debloat: strip " + path, result.exitCode,
                      text::Widen(text::Narrow(proc::ErrorTail(result.stdoutText +
                                                               result.stderrText, 4))));
            continue;
        }

        // Read back instead of assuming: a delete that reported success and
        // left the path behind would make every later run look clean.
        const proc::Result after = proc::Run(wimlib, present, std::wstring(), true);
        if (after.exitCode == 0) {
            failed.push_back(path);
            log::Step(L"debloat: strip " + path, 1, L"path survived the delete");
            continue;
        }

        removed.push_back(path);
        log::Step(L"debloat: strip " + path, 0, imageFile);
    }

    return failed.empty();
}

Preflight Inspect(const std::wstring& mediaIso) {
    Preflight out;
    if (!fs::FileExists(mediaIso)) {
        out.error = "the source media ISO is gone";
        return out;
    }

    std::string error;
    const std::wstring tools = ToolDir(error);
    if (tools.empty()) {
        out.error = error;
        return out;
    }
    const std::wstring sevenZip = Tool(tools, L"7z.exe", error);
    if (sevenZip.empty()) {
        out.error = error;
        return out;
    }

    out.bytes = fs::Size(mediaIso);

    // Listing only: 7-Zip reads the file table, not the payload, so this costs
    // seconds even on an 8 GB image.
    const proc::Result result = proc::Run(sevenZip, {L"l", mediaIso}, std::wstring(), true);
    if (result.exitCode != 0) {
        out.error = "cannot read the ISO: " +
                    text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 6));
        return out;
    }

    const std::string listing = text::Lower(result.stdoutText);
    out.hasBios = Lists(listing, "boot\\etfsboot.com");
    out.hasEfi = Lists(listing, "efi\\microsoft\\boot\\efisys.bin") ||
                 Lists(listing, "efi\\microsoft\\boot\\efisys_noprompt.bin") ||
                 Lists(listing, "boot\\efisys.bin");
    const bool hasBootWim = Lists(listing, "sources\\boot.wim");
    const bool hasBootMgr = Lists(listing, "bootmgr");
    out.hasSetup = hasBootWim && hasBootMgr;

    if (Lists(listing, "sources\\install.esd")) {
        out.image = SourceImage::Esd;
    } else if (Lists(listing, "sources\\install.swm")) {
        out.image = SourceImage::Swm;
    } else if (Lists(listing, "sources\\install.wim")) {
        out.image = SourceImage::Wim;
    }

    // The archive's own volume label, printed as "Label = ..." in the header
    // block 7-Zip writes above the file table.
    for (const std::string& raw : Lines(result.stdoutText)) {
        const size_t eq = raw.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = text::Lower(TrimAscii(raw.substr(0, eq)));
        if (key != "label") continue;
        out.label = text::Widen(TrimAscii(raw.substr(eq + 1)));
        break;
    }

    if (!out.hasSetup) {
        out.error = "that ISO is not Windows setup media: it has no bootmgr or sources\\boot.wim";
        return out;
    }
    if (!out.hasBios && !out.hasEfi) {
        out.error = "that ISO carries no boot sectors, so the built image could not boot";
        return out;
    }

    out.ok = true;
    return out;
}

long long RequiredSpace(long long mediaBytes) {
    if (mediaBytes <= 0) return 0;
    // The unpacked tree and the captured image overlap with the finished ISO,
    // but never all three fully. 2.6x the source is the conservative ceiling.
    return mediaBytes * 13 / 5;
}

Result Build(const std::wstring& mediaIso, const std::wstring& mountDir,
             const Options& options, Notify notify, void* ctx) {
    Result outcome;

    if (!fs::DirExists(mountDir)) {
        outcome.tail = "the mount folder no longer exists";
        return outcome;
    }
    if (!fs::FileExists(mediaIso)) {
        outcome.tail = "the source media ISO is gone";
        return outcome;
    }

    std::string error;
    const std::wstring tools = ToolDir(error);
    if (tools.empty()) {
        outcome.tail = error;
        return outcome;
    }
    const std::wstring sevenZip = Tool(tools, L"7z.exe", error);
    const std::wstring wimlib = Tool(tools, L"wimlib-imagex.exe", error);
    const std::wstring cdimage = Tool(tools, L"cdimage.exe", error);
    if (sevenZip.empty() || wimlib.empty() || cdimage.empty()) {
        outcome.tail = error;
        return outcome;
    }

    // Free space is checked against the staging volume before anything is
    // unpacked: running out halfway through leaves a tree that looks like a
    // build in progress and reads as a broken image on the next attempt.
    const long long need = RequiredSpace(fs::Size(mediaIso));
    const long long have = fs::FreeSpace(paths::Iso());
    if (need > 0 && have < need) {
        outcome.tail = text::Narrow(text::Format(
            L"not enough free space: the build needs about %s and %s is free",
            text::HumanBytes(need).c_str(), text::HumanBytes(have).c_str()));
        return outcome;
    }

    // A cancelled or killed build must never leave a half tree that the next
    // attempt silently images, so staging starts empty every time.
    const std::wstring stage = StagingDir();
    fs::RemoveTree(stage);
    const std::wstring root = paths::Join(stage, L"media");
    paths::Ensure(root);

    Stage(L"unpacking the source media", notify, ctx);
    log::Step(L"build: unpack media", 0, mediaIso);
    if (!UnpackIso(sevenZip, mediaIso, root, error)) {
        outcome.tail = "could not unpack the source media: " + error;
        log::Step(L"build: unpack", 1, text::Widen(error));
        fs::RemoveTree(stage);
        return outcome;
    }

    // The media tree ships the image it was built with. It has to go before the
    // serviced tree is written, or the old image would win on name and the ISO
    // would silently contain unserviced Windows.
    const std::wstring sourcesDir = paths::Join(root, L"sources");
    if (!fs::DirExists(sourcesDir)) {
        outcome.tail = "the source media has no sources folder";
        fs::RemoveTree(stage);
        return outcome;
    }
    for (const std::wstring& name : fs::ListFiles(sourcesDir)) {
        const std::wstring lower = text::Widen(text::Lower(text::Narrow(name)));
        if (lower == L"install.wim" || lower == L"install.esd" || lower == L"install.swm" ||
            (lower.rfind(L"install", 0) == 0 && lower.find(L".swm") != std::wstring::npos)) {
            fs::RemoveFile(paths::Join(sourcesDir, name));
        }
    }

    Stage(L"capturing the serviced image", notify, ctx);
    log::Step(L"build: capture mount", 0, mountDir);
    // The captured image keeps the name and description of the image that was
    // mounted, so the finished media still says which edition it holds. wimlib
    // rejects an empty name, so the neutral default stands in when the mount was
    // resumed from recovery and no index table was read.
    const std::wstring imageName = options.imageName.empty() ? L"Windows" : options.imageName;
    const std::wstring imageDesc = options.imageDesc.empty() ? imageName : options.imageDesc;

    const std::wstring wimPath = paths::Join(sourcesDir, L"install.wim");
    if (!CaptureMount(wimlib, mountDir, wimPath, imageName.c_str(), imageDesc.c_str(), error)) {
        outcome.tail = "could not capture the serviced image: " + error;
        log::Step(L"build: capture", 1, text::Widen(error));
        fs::RemoveTree(stage);
        return outcome;
    }

    // The same leftovers the stick strips. A build is often made from an image
    // that was never written to a stick, so it cannot rely on the save having
    // cleaned things up.
    {
        std::vector<std::wstring> paths;
        for (const debloat::Leftover& leftover : debloat::LeftoverTargets()) {
            paths.push_back(leftover.path);
        }
        // OneDrive's installer is stripped unconditionally, exactly as the save
        // and the stick do: a build made from an image that was never written
        // to a stick would otherwise carry a copy OOBE runs on first sign in.
        for (const debloat::Leftover& leftover : debloat::OneDriveTargets()) {
            paths.push_back(leftover.path);
        }
        std::vector<std::wstring> removed;
        std::vector<std::wstring> failed;
        std::string stripError;
        if (!StripImagePaths(wimPath, paths, removed, failed, stripError)) {
            outcome.tail = "could not clear the app leftovers: " + stripError;
            log::Step(L"build: strip", 1, text::Widen(stripError));
            fs::RemoveTree(stage);
            return outcome;
        }
    }

    Stage(L"preparing the installation image", notify, ctx);
    if (!ApplyMode(wimlib, wimPath, sourcesDir, options, error)) {
        outcome.tail = "could not prepare the installation image: " + error;
        log::Step(L"build: image mode", 1, text::Widen(error));
        fs::RemoveTree(stage);
        return outcome;
    }

    const BootFiles boot = FindBoot(root);
    if (!boot.hasBios && !boot.hasEfi) {
        log::Warn(L"build: the source media carries no boot sectors, the ISO will not boot");
    }

    Stage(L"writing the ISO", notify, ctx);
    log::Step(L"build: image media", 0, root);
    const std::wstring label = MakeLabel(options.label);
    const std::wstring iso = paths::Join(stage, L"WINTER.iso");
    // cdimage refuses to overwrite and appends nothing useful if it does, so a
    // stale target is removed rather than trusted.
    fs::RemoveFile(iso);
    if (!ImageIt(cdimage, root, iso, boot, label, error)) {
        outcome.tail = "could not image the media: " + error;
        log::Step(L"build: image", 1, text::Widen(error));
        fs::RemoveTree(stage);
        return outcome;
    }

    outcome.bytes = fs::Size(iso);

    // Only the finished ISO reaches the folder holding WINTER.exe, through the
    // same temp-then-rename path every other deliverable uses.
    const std::wstring name = label + L".iso";
    const std::wstring destination = paths::Join(paths::Iso(), name);
    const std::wstring moving = destination + L".moving";
    fs::RemoveFile(moving);
    if (!fs::MoveOverwrite(iso, moving) || !fs::Rename(moving, destination)) {
        fs::RemoveFile(moving);
        outcome.tail = "the ISO was built but could not be moved into the images folder";
        log::Step(L"build: move", 1, destination);
        return outcome;
    }

    fs::RemoveTree(stage);

    outcome.ok = true;
    outcome.isoPath = destination;
    log::Step(L"build: iso", 0, destination);
    return outcome;
}

}  // namespace winter::isobuild
