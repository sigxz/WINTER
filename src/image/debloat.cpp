#include "image/debloat.h"

#include <windows.h>
#include <aclapi.h>

#include <algorithm>
#include <map>
#include <set>

#include "core/fs.h"
#include "core/log.h"
#include "core/proc.h"
#include "core/text.h"

namespace winter::debloat {
namespace {

std::wstring DismExe() {
    wchar_t buffer[MAX_PATH] = {};
    if (GetSystemDirectoryW(buffer, MAX_PATH) == 0) return L"C:\\Windows\\system32\\Dism.exe";
    return std::wstring(buffer) + L"\\Dism.exe";
}

// /English keeps the field names stable whatever the machine's UI language is,
// so the parser below never has to know a translation.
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

std::string Lower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    return s;
}

bool Contains(const std::string& hay, const char* needle) {
    return Lower(hay).find(Lower(needle)) != std::string::npos;
}

bool Begins(const std::string& hay, const char* needle) {
    return Lower(hay).rfind(Lower(needle), 0) == 0;
}

bool AnyBegins(const std::string& hay, const char* const* names, size_t count) {
    const std::string lower = Lower(hay);
    for (size_t i = 0; i < count; ++i) {
        if (lower.rfind(Lower(names[i]), 0) == 0) return true;
    }
    return false;
}

bool AnyContains(const std::string& hay, const char* const* names, size_t count) {
    const std::string lower = Lower(hay);
    for (size_t i = 0; i < count; ++i) {
        if (lower.find(Lower(names[i])) != std::string::npos) return true;
    }
    return false;
}

template <size_t N>
bool AnyBegins(const std::string& hay, const char* const (&names)[N]) {
    return AnyBegins(hay, names, N);
}

template <size_t N>
bool AnyContains(const std::string& hay, const char* const (&names)[N]) {
    return AnyContains(hay, names, N);
}

// "Microsoft.WindowsCalculator_8wekyb3d8bbwe" -> "microsoft.windowscalculator".
// The publisher hash is what makes the same app appear as two packages when a
// version is staged, so comparisons ignore everything from the first underscore.
std::string AppStem(const std::string& packageName) {
    std::string stem = Lower(packageName);
    const size_t underscore = stem.find('_');
    if (underscore != std::string::npos) stem = stem.substr(0, underscore);
    return stem;
}

// ------------------------------ app rules ------------------------------

// Consumer content nobody depends on: the game shells, the feed apps, the
// third-party trials and the "help us improve Windows" tooling.
const char* const kSafeBloatApps[] = {
    "microsoft.xbox",
    "microsoft.gamingapp",
    "microsoft.microsoftsolitairecollection",
    "microsoft.bingnews",
    "microsoft.bingweather",
    "microsoft.bingfinance",
    "microsoft.bingsports",
    "microsoft.gethelp",
    "microsoft.getstarted",
    "microsoft.windowsfeedbackhub",
    "microsoft.zunemusic",
    "microsoft.zunevideo",
    "microsoft.windowscamera",
    "microsoft.windowscommunicationsapps",
    "microsoft.microsoftofficehub",
    "microsoft.outlookforwindows",
    "microsoftcorporationii.microsoftfamily",
    "microsoft.skypeapp",
    "microsoft.yourphone",
    "microsoft.microsoftpeople",
    "microsoft.windowsmaps",
    "microsoft.mixedreality.portal",
    "microsoft.549981c3f5f10",
    "microsoft.todos",
    "microsoft.windowsalarms",
    "microsoft.windowssoundrecorder",
    "microsoft.microsoft3dviewer",
    "microsoft.windowsholographic",
    "microsoft.screensketch",
    "microsoft.ppiprojection",
    "microsoft.windows.devhome",
    "microsoftwindows.crossdevice",
    "microsoft.spotifyab",
    "microsoft.netflix",
    "microsoft.tiktok",
    "microsoft.facebook",
    "microsoft.instagram",
    "microsoft.whatsapp",
    "microsoft.disney",
    "microsoft.linkedinforwindows",
    "clipchamp",
    "microsoft.office",
    "microsoft.screensketchapp",
};

// The floor: the shell and the plumbing Windows cannot start without. Only
// this survives the widest tier, so it has to stay genuinely minimal.
const char* const kCoreApps[] = {
    "microsoft.windows.shell",
    "microsoft.windows.core",
    "microsoft.windows.shell.experience",
    "microsoft.windows.start",
    "microsoft.windows.search",
    "microsoft.windowsexplorer",
    "microsoft.windows.immersivecontrolpanel",
    "microsoft.accountscontrol",
    "microsoft.creddialoghost",
    "microsoft.windows.cbspackage",
    "microsoft.windows.client",
};

// Shared runtimes. Removing one breaks every app built on it, so no tier ever
// touches them even though they are technically provisioned packages.
const char* const kRuntimeApps[] = {
    "microsoft.vclibs",
    "microsoft.net.native",
    "microsoft.netframework",
    "microsoft.ui.xaml",
    "microsoft.services.store",
    "microsoft.windowsappruntime",
    "microsoft.directx",
    "microsoft.services",
    "microsoft.windows.ui",
};

// OneDrive is not a normal app. Some images carry it as the provisioned appx
// Microsoft.OneDriveSync, others only as OneDriveSetup.exe copied into the
// system folders by OOBE, and a trimmed image carries neither. It is treated as
// its own item so that both forms are cleared the same way, and so a removal
// that only half applied can be run again.
bool IsOneDriveApp(const std::string& stem) { return Begins(stem, "microsoft.onedrivesync"); }

// Read from the mount, which is safe: this is a query, not a delete. The
// target list itself lives with the other leftovers, because the UI strips it
// from the saved image rather than deleting it here.
bool OneDrivePresent(const std::wstring& mountDir) {
    for (const Leftover& leftover : OneDriveTargets()) {
        if (fs::FileExists(mountDir + L"\\" + leftover.path)) return true;
    }
    return false;
}

// ---------------------------- package rules ----------------------------

// Packages that are pure legacy or optional payload, safe to drop by default.
const char* const kSafeBloatPackages[] = {
    "microsoft-windows-internetexplorer-optional",
    "microsoft-windows-internetexplorer",
    "microsoft-windows-quickassist",
    "microsoft-windows-stepsrecorder",
    "microsoft-windows-wordpad",
    "microsoft-windows-notepad",
    "microsoft-windows-paint",
    "microsoft-windows-wmplayer",
    "microsoft-windows-mediaplayer",
    "microsoft-windows-openssh",
    "microsoft-windows-telnet",
    "microsoft-windows-tftp",
    "microsoft-windows-msmq",
    "microsoft-windows-workfolders",
    "microsoft-windows-printing-xps",
    "microsoft-windows-xps",
    "microsoft-windows-smb1",
    "microsoft-windows-powershell-ise",
    "microsoft-windows-hello-face",
    "microsoft-windows-mixedreality",
    "microsoft-windows-holographic",
    "microsoft-windows-senseclient",
    "microsoft-windows-copilot",
    "microsoft-windows-ai",
};

// Never removed by a tier. Servicing stack, CBS, the component store and the
// shell core are what DISM refuses anyway, and what an image needs to boot.
const char* const kCorePackages[] = {
    "microsoft-windows-foundation",
    "microsoft-windows-servicingstack",
    "microsoft-windows-cbs",
    "microsoft-windows-sxs",
    "microsoft-windows-shell-core",
    "microsoft-windows-client-features",
    "microsoft-windows-client-foundation",
    "microsoft-windows-ntfs",
    "microsoft-windows-ntoskrnl",
    "microsoft-windows-drivers",
    "microsoft-windows-wow64",
    "microsoft-windows-setup",
    "microsoft-windows-winpe",
    "microsoft-windows-bootenvironment",
    "microsoft-windows-international",
    "microsoft-windows-fonts",
    "microsoft-windows-default-apps",
    "microsoft-windows-securestartup",
};

// Release identity: the update that turns the 26100 base into the release the
// image advertises (26H2), plus the version data it owns. Removing any of these
// leaves DisplayVersion at 26H2 in the image file, then CBS startup processing
// stages them away on first boot and the installed system falls back to 24H2.
// The update package itself is named only Package_for_KB<number>, so the owner
// is found from the version packages in the mounted image's CBS registry.
const char* const kReleaseIdentityMarkers[] = {
    "version-enablement",
    "version-ekb",
    "-ekb-",
    "displayversion-",
    "activeconfig-",
    "layer-data-versioninfo",
};

bool IsReleaseIdentityName(const std::string& name) {
    return AnyContains(name, kReleaseIdentityMarkers);
}

std::set<std::string> ReleaseIdentityPackages(const std::wstring& mountDir);

// Security and servicing: tier 2 keeps these, tier 1 keeps them too because
// removing them either breaks updates or weakens the image.
const char* const kSecurityPackages[] = {
    "microsoft-windows-defender",
    "microsoft-windows-sense",
    "microsoft-windows-secureboot",
    "microsoft-windows-tpm",
    "microsoft-windows-cryptography",
    "microsoft-windows-windowsupdate",
    "microsoft-windows-dism",
    "microsoft-windows-appx",
    "microsoft-windows-rollupfix",
    "microsoft-windows-cumulative",
    "microsoft-windows-ssu",
    "microsoft-windows-netfx",
    "microsoft-windows-nuget",
};

// ---------------------------- feature rules ----------------------------

// Optional capabilities most people never enable.
const char* const kSafeBloatFeatures[] = {
    "workfolders-client",
    "printing-xpsdocumentservices",
    "microsoftwindowspowershell-ise",
    "internet-explorer-optional",
    "msmq",
    "smb1protocol",
    "telnetclient",
    "tftpclient",
    "windowsserverbackup",
    "openssh-client",
    "smbdirect",
    "printing-printtoserver",
    "servicesfornfs",
    "internet-printing",
    "handwritingrecognition",
    "mathrecognizer",
    "wallpapers",
    "sounds",
    "ocr",
    "wpf-assemblies",
    "workfolders",
    "containers",
    "microsoft-defender-application-guard",
    "hyper-v",
    "vmhost",
    "windowssubsystemforlinux",
    "microsoft-windows-subsystem-linux",
    "sandbox",
    "containers-dism",
    "client-devices-shared",
    "iis",
    "msmq-services",
    "faxservice",
};

// Features that break login, networking or servicing if removed.
const char* const kCoreFeatures[] = {
    "netfx4",
    "netfx-4",
    "printing-foundation",
    "printing-printservice",
    "server-media-foundation",
    "microsoft-windows-defender",
};

bool IsAppCore(const std::string& stem) {
    return AnyBegins(stem, kRuntimeApps) || AnyBegins(stem, kCoreApps);
}

}  // namespace

