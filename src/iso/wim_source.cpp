#include "iso/wim_source.h"

#include <windows.h>

#include <algorithm>
#include <cstdlib>

#include "core/fs.h"
#include "core/log.h"
#include "core/paths.h"
#include "core/proc.h"
#include "core/text.h"
#include "iso/uup_convert.h"

namespace winter::image {
namespace {

// Both tools come from the converter archive: wimlib reads the image, 7-Zip
// reads an ISO's filesystem. Neither needs installing anywhere.
std::wstring ConverterExe(const wchar_t* relative, const wchar_t* hint, std::string& error) {
    const std::wstring root = uup::EnsureConverter(error);
    if (root.empty()) return std::wstring();
    const std::wstring exe = paths::Join(root, relative);
    if (!fs::FileExists(exe)) {
        error = std::string("the converter folder has no ") + text::Narrow(hint);
        return std::wstring();
    }
    return exe;
}

std::wstring Wimlib(std::string& error) {
    return ConverterExe(L"bin\\wimlib-imagex.exe", L"wimlib-imagex.exe", error);
}

std::wstring SevenZip(std::string& error) {
    return ConverterExe(L"bin\\7z.exe", L"7z.exe", error);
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

bool EndsWithI(const std::wstring& s, const wchar_t* suffix) {
    const size_t n = wcslen(suffix);
    return s.size() >= n && _wcsicmp(s.c_str() + s.size() - n, suffix) == 0;
}

// Pulls one member out of the ISO. Returns false and fills `error` with 7-Zip's
// own tail so a wrong path inside the image is diagnosable.
bool UnpackFromIso(const std::wstring& sevenZip, const std::wstring& iso, const wchar_t* member,
                   const std::wstring& outDir, std::string& error) {
    const std::wstring name = std::wstring(member);
    const std::vector<std::wstring> args = {
        L"e", L"-y", L"-bd", L"-bso0", L"-bsp0",
        iso,
        L"-o" + outDir,
        L"sources/" + name,
    };
    const proc::Result result = proc::Run(sevenZip, args, std::wstring(), true);
    if (result.exitCode != 0) {
        error = text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 6));
        return false;
    }
    return fs::FileExists(paths::Join(outDir, name));
}

// A staging folder that is genuinely empty.
//
// output\fromiso is reused between runs, but an image mounted from it in an
// earlier session still holds install.esd open, and Windows then refuses to
// delete the folder. Reporting that as "the ISO holds no install.esd" blamed
// the picked file for a workspace lock, so a held folder now steps aside and
// the unpack continues in fromiso-2, fromiso-3 and so on.
std::wstring FreshStaging(std::string& error) {
    for (int attempt = 1; attempt <= 9; ++attempt) {
        const std::wstring name =
            attempt == 1 ? std::wstring(L"fromiso") : L"fromiso-" + std::to_wstring(attempt);
        const std::wstring stage = paths::Join(paths::Output(), name);

        if (fs::DirExists(stage)) {
            fs::RemoveTree(stage);
            if (fs::DirExists(stage)) {
                log::Warn(L"mount: staging folder is held open, stepping past " + stage);
                continue;
            }
        }

        paths::Ensure(stage);
        if (fs::DirExists(stage)) return stage;
    }

    error = "every staging folder under output is held open, most likely by an image "
            "still mounted from an earlier run";
    return std::wstring();
}

}  // namespace

bool IsImageFile(const std::wstring& path) {
    return EndsWithI(path, L".wim") || EndsWithI(path, L".esd") || EndsWithI(path, L".swm") ||
           EndsWithI(path, L".iso");
}

std::vector<std::wstring> FindImages(const std::wstring& folder) {
    std::vector<std::wstring> out;
    if (!fs::DirExists(folder)) return out;

    // A media tree keeps the image in sources\; an .iso sits at the root.
    const std::wstring sources = paths::Join(folder, L"sources");
    for (const std::wstring& name : fs::ListFiles(sources)) {
        if (EndsWithI(name, L".wim") || EndsWithI(name, L".esd")) {
            out.push_back(paths::Join(sources, name));
        }
    }
    for (const std::wstring& name : fs::ListFiles(folder)) {
        if (EndsWithI(name, L".wim") || EndsWithI(name, L".esd") || EndsWithI(name, L".iso")) {
            out.push_back(paths::Join(folder, name));
        }
    }

    std::sort(out.begin(), out.end());
    return out;
}