// ------------------------------- labels -------------------------------

const wchar_t* CategoryName(Category category) {
    switch (category) {
        case Category::Packages: return L"Packages";
        case Category::Features: return L"Features";
        case Category::Apps:
        default: return L"Apps";
    }
}

// "Remove" for apps and packages, "Disable" for features: DISM cannot remove a
// feature at all, so the screens must not claim it does.
const wchar_t* ActionVerb(Category category) {
    return category == Category::Features ? L"Disable" : L"Remove";
}

const wchar_t* TierName(Category category, Tier tier) {
    switch (category) {
        case Category::Apps:
            switch (tier) {
                case Tier::One: return L"Safe debloat";
                case Tier::Two: return L"Remove everything except security";
                case Tier::Three: return L"Remove everything";
                case Tier::Four:
                default: return L"Custom";
            }
        case Category::Packages:
            switch (tier) {
                case Tier::One: return L"Safe packages";
                case Tier::Two: return L"Remove everything except security";
                case Tier::Three: return L"Remove everything";
                case Tier::Four:
                default: return L"Custom";
            }
        case Category::Features:
        default:
            switch (tier) {
                case Tier::One: return L"Safe features";
                case Tier::Two: return L"Disable everything except security";
                case Tier::Three: return L"Disable everything";
                case Tier::Four:
                default: return L"Custom";
            }
    }
}

const wchar_t* TierDetail(Category category, Tier tier) {
    switch (category) {
        case Category::Apps:
            switch (tier) {
                case Tier::One:
                    return L"Games, feeds, trials and feedback tools. The shell stays.";
                case Tier::Two:
                    return L"Every app in the image except core, security and App Installer.";
                case Tier::Three:
                    return L"Every app except the bare shell and runtimes Windows needs to boot.";
                case Tier::Four:
                default:
                    return L"You pick from the full list, one line per app.";
            }
        case Category::Packages:
            switch (tier) {
                case Tier::One:
                    return L"Legacy and optional payload only: IE, Media Player, XPS.";
                case Tier::Two:
                    return L"Every package DISM allows, apart from core, security and release identity; language and servicing packages are included.";
                case Tier::Three:
                    return L"Every package DISM allows, apart from the bare core Windows needs to boot.";
                case Tier::Four:
                default:
                    return L"You pick from the full package list.";
            }
        case Category::Features:
        default:
            switch (tier) {
                case Tier::One:
                    return L"Legacy services and add-ons most installs never use.";
                case Tier::Two:
                    return L"Every feature DISM allows, apart from the core ones.";
                case Tier::Three:
                    return L"Every feature DISM allows, apart from the bare core Windows needs to boot.";
                case Tier::Four:
                default:
                    return L"You pick from the full feature list.";
            }
    }
}

// ------------------------------ inventory ------------------------------

bool Inventory(Category category, const std::wstring& mountDir, std::vector<Item>& out,
               std::string& error) {
    out.clear();

    // A hive left attached by an earlier run keeps the mounted SOFTWARE file
    // open, and DISM answers "Error: 32" without naming it. Clearing them first
    // costs nothing when there are none.
    DetachStrayHives();

    std::vector<std::wstring> args = {L"/Image:" + mountDir};
    switch (category) {
        case Category::Apps:
            args.push_back(L"/Get-ProvisionedAppxPackages");
            break;
        case Category::Packages:
            args.push_back(L"/Get-Packages");
            break;
        case Category::Features:
            args.push_back(L"/Get-Features");
            break;
    }
    args.push_back(L"/Format:List");

    const proc::Result result = RunDism(args);
    if (result.exitCode != 0) {
        error = text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 8));
        if (error.empty()) error = "DISM could not read the image";
        log::Step(L"debloat: inventory", result.exitCode, text::Widen(error));
        return false;
    }

    // CBS stores the release identity packages as children of an update
    // package whose own name does not identify it. Read the mount's registry
    // before classifying packages so both the identity packages and their
    // top-level owner are treated as core.
    const std::set<std::string> releaseIdentity =
        category == Category::Packages ? ReleaseIdentityPackages(mountDir)
                                       : std::set<std::string>();

    // /Format:List emits one "Key : Value" pair per line and a blank line between
    // records, which is enough to rebuild each record without depending on the
    // table formatter's column widths.
    std::map<std::string, std::string> record;
    auto flush = [&]() {
        if (record.empty()) return;
        Item item;
        bool usable = false;

        switch (category) {
            case Category::Apps: {
                const auto name = record.find("PackageName");
                if (name != record.end() && !name->second.empty()) {
                    item.id = text::Widen(name->second);
                    const std::string stem = AppStem(name->second);
                    item.label = text::Widen(stem);
                    item.oneDrive = IsOneDriveApp(stem);
                    item.core = !item.oneDrive && IsAppCore(stem);
                    item.safeBloat = AnyBegins(stem, kSafeBloatApps);
                    item.security = Contains(stem, "sechealth") || Contains(stem, "defender");
                    // App Installer is winget. It is the one route back to a
                    // package the image no longer carries, so no tier removes
                    // it; Store goes with the rest of the consumer payload.
                    item.keep = Begins(stem, "microsoft.desktopappinstaller");
                    usable = true;
                }
            } break;

            case Category::Packages: {
                const auto identity = record.find("Package Identity");
                if (identity != record.end() && !identity->second.empty()) {
                    const std::string& name = identity->second;
                    item.id = text::Widen(name);
                    item.label = text::Widen(name);
                    std::string note;
                    const auto state = record.find("State");
                    if (state != record.end()) note = state->second;
                    const auto kind = record.find("Release Type");
                    if (kind != record.end()) {
                        if (!note.empty()) note += "  ";
                        note += kind->second;
                    }
                    item.note = text::Widen(note);

                    const bool foundational = Contains(note, "Foundational") ||
                                              Contains(note, "Language Pack");
                    const bool release = IsReleaseIdentityName(name) ||
                                         releaseIdentity.count(Lower(name)) != 0;
                    item.core = foundational || release || AnyBegins(name, kCorePackages);
                    item.security = AnyContains(name, kSecurityPackages);
                    item.safeBloat = AnyBegins(name, kSafeBloatPackages);

                    // Only a package the image actually installed can be
                    // removed. A staged package is payload that was laid down
                    // but never applied, so DISM answers 0x800f0805 for it and
                    // the run fills with failures that were never removable.
                    // The staged copies of an update sit next to the installed
                    // one, which is why the same name showed up twice.
                    const std::string stateText = state == record.end()
                                                      ? std::string("Installed")
                                                      : state->second;
                    const bool installed = !Contains(stateText, "Staged") &&
                                           !Contains(stateText, "Not Present") &&
                                           !Contains(stateText, "Uninstall Pending");
                    usable = !foundational && installed;
                }
            } break;

            case Category::Features: {
                const auto name = record.find("Feature Name");
                if (name != record.end() && !name->second.empty()) {
                    item.id = text::Widen(name->second);
                    item.label = text::Widen(name->second);
                    const auto state = record.find("State");
                    const std::string stateText = state == record.end() ? std::string("Unknown")
                                                                       : state->second;
                    item.note = text::Widen(stateText);
                    item.core = AnyBegins(name->second, kCoreFeatures);
                    item.safeBloat = AnyBegins(name->second, kSafeBloatFeatures);
                    // A feature already disabled has nothing to act on.
                    usable = !Contains(stateText, "Disabled");
                }
            } break;
        }

        if (usable && !item.id.empty()) out.push_back(std::move(item));
        record.clear();
    };

    for (const std::string& line : Lines(result.stdoutText)) {
        const std::string trimmed = Trim(line);
        if (trimmed.empty()) {
            flush();
            continue;
        }
        const size_t colon = trimmed.find(':');
        if (colon == std::string::npos) continue;
        record[Trim(trimmed.substr(0, colon))] = Trim(trimmed.substr(colon + 1));
    }
    flush();

    // An image that carries only the installer, with no provisioned appx, still
    // needs a way to remove OneDrive: it is offered as one synthetic row whose
    // id is empty, and Apply clears the binaries for it.
    if (category == Category::Apps && OneDrivePresent(mountDir)) {
        const bool listed = std::any_of(out.begin(), out.end(),
                                        [](const Item& item) { return item.oneDrive; });
        if (!listed) {
            Item item;
            item.label = L"onedrive (installer only)";
            item.note = L"setup binary";
            item.oneDrive = true;
            out.push_back(std::move(item));
        }
    }

    std::sort(out.begin(), out.end(), [](const Item& a, const Item& b) {
        return Lower(text::Narrow(a.label)) < Lower(text::Narrow(b.label));
    });

    log::Info(text::Format(L"debloat: inventory %s = %d items", CategoryName(category),
                           (int)out.size()));
    return true;
}

// -------------------------------- plan --------------------------------

std::vector<Item> Plan(Category category, Tier tier, const std::vector<Item>& present) {
    std::vector<Item> out;
    for (const Item& item : present) {
        if (item.core || item.keep) continue;

        bool take = false;
        switch (category) {
            case Category::Apps:
            case Category::Packages:
                // The ladder widens with each tier: known consumer payload,
                // then everything but security, then everything but the core.
                // `core` items were already skipped above, so tier 3 is the
                // widest net a rule may cast.
                switch (tier) {
                    case Tier::One: take = item.safeBloat; break;
                    case Tier::Two: take = item.oneDrive || !item.security; break;
                    case Tier::Three: take = true; break;
                    case Tier::Four:
                    default: take = false; break;  // custom: the user picks
                }
                break;
            case Category::Features:
                switch (tier) {
                    case Tier::One: take = item.safeBloat; break;
                    case Tier::Two: take = !item.security; break;
                    case Tier::Three: take = true; break;
                    case Tier::Four:
                    default: take = false; break;
                }
                break;
        }
        if (take) out.push_back(item);
    }
    return out;
}

// ----------------------------- selection -----------------------------

bool ParseSelection(const std::wstring& raw, size_t count, std::vector<size_t>& out,
                    std::wstring& error) {
    out.clear();
    const std::wstring text = text::Trim(raw);
    if (text.empty()) {
        error = L"Nothing was typed.";
        return false;
    }

    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && (text[i] == L' ' || text[i] == L',')) ++i;
        if (i >= text.size()) break;

        long long lo = 0;
        bool digits = false;
        while (i < text.size() && text[i] >= L'0' && text[i] <= L'9') {
            lo = lo * 10 + (text[i] - L'0');
            ++i;
            digits = true;
        }
        if (!digits) {
            error = L"Use numbers separated by commas, or a range such as 3-7.";
            return false;
        }

        long long hi = lo;
        if (i < text.size() && text[i] == L'-') {
            ++i;
            hi = 0;
            bool hiDigits = false;
            while (i < text.size() && text[i] >= L'0' && text[i] <= L'9') {
                hi = hi * 10 + (text[i] - L'0');
                ++i;
                hiDigits = true;
            }
            if (!hiDigits) {
                error = L"A range needs a number after the dash, as in 3-7.";
                return false;
            }
        }

        if (lo < 1 || hi < lo || (size_t)lo > count || (size_t)hi > count) {
            error = text::Format(L"Pick numbers between 1 and %d.", (int)count);
            return false;
        }
        for (long long n = lo; n <= hi; ++n) {
            const size_t index = (size_t)n - 1;
            if (std::find(out.begin(), out.end(), index) == out.end()) out.push_back(index);
        }
        while (i < text.size() && text[i] == L' ') ++i;
    }

    if (out.empty()) {
        error = L"Nothing was selected.";
        return false;
    }
    return true;
}

// ------------------------------- removal -------------------------------

bool Apply(Category category, const std::wstring& mountDir, const Item& item, std::string& error) {
    // OneDrive is cleared in two parts, and they are not interchangeable: the
    // provisioned appx stops it being staged for new profiles, and the setup
    // binaries in System32 are what OOBE re-runs on the first sign-in. An image
    // that carries only the binaries has no appx to remove, and DISM answers
    // 0x800f0805 for a package that is not there, so the call is skipped rather
    // than allowed to fail the item.
    std::wstring oneDriveDetail;
    if (item.oneDrive) {
        int found = 0;
        for (const Leftover& leftover : OneDriveTargets()) {
            if (fs::FileExists(mountDir + L"\\" + leftover.path)) ++found;
        }
        // Not deleted here on purpose: DISM keeps these files open, so the
        // delete would fail with access denied and fail the whole item. The
        // caller strips them from the image file when the mount is saved.
        oneDriveDetail = std::to_wstring(found) + L" binaries go with the image strip";
    }

    std::vector<std::wstring> args = {L"/Image:" + mountDir};
    switch (category) {
        case Category::Apps:
            if (item.oneDrive && item.id.empty()) {
                // Installer-only: nothing for DISM to do.
                log::Step(L"debloat: " + item.label, 0, oneDriveDetail);
                return true;
            }
            // Provisioned removal is what stops the app coming back for every
            // new profile; removing it from the mounted image's own users is a
            // separate step Windows does at first logon.
            args.push_back(L"/Remove-ProvisionedAppxPackage");
            args.push_back(L"/PackageName:" + item.id);
            break;
        case Category::Packages:
            args.push_back(L"/Remove-Package");
            args.push_back(L"/PackageName:" + item.id);
            break;
        case Category::Features:
            args.push_back(L"/Disable-Feature");
            args.push_back(L"/FeatureName:" + item.id);
            args.push_back(L"/Remove");
            break;
    }

    const proc::Result result = RunDism(args);
    if (result.exitCode != 0) {
        std::string tail = text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 6));
        error = tail.empty() ? "DISM reported no message" : tail;
        log::Step(L"debloat: " + item.id, result.exitCode, text::Widen(error));
        return false;
    }
    log::Step(L"debloat: " + item.id, 0, oneDriveDetail);
    return true;
}

// ------------------------------ hive guard ------------------------------

std::wstring RegExe() {
    wchar_t buffer[MAX_PATH] = {};
    if (GetSystemDirectoryW(buffer, MAX_PATH) == 0) return L"C:\\Windows\\system32\\reg.exe";
    return std::wstring(buffer) + L"\\reg.exe";
}

proc::Result RunReg(const std::vector<std::wstring>& args) {
    return proc::Run(RegExe(), args, std::wstring(), true);
}

// Hives this program attaches are named so they can be found again. A hive
// left attached by a killed run keeps its file open, and DISM then fails every
// command on the mount with a bare "Error: 32" that never names the cause.
// Detaching them before a read turns that mystery into nothing at all.
const wchar_t* const kTransientRoots[] = {
    L"HKLM\\WINTER_STAGING_SW", L"HKLM\\WINTER_STAGING_USER", L"HKLM\\WINT_SW",
    L"HKLM\\WINT_USR",          L"HKU\\WINTER_STAGING_SW",    L"HKU\\WINTER_STAGING_USER",
    L"HKLM\\WINT_IDENTITY",
};

void DetachStrayHives() {
    for (const wchar_t* key : kTransientRoots) {
        if (RunReg({L"unload", key}).exitCode == 0) {
            log::Step(L"debloat: detached stray hive", 0, key);
        }
    }
}

namespace {

// Walks every version identity package in the mounted image's CBS registry
// through its Owners chain and returns the package names, lowercased. Wrappers
// and the top-level KB package are included, so a tier cannot remove the
// enablement update indirectly through the package DISM lists for it.
std::set<std::string> ReleaseIdentityPackages(const std::wstring& mountDir) {
    std::set<std::string> protectedNames;
    const std::wstring software = mountDir + L"\\Windows\\System32\\config\\SOFTWARE";
    if (!fs::FileExists(software)) return protectedNames;

    const std::wstring root = L"HKLM\\WINT_IDENTITY";
    DetachStrayHives();
    (void)RunReg({L"unload", root});
    if (RunReg({L"load", root, software}).exitCode != 0) return protectedNames;

    const std::wstring packagesPath =
        L"WINT_IDENTITY\\Microsoft\\Windows\\CurrentVersion\\Component Based Servicing\\Packages";
    HKEY packages = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, packagesPath.c_str(), 0, KEY_READ, &packages) ==
        ERROR_SUCCESS) {
        std::vector<std::wstring> stack;
        for (DWORD index = 0;; ++index) {
            wchar_t name[512] = {};
            DWORD length = 511;
            const LONG rc = RegEnumKeyExW(packages, index, name, &length, nullptr, nullptr,
                                          nullptr, nullptr);
            if (rc == ERROR_NO_MORE_ITEMS) break;
            if (rc != ERROR_SUCCESS) break;
            if (IsReleaseIdentityName(text::Narrow(name))) stack.push_back(name);
        }

        std::set<std::string> visited;
        while (!stack.empty()) {
            const std::wstring current = stack.back();
            stack.pop_back();
            const std::string lower = Lower(text::Narrow(current));
            if (!visited.insert(lower).second) continue;
            protectedNames.insert(lower);

            HKEY owners = nullptr;
            const std::wstring ownersPath = current + L"\\Owners";
            if (RegOpenKeyExW(packages, ownersPath.c_str(), 0, KEY_READ, &owners) !=
                ERROR_SUCCESS) {
                continue;
            }
            for (DWORD index = 0;; ++index) {
                wchar_t owner[512] = {};
                DWORD length = 511;
                const LONG rc = RegEnumValueW(owners, index, owner, &length, nullptr, nullptr,
                                              nullptr, nullptr);
                if (rc == ERROR_NO_MORE_ITEMS) break;
                if (rc != ERROR_SUCCESS) break;
                if (length == 0) continue;
                stack.emplace_back(owner, length);
            }
            RegCloseKey(owners);
        }
        RegCloseKey(packages);
        log::Info(text::Format(L"debloat: release identity packages = %d",
                               (int)protectedNames.size()));
    }

    (void)RunReg({L"unload", root});
    return protectedNames;
}

}  // namespace