std::wstring ResolveForMount(const std::wstring& picked, std::string& error) {
    if (!fs::FileExists(picked)) {
        error = "that file does not exist";
        return std::wstring();
    }

    // Anything DISM reads directly is handed over untouched.
    if (!EndsWithI(picked, L".iso")) return picked;

    // An ISO is only a container: the install image lives in sources\ inside it.
    const std::wstring sevenZip = SevenZip(error);
    if (sevenZip.empty()) return std::wstring();

    const std::wstring stage = FreshStaging(error);
    if (stage.empty()) {
        // Nothing was unpacked and nothing was deleted: the picked ISO was never
        // read. Saying "the ISO holds no install.esd" here blamed the file for a
        // workspace lock, which is what made this look like a broken image.
        log::Step(L"mount: iso staging", 1, text::Widen(error));
        error = "a staged image from an earlier run is still in use, so the ISO was not "
                "unpacked. Unmount that image and try again.\n" + error;
        return std::wstring();
    }

    log::Step(L"mount: unpacking " + picked, 0, L"");

    // Both names are always tried, so a miss on the first one is routine on
    // media that ships the other: official media carry install.esd, a tree this
    // tool built carries install.wim. Only the second miss is a real failure, and
    // it is the only one that must not look like an innocent probe in the log.
    if (UnpackFromIso(sevenZip, picked, L"install.esd", stage, error)) {
        const std::wstring result = paths::Join(stage, L"install.esd");
        log::Step(L"mount: iso unpacked", 0, result);
        return result;
    }

    log::Info(L"mount: iso esd  absent, trying wim");
    if (!UnpackFromIso(sevenZip, picked, L"install.wim", stage, error)) {
        log::Step(L"mount: iso image", 1, text::Widen(error));
        fs::RemoveTree(stage);
        error = "the ISO holds no sources\\install.esd or sources\\install.wim (" + error + ")";
        return std::wstring();
    }

    const std::wstring result = paths::Join(stage, L"install.wim");
    log::Step(L"mount: iso unpacked", 0, result);
    return result;
}

bool ListIndexes(const std::wstring& image, std::vector<Index>& out, std::string& error) {
    out.clear();

    const std::wstring tool = Wimlib(error);
    if (tool.empty()) return false;

    const std::vector<std::wstring> args = {L"info", image};
    const proc::Result result = proc::Run(tool, args, std::wstring(), true);
    if (result.exitCode != 0) {
        error = text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 8));
        return false;
    }

    // Layout of one image block:
    //   Index:                1
    //   Name:                 Windows 11 Pro
    //   Description:          Windows 11 Pro
    //   Size:                 16 000 000 000 bytes
    Index current;
    auto flush = [&]() {
        if (current.number > 0) out.push_back(current);
        current = Index();
    };

    for (const std::string& raw : Lines(result.stdoutText)) {
        const std::string line = Trim(raw);
        if (line.compare(0, 6, "Index:") == 0 && line.size() > 6) {
            flush();
            current.number = (int)strtol(Trim(line.substr(6)).c_str(), nullptr, 10);
        } else if (line.compare(0, 5, "Name:") == 0) {
            current.name = Trim(line.substr(5));
        } else if (line.compare(0, 12, "Description:") == 0) {
            current.description = Trim(line.substr(12));
        } else if (line.compare(0, 5, "Size:") == 0) {
            std::string digits;
            for (char c : line.substr(5)) {
                if (c >= '0' && c <= '9') digits.push_back(c);
            }
            current.size = strtoll(digits.c_str(), nullptr, 10);
        }
    }
    flush();

    if (out.empty()) {
        error = "wimlib returned no image indexes";
        return false;
    }
    return true;
}

}  // namespace winter::image