// ------------------------------ release tag -----------------------------

// The release the image is for, as the image's own registry states it. Retail
// media says 24H2 or 26H2 in DisplayVersion, and nothing in a file name is as
// reliable: files get renamed, and a servicing-only image carries no token at
// all. False when the hive cannot be read, so the caller can fall back.
bool ReleaseToken(const std::wstring& mountDir, std::wstring& out) {
    out.clear();
    const std::wstring software = mountDir + L"\\Windows\\System32\\config\\SOFTWARE";
    if (!fs::FileExists(software)) return false;

    const std::wstring key = L"HKLM\\WINT_PROBE";
    DetachStrayHives();
    (void)RunReg({L"unload", key});
    if (RunReg({L"load", key, software}).exitCode != 0) return false;

    const proc::Result queried =
        RunReg({L"query", key + L"\\Microsoft\\Windows NT\\CurrentVersion", L"/v",
                L"DisplayVersion"});
    (void)RunReg({L"unload", key});
    if (queried.exitCode != 0) return false;

    // Output is "Value    REG_SZ    26H2" on one line.
    for (const std::string& line : Lines(queried.stdoutText)) {
        const size_t tag = line.find("REG_SZ");
        if (tag == std::string::npos) continue;
        const std::string value = Trim(line.substr(tag + 6));
        if (value.empty()) continue;
        out = text::Widen(value);
        return true;
    }
    return false;
}

// --------------------------- leftover stripping ---------------------------

// Everything a consumer app leaves behind once its provisioned package is
// removed: the shell hook, the policy template and the toast artwork. These are
// not packages, so DISM never reports them, and an image that looks clean by
// package count still shows Game Bar and Store entries in the UI.
//
// The phone resume host is deliberately not on this list. Its files sit inside
// MicrosoftWindows.Client.CBS, a core system package that stays installed, so
// deleting them leaves the app registration behind and the shell then fails at
// logon with "Windows cannot find ... CrossDeviceResume.exe". The feature is
// switched off by policy and the per-profile switch instead.
namespace {
struct Target {
    const wchar_t* path;
    bool tree;
    const wchar_t* label;
};
}  // namespace

std::vector<Leftover> LeftoverTargets() {
    static const Target kTargets[] = {
        {L"Windows\\SystemApps\\Microsoft.XboxGameCallableUI_cw5n1h2txyewy", true,
         L"game bar shell hook"},
        {L"Windows\\PolicyDefinitions\\WindowsStore.admx", false, L"store policy"},
        {L"Windows\\PolicyDefinitions\\en-US\\WindowsStore.adml", false, L"store policy text"},
        {L"Windows\\SystemResources\\Windows.SystemToast.Calling", true,
         L"phone toast artwork"},

        // Inbox accessibility tools are Win32 programs with Start menu
        // shortcuts, not provisioned packages, so no tier can reach them. The
        // launchers and shortcuts are dropped from the image; the Client.Core
        // package that hosts Live Captions and Voice Access stays intact.
        {L"Windows\\System32\\LiveCaptions.exe", false, L"Live Captions"},
        {L"Windows\\System32\\VoiceAccess.exe", false, L"Voice Access"},
        {L"Windows\\System32\\Magnify.exe", false, L"Magnifier"},
        {L"Windows\\SysWOW64\\Magnify.exe", false, L"Magnifier"},
        {L"Windows\\System32\\en-US\\Magnify.exe.mui", false, L"Magnifier"},
        {L"Windows\\System32\\Narrator.exe", false, L"Narrator"},
        {L"Windows\\System32\\en-US\\Narrator.exe.mui", false, L"Narrator"},
        {L"Windows\\System32\\NarratorMCAT", true, L"Narrator"},
        {L"Windows\\System32\\NarratorControlTemplates.xml", false, L"Narrator"},
        {L"Windows\\System32\\NarratorControlTemplates.xsd", false, L"Narrator"},
        {L"Windows\\System32\\en-US\\VoiceAccess.exe.mui", false, L"Voice Access"},
        {L"Users\\Default\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\"
         L"Accessibility\\LiveCaptions.lnk",
         false, L"Live Captions shortcut"},
        {L"Users\\Default\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\"
         L"Accessibility\\Magnify.lnk",
         false, L"Magnifier shortcut"},
        {L"Users\\Default\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\"
         L"Accessibility\\Narrator.lnk",
         false, L"Narrator shortcut"},
        {L"Users\\Default\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\"
         L"Accessibility\\VoiceAccess.lnk",
         false, L"Voice Access shortcut"},
    };

    std::vector<Leftover> out;
    for (const Target& target : kTargets) {
        out.push_back({target.path, target.label});
    }
    return out;
}

// Every place an image can keep the OneDrive installer. Removing the appx alone
// leaves these behind, and the first sign-in runs them and brings OneDrive back.
// Image-relative like the leftovers above, and cleared the same way, on the
// saved image file: DISM holds the copies in a live mount open.
std::vector<Leftover> OneDriveTargets() {
    static const Target kTargets[] = {
        {L"Windows\\System32\\OneDriveSetup.exe", false, L"onedrive setup"},
        {L"Windows\\SysWOW64\\OneDriveSetup.exe", false, L"onedrive setup wow64"},
        {L"Windows\\System32\\OneDrive.exe", false, L"onedrive"},
        {L"Windows\\SysWOW64\\OneDrive.exe", false, L"onedrive wow64"},
    };
    std::vector<Leftover> out;
    for (const Target& target : kTargets) {
        out.push_back({target.path, target.label});
    }
    return out;
}

// --------------------------- app staging block ---------------------------

namespace {

struct RegValue {
    const wchar_t* name;
    const wchar_t* type;
    const wchar_t* data;
};

// Everything Windows reads before it stages an app. Off by default; a stock
// image carries none of the consumer appx packages, so these switches are the
// only thing that actually stops the apps appearing after install.
const RegValue kConsumer[] = {
    {L"SilentInstalledAppsEnabled", L"REG_DWORD", L"0"},
    {L"PreInstalledAppsEnabled", L"REG_DWORD", L"0"},
    {L"OemPreInstalledAppsEnabled", L"REG_DWORD", L"0"},
    {L"SubscribedContent-338388Enabled", L"REG_DWORD", L"0"},
    {L"SubscribedContent-338389Enabled", L"REG_DWORD", L"0"},
    {L"SubscribedContent-338393Enabled", L"REG_DWORD", L"0"},
    {L"SubscribedContent-353694Enabled", L"REG_DWORD", L"0"},
    {L"SubscribedContent-353696Enabled", L"REG_DWORD", L"0"},
    {L"SubscribedContent-310093Enabled", L"REG_DWORD", L"0"},
    {L"SoftLandingEnabled", L"REG_DWORD", L"0"},
    {L"SystemPaneSuggestionsEnabled", L"REG_DWORD", L"0"},
};

// Windows Spotlight shares this store with the app staging switches, and these
// values are the ones it reads. Zeroing them along with the rest took the
// "Windows spotlight" choice out of Settings and left a plain picture on the
// lock screen and the desktop. FeatureManagementEnabled and
// SubscribedContentEnabled are its content and subscription switches; they are
// kept on while the individual staging values stay off.
const RegValue kSpotlight[] = {
    {L"ContentDeliveryAllowed", L"REG_DWORD", L"1"},
    {L"FeatureManagementEnabled", L"REG_DWORD", L"1"},
    {L"SubscribedContentEnabled", L"REG_DWORD", L"1"},
    {L"RotatingLockScreenEnabled", L"REG_DWORD", L"1"},
    {L"RotatingLockScreenOverlayEnabled", L"REG_DWORD", L"1"},
    {L"SubscribedContent-338387Enabled", L"REG_DWORD", L"1"},
};

const RegValue kConsumerPolicy[] = {
    {L"DisableWindowsConsumerFeatures", L"REG_DWORD", L"1"},
    {L"DisableConsumerAccountStateContent", L"REG_DWORD", L"1"},
    // Get Started is hosted by MicrosoftWindows.Client.CBS (WebExperienceHost),
    // a core package that cannot be removed. The host reads this policy and
    // stays off; the separate Microsoft.GetStarted appx is already stripped.
    {L"DisableGetStarted", L"REG_DWORD", L"1"},
};

// DisableCloudOptimizedContent and DisableSoftLanding were written here before,
// but they also hide Windows Spotlight from Personalization. They are removed
// from an image that already carries them instead of being written again.
const wchar_t* const kStaleCloudPolicies[] = {
    L"DisableCloudOptimizedContent",
    L"DisableSoftLanding",
};

// OOBE no-network bypass. 24H2 dropped the BypassNRO.cmd script, but the value
// that script set is still read by OOBE, so it is written directly instead.
//
// Machine scope only, and that is not an oversight: OOBE reads these before any
// account exists, so a per-user hive write would land in a profile that is not
// loaded yet and could never affect the first boot. Nothing here belongs under
// a profile.
const RegValue kOOBEKeys[] = {
    {L"BypassNRO", L"REG_DWORD", L"1"},
    {L"HideOnlineAccountScreens", L"REG_DWORD", L"1"},
    {L"ProtectYourPC", L"REG_DWORD", L"3"},
};

// Device encryption is not an OOBE setting at all: Windows reads it from the
// SYSTEM hive while the disk is being prepared, which is why writing it under
// OOBE had no effect and encryption still started on the first install.
const RegValue kPreventEncryption[] = {
    {L"PreventDeviceEncryption", L"REG_DWORD", L"1"},
};

// A PolicyManager policy is not a value inside its area. Each policy owns a key
// named after it, and its state is a value literally called `value`, so
// DisableCrossDeviceResume=1 written on the Connectivity key sets nothing and
// Windows silently ignores it.
const RegValue kPolicyValue[] = {
    {L"value", L"REG_DWORD", L"1"},
};

const RegValue kPolicyZero[] = {
    {L"value", L"REG_DWORD", L"0"},
};

// Desktop stickers: the device policy area is Stickers and the policy is
// EnableStickers. The default key carries the schema; the enforced copy is the
// value under current\device. Setting it off keeps the sticker editor off.
const RegValue kStickerPolicy[] = {
    {L"EnableStickers", L"REG_DWORD", L"0"},
};

// The enforced copy is kept under the profile's SID, and a user-scoped policy is
// only read from there; the `_ProviderSet` twin is what Windows writes next to
// a policy it applied itself.
const RegValue kResumePolicy[] = {
    {L"DisableCrossDeviceResume", L"REG_DWORD", L"1"},
    {L"DisableCrossDeviceResume_ProviderSet", L"REG_DWORD", L"1"},
};

// The per-profile switch behind Settings > Apps > Resume. Written into every
// profile hive as well as the policy, because the feature still runs on a
// machine where only the policy landed.
const RegValue kResumeConfig[] = {
    {L"IsResumeAllowed", L"REG_DWORD", L"0"},
    {L"IsOneDriveResumeAllowed", L"REG_DWORD", L"0"},
};

// Xbox mode is the full-screen gaming shell, not the Xbox app. The policy is
// the machine-scoped switch; the PolicyManager copy carries the enforced value
// so Settings does not bring the experience back.
const RegValue kXboxModePolicy[] = {
    {L"DisableGamingFullScreenExperience", L"REG_DWORD", L"1"},
};

// Game DVR is the capture half of Game Bar. The Group Policy disables it for
// every account; the per-profile values below stop the shell from re-enabling
// it and turn off Game Mode at the same time.
const RegValue kGameDvrPolicy[] = {
    {L"AllowGameDVR", L"REG_DWORD", L"0"},
};

const RegValue kGameDvrConfig[] = {
    {L"GameDVR_Enabled", L"REG_DWORD", L"0"},
};

const RegValue kGameDvrUser[] = {
    {L"AppCaptureEnabled", L"REG_DWORD", L"0"},
};

const RegValue kGameBarUser[] = {
    {L"UseNexusForGameBarEnabled", L"REG_DWORD", L"0"},
    {L"AllowAutoGameMode", L"REG_DWORD", L"0"},
    {L"AutoGameModeEnabled", L"REG_DWORD", L"0"},
};

const RegValue kStorePolicy[] = {
    {L"AutoDownload", L"REG_DWORD", L"2"},
};

// Start menu recommendations. These are the per-profile Settings switches that
// keep Windows from filling Recommended with promoted apps and suggestions
// once the machine reaches the internet. They do not hide the user's own
// pinned or recent items the way the HideRecommendedSection policy would.
const RegValue kStartRecommendations[] = {
    {L"Start_IrisRecommendations", L"REG_DWORD", L"0"},
    {L"Start_IrisRecommendationsWithAds", L"REG_DWORD", L"0"},
    {L"Start_RecoPersonalizedSites", L"REG_DWORD", L"0"},
    {L"Start_AccountNotifications", L"REG_DWORD", L"0"},
};

// Settings > Gaming > Optimizations for windowed games. Per-profile and plain
// Settings-equivalent, so the user can turn it back on later.
const RegValue kWindowedGames[] = {
    {L"SwapEffectUpgradeEnable", L"REG_DWORD", L"0"},
};

// Settings > System > Notifications. The notification controller reads its
// global switch from the user's Notifications\Settings key, while older
// components still read ToastEnabled from PushNotifications. Both are plain
// user settings, not policies.
const RegValue kPushNotifications[] = {
    {L"ToastEnabled", L"REG_DWORD", L"0"},
};

const RegValue kNotificationSettings[] = {
    {L"NOC_GLOBAL_SETTING_TOASTS_ENABLED", L"REG_DWORD", L"0"},
};

// Settings > Bluetooth & devices > AutoPlay: "Use AutoPlay for all media and
// devices" off. User-scoped and reversible.
const RegValue kAutoplayUser[] = {
    {L"DisableAutoplay", L"REG_DWORD", L"1"},
};

// Bluetooth has no profile-scoped offline switch: the radio state lives in the
// per-device Enum key, which does not exist until the hardware is enumerated.
// The PolicyManager Connectivity policy is the supported offline switch; it is
// applied at boot by Policy Manager, so Bluetooth starts off on first boot.
const RegValue kAllowBluetoothPolicy[] = {
    {L"AllowBluetooth", L"REG_DWORD", L"0"},
};

// Windows Update's OOBE expedited app updaters. Setup runs these before the
// first sign-in and before the consumer-feature switches are honoured, and they
// fetch apps straight from Windows Update even when the image does not carry
// them. New Outlook, Dev Home and Mobile devices arrive this way on a freshly
// installed 24H2 machine, so their updater entries are removed from the image.
const wchar_t* const kOobeUpdaters[] = {
    L"Microsoft\\WindowsUpdate\\Orchestrator\\UScheduler_Oobe\\OutlookUpdate",
    L"Microsoft\\WindowsUpdate\\Orchestrator\\UScheduler_Oobe\\DevHomeUpdate",
    L"Microsoft\\WindowsUpdate\\Orchestrator\\UScheduler_Oobe\\CrossDeviceUpdate",
    L"Microsoft\\Windows\\CurrentVersion\\WindowsUpdate\\Orchestrator\\UScheduler\\OutlookUpdate",
    L"Microsoft\\Windows\\CurrentVersion\\WindowsUpdate\\Orchestrator\\UScheduler\\DevHomeUpdate",
    L"Microsoft\\Windows\\CurrentVersion\\WindowsUpdate\\Orchestrator\\UScheduler\\CrossDeviceUpdate",
};

// Deletes one key if the image carries it. A missing key is fine: older builds
// do not ship every updater, and the CurrentVersion copy only exists on an
// image that has already booted once.
bool RemoveKeyIfPresent(const std::wstring& root, const std::wstring& subKey,
                        const wchar_t* what) {
    const std::wstring key = root + L"\\" + subKey;
    if (RunReg({L"query", key}).exitCode != 0) return true;
    const proc::Result removed = RunReg({L"delete", key, L"/f"});
    if (removed.exitCode != 0) {
        log::Step(std::wstring(L"debloat: ") + what, removed.exitCode, key);
        return false;
    }
    log::Step(std::wstring(L"debloat: ") + what + L" removed", 0, subKey);
    return true;
}

// Deletes one value from a key the image carries, when it is there. Used for
// switches this build no longer writes but an older image may still have.
bool RemoveValueIfPresent(const std::wstring& root, const std::wstring& subKey,
                          const wchar_t* name, const wchar_t* what) {
    const std::wstring key = root + L"\\" + subKey;
    if (RunReg({L"query", key, L"/v", name}).exitCode != 0) return true;
    const proc::Result removed = RunReg({L"delete", key, L"/v", name, L"/f"});
    if (removed.exitCode != 0) {
        log::Step(std::wstring(L"debloat: ") + what, removed.exitCode, name);
        return false;
    }
    log::Step(std::wstring(L"debloat: ") + what + L" removed", 0, name);
    return true;
}

// Writes one group of values under an already-collected hive key.
// Returns the count that did not land.
int WriteValues(const std::wstring& keyRoot, const std::wstring& subKey,
                const RegValue* values, size_t count, const wchar_t* label) {
    int bad = 0;
    for (size_t i = 0; i < count; ++i) {
        const std::wstring key = keyRoot + L"\\" + subKey;
        const proc::Result added =
            RunReg({L"add", key, L"/v", values[i].name, L"/t", values[i].type,
                    L"/d", values[i].data, L"/f"});
        if (added.exitCode != 0) {
            ++bad;
            log::Step(std::wstring(L"debloat: staging ") + label, added.exitCode, values[i].name);
        }
    }
    return bad;
}

// Attaches one hive file, hands it to `write`, then detaches it. The detach
// happens even when a write failed: a hive left attached makes the image
// unsaveable, which would hide the original failure behind a worse one.
template <typename Write>
bool WithHive(const std::wstring& hiveFile, const std::wstring& loadKey,
              const wchar_t* label, Write write, bool& anyChange) {
    if (!fs::FileExists(hiveFile)) return true;  // no such profile, nothing to do

    (void)RunReg({L"unload", loadKey});  // stale attachment from a killed run
    const proc::Result loaded = RunReg({L"load", loadKey, hiveFile});
    if (loaded.exitCode != 0) {
        log::Step(std::wstring(L"debloat: staging ") + label, loaded.exitCode, hiveFile);
        return false;
    }

    const int bad = write(loadKey);
    const proc::Result unloaded = RunReg({L"unload", loadKey});
    if (unloaded.exitCode != 0) {
        log::Step(std::wstring(L"debloat: staging ") + label, unloaded.exitCode,
                  L"hive still attached");
        return false;
    }
    if (bad == 0) anyChange = true;
    return bad == 0;
}

// The SIDs of the profiles an offline image carries, read from the mounted
// SOFTWARE hive's ProfileList: the enforced copy of a user-scoped policy is
// kept under the profile's SID, so there is no other way to name the path.
std::vector<std::wstring> ProfileSids(const std::wstring& root) {
    std::vector<std::wstring> out;
    const proc::Result listed =
        RunReg({L"query", root + L"\\Microsoft\\Windows NT\\CurrentVersion\\ProfileList"});
    if (listed.exitCode != 0) return out;
    for (const std::string& line : Lines(listed.stdoutText)) {
        const std::wstring wide = text::Trim(text::Widen(line));
        if (wide.empty()) continue;
        const size_t slash = wide.rfind(L'\\');
        const std::wstring leaf = slash == std::wstring::npos ? wide : wide.substr(slash + 1);
        if (leaf.rfind(L"S-1-", 0) == 0) out.push_back(leaf);
    }
    return out;
}

// A loaded SYSTEM hive has no volatile CurrentControlSet link, so the active set
// is the number kept under Select\\Current.
std::wstring CurrentControlSet(const std::wstring& root) {
    const proc::Result query = RunReg({L"query", root + L"\\Select", L"/v", L"Current"});
    if (query.exitCode == 0) {
        const std::wstring wide = text::Widen(query.stdoutText);
        const size_t hex = wide.find(L"0x");
        if (hex != std::wstring::npos) {
            const int set = (int)wcstoul(wide.c_str() + hex, nullptr, 16);
            if (set > 0) return text::Format(L"ControlSet%03d", set);
        }
    }
    return L"ControlSet001";
}

// <Name>_<PublisherId> is the shape Windows writes under Deprovisioned; a
// provisioned package name also carries version, architecture and resource id,
// which that key drops.
std::wstring DeprovisionedKeyName(const std::wstring& packageName) {
    const size_t first = packageName.find(L'_');
    const size_t last = packageName.rfind(L'_');
    if (first == std::wstring::npos || last == std::wstring::npos || first >= last) {
        return packageName;
    }
    return packageName.substr(0, first) + L"_" + packageName.substr(last + 1);
}

// ----------------------- inbox Start menu entries -----------------------

// Get Started and Windows Backup are not provisioned appx packages of their
// own: they are Application entries inside MicrosoftWindows.Client.CBS, a core
// system package that cannot be removed. An offline image has no
// StateRepository database yet, so the manifest is what Setup reads when it
// builds the Start menu. Setting AppListEntry="none" on the uap:VisualElements
// of just those two entries hides them while the package and every other
// Client.CBS host keep working. The attribute belongs on uap:VisualElements;
// putting it on <Application> makes the manifest fail schema validation and
// stops the whole package (including SearchHost and DesktopSpotlight) from
// registering at logon.
const char* const kClientCbsStartIds[] = {
    "WebExperienceHost",
    "WindowsBackup",
};

// Writes a file that is owned by TrustedInstaller or SYSTEM. The image's
// packaged files grant Administrators read/execute only, so the write needs a
// temporary ownership and DACL change; the original security descriptor is put
// back afterwards, leaving the mounted tree as close to stock as possible.
bool WriteInPlace(const std::wstring& path, const std::string& data) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    const char* p = data.data();
    size_t left = data.size();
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
    if (ok && !SetEndOfFile(h)) ok = false;
    if (ok) FlushFileBuffers(h);
    CloseHandle(h);
    return ok;
}

bool EnablePrivilege(const wchar_t* name) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        return false;
    }
    LUID luid = {};
    if (!LookupPrivilegeValueW(nullptr, name, &luid)) {
        CloseHandle(token);
        return false;
    }
    TOKEN_PRIVILEGES tp = {};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    const BOOL adjusted = AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), nullptr, nullptr);
    const DWORD error = GetLastError();
    CloseHandle(token);
    return adjusted && error == ERROR_SUCCESS;
}

struct SavedSecurity {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    ~SavedSecurity() {
        if (descriptor) LocalFree(descriptor);
    }
};

// Takes temporary ownership of one file and gives Administrators full access.
// The original owner and DACL are kept in `saved` so RestoreSecurity can put
// them back after the write.
bool TakeFileAccess(const std::wstring& path, SavedSecurity& saved) {
    PSID owner = nullptr;
    PACL dacl = nullptr;
    if (GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT,
                              OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner,
                              nullptr, &dacl, nullptr, &saved.descriptor) != ERROR_SUCCESS) {
        return false;
    }

    (void)EnablePrivilege(SE_TAKE_OWNERSHIP_NAME);
    (void)EnablePrivilege(SE_RESTORE_NAME);

    SID_IDENTIFIER_AUTHORITY authority = SECURITY_NT_AUTHORITY;
    PSID admins = nullptr;
    if (!AllocateAndInitializeSid(&authority, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                  DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admins)) {
        return false;
    }

    bool ok = false;
    if (SetNamedSecurityInfoW(const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT,
                              OWNER_SECURITY_INFORMATION, admins, nullptr, nullptr,
                              nullptr) == ERROR_SUCCESS) {
        const DWORD sidSize = GetLengthSid(admins);
        const DWORD aclSize = sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + sidSize;
        std::vector<unsigned char> aclBuffer(aclSize);
        PACL acl = reinterpret_cast<PACL>(aclBuffer.data());
        if (InitializeAcl(acl, aclSize, ACL_REVISION) &&
            AddAccessAllowedAce(acl, ACL_REVISION, FILE_ALL_ACCESS, admins) &&
            SetNamedSecurityInfoW(const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT,
                                  DACL_SECURITY_INFORMATION, nullptr, nullptr, acl,
                                  nullptr) == ERROR_SUCCESS) {
            ok = true;
        }
    }
    FreeSid(admins);
    if (!ok) {
        (void)SetFileSecurityW(path.c_str(),
                               OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                               saved.descriptor);
        LocalFree(saved.descriptor);
        saved.descriptor = nullptr;
    }
    return ok;
}

bool RestoreSecurity(const std::wstring& path, SavedSecurity& saved) {
    if (!saved.descriptor) return true;
    return SetFileSecurityW(path.c_str(),
                            OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                            saved.descriptor) != 0;
}

bool WriteProtectedFile(const std::wstring& path, const std::string& data) {
    if (WriteInPlace(path, data)) return true;
    SavedSecurity saved;
    if (!TakeFileAccess(path, saved)) return false;
    const bool wrote = WriteInPlace(path, data);
    const bool restored = RestoreSecurity(path, saved);
    return wrote && restored;
}

// Returns true when at least one target Application's VisualElements changed.
// `found` counts the target Application elements present. The schema allows
// AppListEntry only on the uap:VisualElements child, not on <Application>.
bool PatchManifestEntries(std::string& xml, size_t& found) {
    found = 0;
    bool changed = false;
    static const std::string kNone = "AppListEntry=\"none\"";
    static const std::string kVisual = "<uap:VisualElements";
    size_t pos = 0;
    while (pos < xml.size()) {
        const size_t start = xml.find("<Application ", pos);
        if (start == std::string::npos) break;
        const size_t end = xml.find('>', start);
        if (end == std::string::npos) break;

        std::string tag = xml.substr(start, end - start + 1);
        bool target = false;
        for (const char* id : kClientCbsStartIds) {
            const std::string needle = std::string(" Id=\"") + id + "\"";
            if (tag.find(needle) != std::string::npos) {
                target = true;
                break;
            }
        }
        if (!target) {
            pos = end + 1;
            continue;
        }

        ++found;

        // Older builds of this program wrote AppListEntry on <Application>,
        // which the schema rejects. Drop that stray copy so a re-run repairs an
        // already patched image instead of leaving it invalid.
        const size_t appAttr = tag.find("AppListEntry=");
        if (appAttr != std::string::npos) {
            size_t attrStart = appAttr;
            while (attrStart > 0 && (tag[attrStart - 1] == ' ' || tag[attrStart - 1] == '\t')) {
                --attrStart;
            }
            const size_t q1 = tag.find('"', appAttr);
            const size_t q2 = q1 == std::string::npos ? std::string::npos : tag.find('"', q1 + 1);
            if (q1 != std::string::npos && q2 != std::string::npos) {
                tag.erase(attrStart, q2 - attrStart + 1);
                xml.replace(start, end - start + 1, tag);
                changed = true;
            }
        }
        const size_t appEnd = start + tag.size() - 1;
        const size_t appClose = xml.find("</Application>", appEnd + 1);
        const size_t visual = xml.find(kVisual, appEnd + 1);
        if (visual == std::string::npos ||
            (appClose != std::string::npos && visual > appClose)) {
            pos = appEnd + 1;
            continue;
        }
        const size_t visualEnd = xml.find('>', visual);
        if (visualEnd == std::string::npos) {
            pos = appEnd + 1;
            continue;
        }

        std::string vtag = xml.substr(visual, visualEnd - visual + 1);
        const size_t attr = vtag.find("AppListEntry=");
        if (attr != std::string::npos) {
            const size_t q1 = vtag.find('"', attr);
            const size_t q2 = q1 == std::string::npos ? std::string::npos : vtag.find('"', q1 + 1);
            if (q1 != std::string::npos && q2 != std::string::npos) {
                if (vtag.substr(attr, q2 - attr + 1) != kNone) {
                    vtag.replace(attr, q2 - attr + 1, kNone);
                    xml.replace(visual, visualEnd - visual + 1, vtag);
                    changed = true;
                }
                pos = visual + vtag.size();
                continue;
            }
        } else {
            // Keep the attribute inside the opening tag, before '/>' or '>'.
            size_t insertAt = vtag.size() - 1;
            if (insertAt > 0 && vtag[insertAt - 1] == '/') --insertAt;
            vtag.insert(insertAt, " " + kNone);
            xml.replace(visual, visualEnd - visual + 1, vtag);
            changed = true;
            pos = visual + vtag.size();
            continue;
        }
        pos = visualEnd + 1;
    }
    return changed;
}

// Patches the Client.CBS manifest (and AppRepository XML copies when an image
// carries them) so the two inbox hosts never get a Start menu entry. `present`
// reports whether the Client.CBS package is in the image at all.
bool PatchClientCbsStartEntries(const std::wstring& mountDir, bool& present) {
    present = false;
    const std::wstring systemApps = mountDir + L"\\Windows\\SystemApps";
    std::wstring packageDir;
    for (const std::wstring& name : fs::ListDirs(systemApps)) {
        if (Lower(text::Narrow(name)).rfind("microsoftwindows.client.cbs_", 0) != 0) continue;
        const std::wstring dir = systemApps + L"\\" + name;
        if (fs::FileExists(dir + L"\\AppxManifest.xml")) {
            packageDir = dir;
            break;
        }
    }
    if (packageDir.empty()) return true;
    present = true;

    bool ok = true;
    auto patchXml = [&](const std::wstring& file) {
        std::string xml;
        if (!fs::ReadAll(file, xml)) {
            log::Step(L"debloat: Start menu entries", 1, file);
            ok = false;
            return;
        }
        size_t found = 0;
        const bool changed = PatchManifestEntries(xml, found);
        if (changed && !WriteProtectedFile(file, xml)) {
            log::Step(L"debloat: Start menu entries", 1, file);
            ok = false;
        }
    };

    patchXml(packageDir + L"\\AppxManifest.xml");

    const std::wstring repository =
        mountDir + L"\\ProgramData\\Microsoft\\Windows\\AppRepository";
    for (const std::wstring& name : fs::ListFiles(repository)) {
        const std::string lower = Lower(text::Narrow(name));
        if (lower.rfind("microsoftwindows.client.cbs_", 0) == 0 && lower.size() > 4 &&
            lower.compare(lower.size() - 4, 4, ".xml") == 0) {
            patchXml(repository + L"\\" + name);
        }
    }
    return ok;
}

}  // namespace

// Removing a provisioned copy from an image that sits offline leaves no record
// anywhere, and the first boot then fetches the app back from Windows Update as
// a stub. Windows itself writes one Deprovisioned key per app however it is
// deprovisioned online, and the key is what stops the return trip.
bool MarkDeprovisioned(const std::wstring& mountDir, const std::vector<std::wstring>& packageNames,
                       int& marked) {
    marked = 0;
    if (packageNames.empty()) return true;
    const std::wstring software = mountDir + L"\\Windows\\System32\\config\\SOFTWARE";
    bool any = false;
    int written = 0;
    const bool ok = WithHive(
        software, L"HKLM\\WINTER_DEPROV_SW", L"deprovisioned apps",
        [&](const std::wstring& root) {
            int bad = 0;
            for (const std::wstring& name : packageNames) {
                const std::wstring key =
                    root + L"\\Microsoft\\Windows\\CurrentVersion\\Appx\\AppxAllUserStore\\"
                           L"Deprovisioned\\" +
                    DeprovisionedKeyName(name);
                const proc::Result added = RunReg({L"add", key, L"/f"});
                if (added.exitCode == 0) {
                    ++written;
                } else {
                    ++bad;
                    log::Step(L"debloat: deprovisioned record", added.exitCode, name);
                }
            }
            return bad;
        },
        any);
    marked = written;
    return ok;
}

bool BlockAppStaging(const std::wstring& mountDir, std::vector<std::wstring>& applied,
                     std::vector<std::wstring>& failed) {
    applied.clear();
    failed.clear();

    // A mounted SOFTWARE hive starts at Microsoft and Policies, so the machine
    // keys carry no extra prefix. A user hive starts at Software, so the same
    // settings live one level deeper there.
    const std::wstring machineKey = L"Microsoft\\Windows\\CurrentVersion\\ContentDeliveryManager";
    const std::wstring userKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\ContentDeliveryManager";
    const std::wstring software = mountDir + L"\\Windows\\System32\\config\\SOFTWARE";
    const std::wstring system = mountDir + L"\\Windows\\System32\\config\\SYSTEM";

    bool any = false;
    const bool machine =
        WithHive(
            software, L"HKLM\\WINTER_STAGING_SW", L"app install switches",
            [&](const std::wstring& root) {
                int bad = WriteValues(root, machineKey, kConsumer,
                                      sizeof(kConsumer) / sizeof(kConsumer[0]), L"app install");
                bad += WriteValues(root, machineKey, kSpotlight,
                                   sizeof(kSpotlight) / sizeof(kSpotlight[0]), L"spotlight");
                bad += WriteValues(root, L"Policies\\Microsoft\\Windows\\CloudContent",
                                   kConsumerPolicy,
                                   sizeof(kConsumerPolicy) / sizeof(kConsumerPolicy[0]),
                                   L"consumer policy");
                for (const wchar_t* stale : kStaleCloudPolicies) {
                    if (!RemoveValueIfPresent(root, L"Policies\\Microsoft\\Windows\\CloudContent",
                                              stale, L"cloud content policy")) {
                        ++bad;
                    }
                }
                bad += WriteValues(root, L"Policies\\Microsoft\\WindowsStore", kStorePolicy,
                                   sizeof(kStorePolicy) / sizeof(kStorePolicy[0]),
                                   L"store auto install");
                bad += WriteValues(root,
                                   L"Microsoft\\PolicyManager\\default\\Stickers\\EnableStickers",
                                   kPolicyZero, sizeof(kPolicyZero) / sizeof(kPolicyZero[0]),
                                   L"desktop stickers policy");
                bad += WriteValues(root, L"Microsoft\\PolicyManager\\current\\device\\Stickers",
                                   kStickerPolicy,
                                   sizeof(kStickerPolicy) / sizeof(kStickerPolicy[0]),
                                   L"desktop stickers policy");
                bad += WriteValues(root, L"Microsoft\\Windows\\CurrentVersion\\OOBE",
                                   kOOBEKeys,
                                   sizeof(kOOBEKeys) / sizeof(kOOBEKeys[0]),
                                   L"OOBE bypass");
                // Gaming shell, Game Bar capture and Game Mode. The policy keys
                // are the machine-scoped switches; PolicyManager carries the
                // enforced copies so Settings does not turn them back on.
                bad += WriteValues(root, L"Policies\\Microsoft\\Games", kXboxModePolicy,
                                   sizeof(kXboxModePolicy) / sizeof(kXboxModePolicy[0]),
                                   L"Xbox mode");
                bad += WriteValues(root, L"Policies\\Microsoft\\Windows\\GameDVR",
                                   kGameDvrPolicy,
                                   sizeof(kGameDvrPolicy) / sizeof(kGameDvrPolicy[0]),
                                   L"Game DVR");
                bad += WriteValues(root,
                                   L"Microsoft\\PolicyManager\\default\\Games\\"
                                   L"DisableGamingFullScreenExperience",
                                   kPolicyValue, sizeof(kPolicyValue) / sizeof(kPolicyValue[0]),
                                   L"Xbox mode");
                bad += WriteValues(root,
                                   L"Microsoft\\PolicyManager\\current\\device\\Games",
                                   kXboxModePolicy,
                                   sizeof(kXboxModePolicy) / sizeof(kXboxModePolicy[0]),
                                   L"Xbox mode");
                bad += WriteValues(root,
                                   L"Microsoft\\PolicyManager\\default\\ApplicationManagement\\"
                                   L"AllowGameDVR",
                                   kPolicyZero, sizeof(kPolicyZero) / sizeof(kPolicyZero[0]),
                                   L"Game DVR");
                bad += WriteValues(root,
                                   L"Microsoft\\PolicyManager\\current\\device\\ApplicationManagement",
                                   kGameDvrPolicy,
                                   sizeof(kGameDvrPolicy) / sizeof(kGameDvrPolicy[0]),
                                   L"Game DVR");
                // The policy key is named after the policy, and the policy state
                // is the `value` inside it. Writing it one level higher, on
                // Connectivity itself, creates a value Windows never reads.
                bad += WriteValues(root,
                                   L"Microsoft\\PolicyManager\\default\\Connectivity\\"
                                   L"DisableCrossDeviceResume",
                                   kPolicyValue, sizeof(kPolicyValue) / sizeof(kPolicyValue[0]),
                                   L"CrossDeviceResume policy");
                // The enforced copy is kept under the profile's SID, so it has to
                // be repeated for every profile the image carries. `default`
                // alone only carries the schema, and a machine that sets one and
                // not the other still runs the feature.
                for (const std::wstring& sid : ProfileSids(root)) {
                    bad += WriteValues(root,
                                       L"Microsoft\\PolicyManager\\current\\" + sid +
                                           L"\\Connectivity",
                                       kResumePolicy,
                                       sizeof(kResumePolicy) / sizeof(kResumePolicy[0]),
                                       L"CrossDeviceResume policy");
                }
                // The switches above cannot stop an app Windows Update installs
                // during OOBE itself. Drop the Outlook, Dev Home and Mobile
                // devices updater entries so Setup has nothing to fetch.
                for (const wchar_t* updater : kOobeUpdaters) {
                    if (!RemoveKeyIfPresent(root, updater, L"OOBE app updater")) ++bad;
                }
                // Bluetooth off by default. The radio state itself has no
                // offline per-profile switch, so write the supported
                // Connectivity policy: the schema default and the enforced
                // device value Policy Manager applies at boot.
                bad += WriteValues(root,
                                   L"Microsoft\\PolicyManager\\default\\Connectivity\\"
                                   L"AllowBluetooth",
                                   kPolicyZero, sizeof(kPolicyZero) / sizeof(kPolicyZero[0]),
                                   L"Bluetooth policy");
                bad += WriteValues(root,
                                   L"Microsoft\\PolicyManager\\current\\device\\Connectivity",
                                   kAllowBluetoothPolicy,
                                   sizeof(kAllowBluetoothPolicy) /
                                       sizeof(kAllowBluetoothPolicy[0]),
                                   L"Bluetooth policy");
                return bad;
            },
            any);
    (machine ? applied : failed).push_back(L"app install switches");
    log::Step(L"debloat: staging machine hive", machine ? 0 : 1, machineKey);

    // Device encryption is not read from OOBE at all: Setup reads the flag from
    // the SYSTEM hive while the disk is being prepared, which is why writing it
    // under OOBE had no effect and encryption still started on the first boot.
    bool systemChanged = false;
    const bool systemOk = WithHive(
        system, L"HKLM\\WINTER_STAGING_SY", L"device encryption",
        [&](const std::wstring& root) {
            return WriteValues(root, CurrentControlSet(root) + L"\\Control\\BitLocker",
                               kPreventEncryption,
                               sizeof(kPreventEncryption) / sizeof(kPreventEncryption[0]),
                               L"device encryption");
        },
        systemChanged);
    (systemOk ? applied : failed).push_back(L"device encryption switch");
    log::Step(L"debloat: staging system hive", systemOk ? 0 : 1, system);

    // 26H2 builds have started dropping the oobe\\BypassNRO script while OOBE
    // still honours the value it sets. Put the same two lines back when the
    // image lacks the file, so Shift+F10 still has the command to type.
    const std::wstring oobeScript = mountDir + L"\\Windows\\System32\\oobe\\BypassNRO.cmd";
    if (!fs::FileExists(oobeScript)) {
        const std::string body =
            "@echo off\r\n"
            "reg add HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\OOBE /v BypassNRO "
            "/t REG_DWORD /d 1 /f\r\n"
            "shutdown /r /t 0\r\n";
        if (fs::WriteAtomic(oobeScript, body)) {
            applied.push_back(L"OOBE offline script");
        } else {
            failed.push_back(L"OOBE offline script");
        }
    }

    // Every profile the image carries, not just one: a multi-user image keeps a
    // separate hive per account, and a single missed one keeps staging apps.
    const std::wstring users = mountDir + L"\\Users";
    for (const std::wstring& name : fs::ListDirs(users)) {
        const std::wstring hive = users + L"\\" + name + L"\\NTUSER.DAT";
        if (!fs::FileExists(hive)) continue;
        const std::wstring label = name == L"Default" ? L"new profile app install"
                                                      : (name + L" app install");
        bool changed = false;
        const bool ok = WithHive(
            hive, L"HKLM\\WINTER_STAGING_USER", label.c_str(),
            [&](const std::wstring& root) {
                int bad = WriteValues(root, userKey, kConsumer,
                                      sizeof(kConsumer) / sizeof(kConsumer[0]), L"app install");
                bad += WriteValues(root, userKey, kSpotlight,
                                   sizeof(kSpotlight) / sizeof(kSpotlight[0]), L"spotlight");
                // The resume switch is the one per-profile value: Settings writes
                // it into the profile's own hive and the shell reads it there.
                // OOBE and the machine policy have no business in a profile.
                bad += WriteValues(root,
                                   L"Software\\Microsoft\\Windows\\CurrentVersion\\"
                                   L"CrossDeviceResume\\Configuration",
                                   kResumeConfig, sizeof(kResumeConfig) / sizeof(kResumeConfig[0]),
                                   L"cross-device resume");
                // Game Bar capture and Game Mode are per-profile settings; the
                // machine policy alone leaves the Game Bar switch on for a
                // profile that already has it enabled.
                bad += WriteValues(root, L"System\\GameConfigStore", kGameDvrConfig,
                                   sizeof(kGameDvrConfig) / sizeof(kGameDvrConfig[0]),
                                   L"Game DVR");
                bad += WriteValues(root,
                                   L"Software\\Microsoft\\Windows\\CurrentVersion\\GameDVR",
                                   kGameDvrUser, sizeof(kGameDvrUser) / sizeof(kGameDvrUser[0]),
                                   L"Game DVR");
                bad += WriteValues(root, L"Software\\Microsoft\\GameBar", kGameBarUser,
                                   sizeof(kGameBarUser) / sizeof(kGameBarUser[0]),
                                   L"Game Bar");
                // Start menu recommendations, windowed-game optimizations,
                // notifications and AutoPlay are all per-profile Settings
                // values, so every profile hive gets them.
                bad += WriteValues(root,
                                   L"Software\\Microsoft\\Windows\\CurrentVersion\\"
                                   L"Explorer\\Advanced",
                                   kStartRecommendations,
                                   sizeof(kStartRecommendations) /
                                       sizeof(kStartRecommendations[0]),
                                   L"Start recommendations");
                bad += WriteValues(root, L"Software\\Microsoft\\DirectX\\GraphicsSettings",
                                   kWindowedGames,
                                   sizeof(kWindowedGames) / sizeof(kWindowedGames[0]),
                                   L"windowed game optimizations");
                bad += WriteValues(root,
                                   L"Software\\Microsoft\\Windows\\CurrentVersion\\"
                                   L"PushNotifications",
                                   kPushNotifications,
                                   sizeof(kPushNotifications) / sizeof(kPushNotifications[0]),
                                   L"notifications");
                bad += WriteValues(root,
                                   L"Software\\Microsoft\\Windows\\CurrentVersion\\"
                                   L"Notifications\\Settings",
                                   kNotificationSettings,
                                   sizeof(kNotificationSettings) /
                                       sizeof(kNotificationSettings[0]),
                                   L"notifications");
                bad += WriteValues(root,
                                   L"Software\\Microsoft\\Windows\\CurrentVersion\\"
                                   L"Explorer\\AutoplayHandlers",
                                   kAutoplayUser,
                                   sizeof(kAutoplayUser) / sizeof(kAutoplayUser[0]),
                                   L"AutoPlay");
                return bad;
            },
            changed);
        (ok ? applied : failed).push_back(label);
        log::Step(std::wstring(L"debloat: staging ") + label, ok ? 0 : 1, hive);
    }

    // The offline image has no StateRepository database yet, so Setup builds
    // the Start menu from the package manifests. Hide the two Client.CBS hosts
    // there so the first boot registers the package with them left off Start.
    bool cbsPresent = false;
    const bool cbsOk = PatchClientCbsStartEntries(mountDir, cbsPresent);
    if (cbsPresent) {
        (cbsOk ? applied : failed).push_back(L"Start menu entries");
        log::Step(L"debloat: Start menu entries", cbsOk ? 0 : 1,
                  L"Get Started and Windows Backup");
    }

    (void)any;
    return failed.empty();
}

}  // namespace winter::debloat

