#include "ui/menu.h"

#include <algorithm>
#include <string>
#include <vector>

#include "core/fs.h"
#include "core/log.h"
#include "core/paths.h"
#include "core/text.h"
#include "iso/uup_catalog.h"
#include "iso/uup_convert.h"
#include "iso/uup_download.h"
#include "iso/wim_source.h"
#include "iso/iso_build.h"
#include "usb/usb.h"
#include "image/wim_mount.h"
#include "image/debloat.h"
#include "ui/credits.h"
#include "ui/prompts.h"

namespace winter::ui {
namespace {

const wchar_t* kVersion = L"1.1";

// The build step lists only the newest few, because a single release/arch pair
// can hold over 250 builds. Anything older is reached by typing its number.
const size_t kBuildPreview = 5;

struct Session {
    Screen screen = Screen::Main;

    std::vector<uup::Build> catalog;
    bool catalogLoaded = false;

    // Cascade filters, each narrower than the one before it.
    std::string product;
    std::string release;
    std::string arch;
    std::vector<uup::Build> candidates;   // builds left after product/release/arch
    uup::Build build;

    std::vector<uup::KeyName> languages;
    std::vector<uup::KeyName> editions;
    uup::KeyName language;
    uup::KeyName edition;

    // How much the converter should do beyond the base media tree.
    uup::ConvertLevel level = uup::ConvertLevel::Updates;

    // Mount screen state: the candidate list, and the index table of whichever
    // image the user picked.
    std::vector<std::wstring> images;      // candidates found in the ISO folder
    std::vector<image::Index> indexes;

    // Mount screen state.
    mount::Recovery recovery;              // what startup found in DISM's table
    bool recoveryChecked = false;
    std::wstring mountImage;               // the image chosen for mounting
    std::wstring mountOrigin;              // what the user picked, before ISO unpacking
    std::wstring mountName;                // index name of the mounted image
    std::wstring mountDesc;                // index description, when one exists
    mount::Entry mountedEntry;             // the live mount, when one exists

    // Debloat screen state.
    debloat::Category debCat = debloat::Category::Apps;
    std::vector<debloat::Item> debPresent;     // what the mounted image carries
    std::vector<debloat::Item> debPlan;        // what the chosen tier will act on
    bool debCustom = false;                    // tier 3: user picks from the list
    size_t debIndex = 0;                       // progress through debPlan
    std::wstring debFailed;                    // first item that failed, if any
    std::wstring debError;

    // Build ISO screen state. The source media is whatever ISO the mount came
    // from when that is still known, so the common flow never asks for a path.
    // The layout follows the source, so there is no mode choice to remember.
    std::vector<std::wstring> isoCandidates;
    std::wstring isoMedia;                     // source media ISO
    isobuild::Preflight isoCheck;              // what Inspect said about it
    isobuild::Options isoOptions;

    // Write USB screen state. The image comes from the live mount, the boot
    // files and media tree from an ISO the user picks, and the two are joined
    // in a fresh staging tree so a leftover folder is never written by mistake.
    std::vector<usb::Disk> disks;
    usb::Disk usbTarget;
    usb::Plan usbPlan;
    std::vector<std::wstring> usbIsos;         // source media the user can pick
    std::wstring usbMedia;                     // the ISO chosen for this run
};

// ----------------------------- catalogue views -----------------------------

std::vector<std::string> Distinct(const std::vector<uup::Build>& builds, std::string uup::Build::*field) {
    std::vector<std::string> out;
    for (const uup::Build& b : builds) {
        if (std::find(out.begin(), out.end(), b.*field) == out.end()) out.push_back(b.*field);
    }
    return out;
}

int ProductRank(const std::string& product) {
    if (product == "Windows 11") return 0;
    if (product == "Windows 10") return 1;
    if (product == "Windows Server") return 2;
    return 3;
}

int ArchRank(const std::string& arch) {
    if (arch == "amd64") return 0;
    if (arch == "arm64") return 1;
    if (arch == "x86") return 2;
    return 3;
}

std::vector<std::string> Products(const std::vector<uup::Build>& catalog) {
    std::vector<std::string> out = Distinct(catalog, &uup::Build::product);
    std::stable_sort(out.begin(), out.end(),
                     [](const std::string& a, const std::string& b) {
                         return ProductRank(a) < ProductRank(b);
                     });
    return out;
}

// Releases inside one product, newest first. The catalogue is ordered so the
// first entry per release carries that release's highest rank.
std::vector<std::string> Releases(const std::vector<uup::Build>& builds) {
    struct Row {
        std::string name;
        long long rank = 0;
    };
    std::vector<Row> rows;
    for (const uup::Build& b : builds) {
        auto it = std::find_if(rows.begin(), rows.end(),
                               [&](const Row& r) { return r.name == b.release; });
        if (it == rows.end()) {
            rows.push_back({b.release, b.rank});
        } else {
            it->rank = std::max(it->rank, b.rank);
        }
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        if (a.rank != b.rank) return a.rank > b.rank;
        return a.name > b.name;
    });
    std::vector<std::string> out;
    for (const Row& r : rows) out.push_back(r.name);
    return out;
}

std::vector<std::string> Arches(const std::vector<uup::Build>& builds) {
    std::vector<std::string> out = Distinct(builds, &uup::Build::arch);
    std::stable_sort(out.begin(), out.end(),
                     [](const std::string& a, const std::string& b) {
                         return ArchRank(a) < ArchRank(b);
                     });
    return out;
}

std::vector<uup::Build> Filter(const std::vector<uup::Build>& catalog, const std::string& product,
                               const std::string& release, const std::string& arch) {
    std::vector<uup::Build> out;
    for (const uup::Build& b : catalog) {
        if (!product.empty() && b.product != product) continue;
        if (!release.empty() && b.release != release) continue;
        if (!arch.empty() && b.arch != arch) continue;
        out.push_back(b);
    }
    std::sort(out.begin(), out.end(),
              [](const uup::Build& a, const uup::Build& b) { return a.rank > b.rank; });
    return out;
}

// True when `query` names this build: the full number, or a prefix such as
// "26100" that selects the newest build in that line.
bool BuildMatches(const std::string& build, const std::string& query) {
    const std::string b = text::Lower(build);
    const std::string q = text::Lower(query);
    if (b == q) return true;
    return b.compare(0, q.size(), q) == 0 && b[q.size()] == '.';
}

// ----------------------------- drawing -----------------------------

// Declared here because the closing screen names the mounted image before the
// helper that builds that name is defined further down.
std::wstring MountLabel(const Session& s);

// Ends a session without touching the image. A mount that is still open is left
// exactly as it is: DISM keeps the entry, the folder stays full, and the next
// run's recovery screen adopts it so debloating can continue where it stopped.
// Discarding it here would throw away work the user had not saved, and closing
// the window would then mean losing an hour of servicing.
void ResetSession(Session& s) {
    if (!s.mountedEntry.mountDir.empty()) {
        // The backing file is the image the mount reads from. Deleting it under
        // a live mount would break the very thing being preserved, so the whole
        // cleanup below is skipped while a mount is open, not just the unmount.
        log::Step(L"exit: mount left open on purpose", 0, s.mountedEntry.mountDir);
        s.mountedEntry = mount::Entry();
        return;
    }

    fs::RemoveTree(paths::Join(paths::Output(), L"fromiso"));

    // Empty mount folders are shells left by a finished unmount; they would
    // read as leftovers to the next run's recovery check.
    for (const std::wstring& name : fs::ListDirs(paths::Mount())) {
        const std::wstring folder = paths::Join(paths::Mount(), name);
        if (fs::ListDirs(folder).empty() && fs::ListFiles(folder).empty()) fs::RemoveTree(folder);
    }
}

void Banner() {
    Line(L"");
    Line(L"  \x1b[1;37mW I N T E R\x1b[0m         \x1b[90mv" + std::wstring(kVersion) + L"\x1b[0m");
    Line(L"  \x1b[36mDownload, Debloat, Deploy\x1b[0m");
}

// Every exit goes through here. A finished session should not leave its last
// screen behind: the scrollback is cleared so the next thing typed into the
// console starts on an empty window.
int Finish(Session& s, int code) {
    // Closing costs nothing now. The mount is left standing on purpose, so
    // there is no DISM teardown to wait for and no reason for the window to
    // look frozen while the last prompt is still on screen.
    const bool mounted = !s.mountedEntry.mountDir.empty();
    const std::wstring kept = mounted ? MountLabel(s) : std::wstring();

    ResetSession(s);

    ClearScreen();
    Banner();
    Line(L"");
    Line(L"  \x1b[1mClosing WINTER.\x1b[0m");
    if (mounted) {
        Detail(L"The image is still mounted: " + kept);
        Detail(L"Start WINTER again to carry on with it.");
    }
    // The screen is not cleared again here: the two lines above are the whole
    // point of the exit, and they would be erased before the window closed.
    return code;
}

// Every screen starts here, and only on entry. Retries never clear, so a typo
// leaves the list the user is reading on screen.
void BeginScreen(const wchar_t* title) {
    ClearScreen();
    Banner();
    Head(title);
}

void Numbered(int index, const std::wstring& label, const std::wstring& note = std::wstring()) {
    std::wstring line = text::Format(L"  \x1b[1m%2d\x1b[0m  %s", index, label.c_str());
    if (!note.empty()) line += L"   \x1b[90m" + note + L"\x1b[0m";
    Line(line);
}

void BackRow() {
    Line(L"");
    Line(L"  \x1b[1m0\x1b[0m  Back");
    Line(L"");
}

// The trail of choices already made, so the user knows where they are.
void Crumb(const std::wstring& text) {
    Line(L"  \x1b[90m" + text + L"\x1b[0m");
    Line(L"");
}

std::wstring Count(long long n, const wchar_t* noun) {
    return text::Format(L"%d %s", (int)n, noun);
}

// Adopts a mount that was left behind by an earlier run. Its name never made
// it into this process, so the index table is read once, and only here: the
// main screen then names the edition instead of printing the path of the
// staging copy an ISO was unpacked into.
void AdoptMount(Session& s, const mount::Entry& entry) {
    s.mountedEntry = entry;
    s.mountName.clear();
    s.mountDesc.clear();

    std::vector<image::Index> table;
    std::string error;
    if (!image::ListIndexes(entry.imageFile, table, error)) return;
    for (const image::Index& index : table) {
        if (index.number != entry.index) continue;
        s.mountName = text::Widen(index.name);
        s.mountDesc = text::Widen(index.description.empty() ? index.name : index.description);
        return;
    }
}

// What the mount is called on screen: the edition name when it is known, and
// the file name alone when it is not.
std::wstring MountLabel(const Session& s) {
    if (!s.mountName.empty()) return s.mountName;
    const std::wstring& file = s.mountedEntry.imageFile;
    const size_t cut = file.find_last_of(L"\\/");
    return cut == std::wstring::npos ? file : file.substr(cut + 1);
}

void DrawMain(const Session& s) {
    BeginScreen(L"");
    // The live image is named directly under the banner, above everything else.
    // A stick or an ISO carries whatever is mounted right now, so the one fact
    // that changes what every entry does stays at the top of the window.
    if (!s.mountedEntry.mountDir.empty()) {
        Line(L"");
        Line(L"  \x1b[33mMounted\x1b[0m  " + MountLabel(s) + L"  \x1b[90mindex " +
             std::to_wstring(s.mountedEntry.index) + L"\x1b[0m");
    }
    Line(L"");
    Line(L"  \x1b[90mImages\x1b[0m  " + paths::Iso());
    Line(L"  \x1b[90mLog\x1b[0m     " + log::CurrentFile());
    Line(L"");
    Line(L"  \x1b[1m1\x1b[0m  Download Windows ISO");
    Line(L"  \x1b[1m2\x1b[0m  Mount / unmount image");
    if (s.mountedEntry.mountDir.empty()) {
        Line(L"  \x1b[90m3  Debloat image              (mount an image first)\x1b[0m");
    } else {
        Line(L"  \x1b[1m3\x1b[0m  Debloat image");
    }
    if (s.mountedEntry.mountDir.empty()) {
        Line(L"  \x1b[90m4  Write bootable USB         (mount an image first)\x1b[0m");
    } else {
        Line(L"  \x1b[1m4\x1b[0m  Write bootable USB");
    }
    if (s.mountedEntry.mountDir.empty()) {
        Line(L"  \x1b[90m5  Build ISO                   (mount an image first)\x1b[0m");
    } else {
        Line(L"  \x1b[1m5\x1b[0m  Build ISO");
    }
    Line(L"  \x1b[1m6\x1b[0m  Credits");
    if (s.mountedEntry.mountDir.empty()) {
        Line(L"  \x1b[1m7\x1b[0m  Clear workspace");
    } else {
        Line(L"  \x1b[90m7  Clear workspace             (unmount the image first)\x1b[0m");
    }
    Line(L"  \x1b[1m0\x1b[0m  Exit");

    // No second copy of the mount fact down here: it is already named under the
    // banner, where it cannot be missed or scrolled past.
    if (!s.catalog.empty()) {
        Line(L"");
        Detail(text::Format(L"%d full images in the catalogue", (int)s.catalog.size()));
    }
    Line(L"");
}

void DrawProducts(const Session& s) {
    BeginScreen(L"Download Windows ISO \x1b[0m\x1b[90m> Choose Windows version");
    Crumb(L"Step 1 of 4");

    const std::vector<std::string> products = Products(s.catalog);
    for (size_t i = 0; i < products.size(); ++i) {
        const size_t n = std::count_if(s.catalog.begin(), s.catalog.end(), [&](const uup::Build& b) {
            return b.product == products[i];
        });
        Numbered((int)i + 1, text::Widen(products[i]), Count((long long)n, L"builds"));
    }
    BackRow();
}

void DrawReleases(const Session& s) {
    BeginScreen(L"Download Windows ISO \x1b[0m\x1b[90m> Choose release");
    Crumb(text::Widen(s.product) + L"   \x1b[90mStep 2 of 4");

    const std::vector<uup::Build> productBuilds = Filter(s.catalog, s.product, std::string(), std::string());
    const std::vector<std::string> releases = Releases(productBuilds);
    for (size_t i = 0; i < releases.size(); ++i) {
        const size_t n = std::count_if(productBuilds.begin(), productBuilds.end(),
                                       [&](const uup::Build& b) { return b.release == releases[i]; });
        Numbered((int)i + 1, text::Widen(releases[i]), Count((long long)n, L"builds"));
    }
    BackRow();
}

void DrawArches(const Session& s) {
    BeginScreen(L"Download Windows ISO \x1b[0m\x1b[90m> Choose architecture");
    Crumb(text::Widen(s.product) + L"  \x1b[90m/\x1b[0m  " + text::Widen(s.release) +
          L"   \x1b[90mStep 3 of 4");

    const std::vector<uup::Build> releaseBuilds =
        Filter(s.catalog, s.product, s.release, std::string());
    const std::vector<std::string> arches = Arches(releaseBuilds);
    for (size_t i = 0; i < arches.size(); ++i) {
        const size_t n = std::count_if(releaseBuilds.begin(), releaseBuilds.end(),
                                       [&](const uup::Build& b) { return b.arch == arches[i]; });
        Numbered((int)i + 1, text::Widen(arches[i]), Count((long long)n, L"builds"));
    }
    BackRow();
}

void DrawBuilds(const Session& s) {
    BeginScreen(L"Download Windows ISO - Choose build");
    Crumb(text::Widen(s.product) + L"  \x1b[90m/\x1b[0m  " + text::Widen(s.release) + L"  \x1b[90m/\x1b[0m  " +
          text::Widen(s.arch) + L"   \x1b[90mStep 4 of 4");

    const size_t shown = std::min(kBuildPreview, s.candidates.size());
    for (size_t i = 0; i < shown; ++i) {
        const uup::Build& b = s.candidates[i];
        Numbered((int)i + 1, text::Widen(b.build), i == 0 ? L"newest" : std::wstring());
    }

    Line(L"");
    if (s.candidates.size() > shown) {
        Detail(text::Format(L"%d builds in this release. Type any build number, e.g. %s,",
                            (int)s.candidates.size(), text::Widen(s.candidates[0].build).c_str()));
        Detail(L"to pick one that is not listed above.");
    } else {
        Detail(L"These are all the builds in this release.");
    }
    Line(L"");
    Line(L"  \x1b[1m0\x1b[0m  Back");
    Line(L"");
}

void DrawLanguages(const Session& s) {
    BeginScreen(L"Download Windows ISO \x1b[0m\x1b[90m> Choose language");
    Crumb(text::Widen(s.build.product) + L"  \x1b[90m/\x1b[0m  " + text::Widen(s.build.release) +
          L"  \x1b[90m/\x1b[0m  " + text::Widen(s.build.build + "  " + s.build.arch));

    // Two columns so the 39 languages fit a stock console without scrolling.
    // The left column carries the first half and the right the rest, keeping
    // the numbering continuous so the two halves read as one list.
    const size_t count = s.languages.size();
    const size_t rows = (count + 1) / 2;
    for (size_t row = 0; row < rows; ++row) {
        std::wstring line = text::Format(L"  \x1b[1m%2d\x1b[0m  %-40s", (int)row + 1,
                                         text::Widen(s.languages[row].label).c_str());
        const size_t right = row + rows;
        if (right < count) {
            line += text::Format(L"  \x1b[1m%2d\x1b[0m  %s", (int)right + 1,
                                 text::Widen(s.languages[right].label).c_str());
        }
        Line(line);
    }
    BackRow();
}

void DrawEditions(const Session& s) {
    BeginScreen(L"Download Windows ISO \x1b[0m\x1b[90m> Choose edition");
    Crumb(text::Widen(s.build.product) + L"  \x1b[90m/\x1b[0m  " + text::Widen(s.build.release) +
          L"  \x1b[90m/\x1b[0m  " + text::Widen(s.build.build + "  " + s.build.arch) +
          L"  \x1b[90m/\x1b[0m  " + text::Widen(s.language.label));

    for (size_t i = 0; i < s.editions.size(); ++i) {
        Numbered((int)i + 1, text::Widen(s.editions[i].label));
    }
    BackRow();
}

void DrawUpdateTreatment(const Session& s) {
    BeginScreen(L"Download Windows ISO \x1b[0m\x1b[90m> Choose image format");
    Crumb(text::Widen(s.build.product) + L"  \x1b[90m/\x1b[0m  " + text::Widen(s.build.release) +
          L"  \x1b[90m/\x1b[0m  " + text::Widen(s.build.build + "  " + s.build.arch) +
          L"  \x1b[90m/\x1b[0m  " + text::Widen(s.edition.label));

    // The default rows on the one the package set actually supports: without
    // this the converter would copy the base tree and the image would keep the
    // base build number, whatever the catalogue advertised.
    Numbered(1, L"Base image only", L"keeps the base build number");
    Numbered(2, L"Integrate the downloaded updates",
             s.level == uup::ConvertLevel::Updates ? L"recommended" : std::wstring());
    Numbered(3, L"Updates plus a solid install.esd", L"like the official media, slower");
    BackRow();
}

// ----------------------------- mount screens -----------------------------

// Builds the candidate list the mount screens offer: finished ISOs beside
// WINTER.exe, plus anything the workspace is still holding.
std::vector<std::wstring> CollectImages() {
    std::vector<std::wstring> out = image::FindImages(paths::Iso());
    for (const std::wstring& found : image::FindImages(paths::Output())) {
        if (std::find(out.begin(), out.end(), found) == out.end()) out.push_back(found);
    }
    return out;
}

void DrawMountRecovery(const Session& s) {
    BeginScreen(L"Mount \x1b[0m\x1b[90m> An image from a previous run is still mounted");
    Crumb(L"DISM will not mount an image twice, so this has to be settled first.");

    int row = 0;
    for (const mount::Entry& entry : s.recovery.entries) {
        ++row;
        const std::wstring name = entry.imageFile;
        Numbered(row, name, L"index " + std::to_wstring(entry.index) + L"   " +
                                 (entry.readWrite ? L"read-write" : L"read-only") + L"   " +
                                 (entry.ok ? L"status ok" : L"status dirty"));
        Detail(L"mounted at " + entry.mountDir);
    }
    for (const std::wstring& folder : s.recovery.orphans) {
        ++row;
        Numbered(row, L"folder left behind: " + folder, L"not mounted by DISM");
    }

    Line(L"");
    Line(L"  Pick the image you want to unmount, then choose commit or discard.");
    BackRow();
}

void DrawMountImage(const Session& s) {
    BeginScreen(L"Mount \x1b[0m\x1b[90m> Choose the image");
    Crumb(L"Every mount is read-write, so the image can be serviced");

    if (s.images.empty()) {
        Detail(L"No .wim, .esd or .iso found in " + paths::Iso() + L" or " + paths::Output() + L".");
        Detail(L"You can type the full path to an image instead.");
    } else {
        for (size_t i = 0; i < s.images.size(); ++i) {
            const std::wstring path = s.images[i];
            const size_t cut = path.find_last_of(L'\\');
            const std::wstring folder = cut == std::wstring::npos ? std::wstring() : path.substr(0, cut);
            const std::wstring name = cut == std::wstring::npos ? path : path.substr(cut + 1);
            Numbered((int)i + 1, name, folder + L"   " + text::HumanBytes(fs::Size(path)));
        }
    }

    Line(L"");
    Detail(L"Type a number, or paste the full path to any .wim, .esd or .iso.");
    Line(L"");
    Line(L"  \x1b[1m0\x1b[0m  Back");
    Line(L"");
}

void DrawMountIndexes(const Session& s) {
    BeginScreen(L"Mount \x1b[0m\x1b[90m> Choose the edition to mount");
    Crumb(s.mountImage);

    for (const image::Index& entry : s.indexes) {
        const std::string label = entry.name.empty() ? entry.description : entry.name;
        Numbered(entry.number, text::Widen(label),
                 entry.size > 0 ? text::HumanBytes(entry.size) : std::wstring());
    }
    BackRow();
}

void DrawMountActive(const Session& s) {
    BeginScreen(L"Mount \x1b[0m\x1b[90m> Image mounted");
    Crumb(MountLabel(s));

    Line(L"  \x1b[90mIndex\x1b[0m    " + std::to_wstring(s.mountedEntry.index));
    Line(L"  \x1b[90mMode\x1b[0m     " + std::wstring(s.mountedEntry.readWrite ? L"read-write"
                                                                          : L"read-only"));
    Line(L"  \x1b[90mFolder\x1b[0m   " + s.mountedEntry.mountDir);
    Line(L"");
    Detail(L"Other menu entries stay locked until this image is unmounted.");
    Line(L"");
    Line(L"  \x1b[1m1\x1b[0m  Unmount and save the changes");
    Line(L"  \x1b[1m2\x1b[0m  Unmount and throw the changes away");
    Line(L"  \x1b[1m0\x1b[0m  Back to the main menu");
    Line(L"");
}

// ----------------------------- debloat screens -----------------------------

void DrawDebloatCategory(const Session& s) {
    BeginScreen(L"Debloat \x1b[0m\x1b[90m> Choose what to remove");

    if (s.mountedEntry.mountDir.empty()) {
        Crumb(L"No image is mounted yet");
        Detail(L"Debloat works on a mounted image so a bad removal can be thrown away.");
        Detail(L"Press 0 and use \"Mount / unmount image\" first.");
    } else {
        Crumb(MountLabel(s) + L"  index " + std::to_wstring(s.mountedEntry.index));
    }

    Line(L"");
    Numbered(1, L"Apps", L"provisioned Store apps");
    Numbered(2, L"Packages", L"the component store");
    Numbered(3, L"Features", L"optional Windows features");
    Line(L"");
    Line(L"  \x1b[1m0\x1b[0m  Back");
    Line(L"");
}

void DrawDebloatTier(const Session& s) {
    BeginScreen((std::wstring(L"Debloat \x1b[0m\x1b[90m> ") +
                 debloat::CategoryName(s.debCat) + L" > Tier").c_str());

    for (int tier = 1; tier <= 4; ++tier) {
        const debloat::Tier row = (tier == 1)   ? debloat::Tier::One
                                  : (tier == 2) ? debloat::Tier::Two
                                  : (tier == 3) ? debloat::Tier::Three
                                                : debloat::Tier::Four;
        Numbered(tier, debloat::TierName(s.debCat, row), debloat::TierDetail(s.debCat, row));
    }
    Line(L"");
    Line(L"  \x1b[90mNothing is written until the mount is unmounted with save.\x1b[0m");
    Line(L"");
    Line(L"  \x1b[1m0\x1b[0m  Back");
    Line(L"");
}

void DrawDebloatList(const Session& s) {
    BeginScreen((std::wstring(L"Debloat \x1b[0m\x1b[90m> ") +
                 debloat::CategoryName(s.debCat) + L" > Choose").c_str());
    Crumb(std::wstring(L"Type what to ") +
          (s.debCat == debloat::Category::Features ? L"disable, as in 1,4,9-12"
                                                  : L"remove, as in 1,4,9-12"));

    for (size_t i = 0; i < s.debPresent.size(); ++i) {
        const debloat::Item& item = s.debPresent[i];
        Numbered((int)i + 1, item.label,
                 item.core ? std::wstring(L"core, ") + debloat::ActionVerb(s.debCat) +
                                 L"ing it will break the image"
                           : item.note);
    }
    Line(L"");
    Line(L"  \x1b[1m0\x1b[0m  Back");
    Line(L"");
}

// The plan a tier produced, shown in full before anything is touched. Long
// lists stop at 30 rows and report the rest as a count. There is no numbered
// row under the list: the plan screen asks the y/n question itself, so "back"
// costs nothing more than answering n.
void DrawDebloatPlan(const Session& s) {
    BeginScreen((std::wstring(L"Debloat \x1b[0m\x1b[90m> ") +
                 debloat::CategoryName(s.debCat) + L" > Confirm").c_str());
    Crumb(MountLabel(s) + L"  index " + std::to_wstring(s.mountedEntry.index));

    const size_t limit = 30;
    for (size_t i = 0; i < s.debPlan.size() && i < limit; ++i) {
        Numbered((int)i + 1, s.debPlan[i].label, s.debPlan[i].note);
    }
    if (s.debPlan.size() > limit) {
        Detail(text::Format(L"... and %d more", (int)(s.debPlan.size() - limit)));
    }

    Line(L"");
    Line(L"  " + Count((long long)s.debPlan.size(), L"items") + L" will be changed:");
    Line(L"  the image is only rewritten when the mount is unmounted with save.");
    Line(L"");
}

// The run screen is a header only: the loop below it drives the progress bar,
// and a failure stops the run so the user sees exactly which item broke.
void DrawDebloatRun(const Session& s) {
    BeginScreen((std::wstring(L"Debloat \x1b[0m\x1b[90m> ") +
                 debloat::CategoryName(s.debCat) + L" > Running").c_str());
    Crumb(MountLabel(s) + L"  index " + std::to_wstring(s.mountedEntry.index));
    Line(L"  " + Count((long long)s.debPlan.size(), L"items") + L" queued.");
    Detail(L"Each step is logged with its exit code before the next one starts.");
    Line(L"");
}

// ----------------------------- build ISO screens -----------------------------

const wchar_t* ModeName(isobuild::ImageMode mode) {
    switch (mode) {
        case isobuild::ImageMode::Esd:
            return L"solid install.esd, smallest, read-only afterwards";
        case isobuild::ImageMode::Split:
            return L"install.swm parts under 4 GB, fits a FAT32 stick";
        case isobuild::ImageMode::Keep:
        default:
            return L"install.wim, largest, stays editable";
    }
}

// The mode the source media already uses. Following it costs one compression
// pass at most and never expands a solid .esd only to compress it again.
isobuild::ImageMode ModeFor(isobuild::SourceImage image) {
    switch (image) {
        case isobuild::SourceImage::Esd:
            return isobuild::ImageMode::Esd;
        case isobuild::SourceImage::Swm:
            return isobuild::ImageMode::Split;
        case isobuild::SourceImage::Wim:
        case isobuild::SourceImage::Unknown:
        default:
            return isobuild::ImageMode::Keep;
    }
}

// The label the finished ISO carries, taken from the source file so the result
// is recognisable beside the ISO it came from and never collides with a build
// of a different source. The backend folds it into the volume-label alphabet
// and the file is named after it.
std::wstring BuildLabel(const Session& s) {
    std::wstring raw = s.isoMedia;
    const size_t cut = raw.find_last_of(L"\\/");
    if (cut != std::wstring::npos) raw = raw.substr(cut + 1);
    const size_t dot = raw.find_last_of(L'.');
    if (dot != std::wstring::npos) raw = raw.substr(0, dot);
    if (raw.empty()) raw = L"WINTER";

    std::wstring out;
    for (wchar_t c : raw) {
        if (out.size() >= 32) break;
        if (c == L' ' || c == L'-' || c == L'.') {
            if (!out.empty() && out.back() != L'_') out.push_back(L'_');
        } else if ((c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z')) {
            out.push_back((wchar_t)towupper(c));
        }
    }
    while (!out.empty() && out.back() == L'_') out.pop_back();
    return out.empty() ? std::wstring(L"WINTER") : out;
}

// The file name of a chosen media ISO. The confirm screens name what a row is
// for, not where it happens to live: a full path ran past the console edge and
// wrapped, and the folder is already shown on the screen that picked the file.
std::wstring MediaLabel(const std::wstring& path) {
    const size_t cut = path.find_last_of(L"\\/");
    return cut == std::wstring::npos ? path : path.substr(cut + 1);
}

// True for a path that ends in .iso, the only media a build can read.
bool IsIsoPath(const std::wstring& path) {
    const std::string lower = text::Lower(text::Narrow(path));
    return lower.size() >= 4 && lower.compare(lower.size() - 4, 4, ".iso") == 0;
}

// ISOs the build screens offer: finished media beside WINTER.exe, plus anything
// the workspace still holds.
std::vector<std::wstring> CollectIsos() {
    std::vector<std::wstring> out;
    for (const std::wstring& folder : {paths::Iso(), paths::Output()}) {
        for (const std::wstring& path : image::FindImages(folder)) {
            if (!IsIsoPath(path)) continue;
            if (std::find(out.begin(), out.end(), path) == out.end()) out.push_back(path);
        }
    }
    return out;
}

void DrawIsoSource(const Session& s) {
    BeginScreen(L"Build ISO \x1b[0m\x1b[90m> Choose the source media");
    Crumb(L"The boot files come from this ISO, the Windows tree from the mount");

    if (s.isoCandidates.empty()) {
        Detail(L"No .iso found in " + paths::Iso() + L" or " + paths::Output() + L".");
        Detail(L"You can type the full path to any .iso instead.");
    } else {
        for (size_t i = 0; i < s.isoCandidates.size(); ++i) {
            const std::wstring path = s.isoCandidates[i];
            const size_t cut = path.find_last_of(L'\\');
            const std::wstring name = cut == std::wstring::npos ? path : path.substr(cut + 1);
            Numbered((int)i + 1, name, text::HumanBytes(fs::Size(path)));
        }
    }

    Line(L"");
    Detail(L"Type a number, or paste the full path to a Windows .iso.");
    Line(L"");
    Line(L"  \x1b[1m0\x1b[0m  Back");
    Line(L"");
}

void DrawIsoPlan(const Session& s) {
    BeginScreen(L"Build ISO \x1b[0m\x1b[90m> Confirm");
    Crumb(MountLabel(s) + L"  index " + std::to_wstring(s.mountedEntry.index));

    const std::wstring label = BuildLabel(s);
    const std::wstring edition = s.mountName.empty() ? std::wstring(L"Windows") : s.mountName;
    Line(L"  \x1b[90mSource\x1b[0m  " + MediaLabel(s.isoMedia));
    Line(L"  \x1b[90mMode\x1b[0m    " + std::wstring(ModeName(s.isoOptions.mode)));
    Line(L"  \x1b[90mImage\x1b[0m   " + edition);
    Line(L"  \x1b[90mLabel\x1b[0m   " + label);
    Line(L"");
    Detail(L"What the mount holds right now is captured into a fresh image,");
    Detail(L"so the build can never contain the image from before the edits.");
    Line(L"");

    const long long need = isobuild::RequiredSpace(s.isoCheck.bytes);
    const long long have = fs::FreeSpace(paths::Iso());
    Line(L"  \x1b[90mNeeds\x1b[0m   about " + text::HumanBytes(need) + L" free");
    Line(L"  \x1b[90mFree\x1b[0m    " + text::HumanBytes(have) + L" in " + paths::Iso());
    Line(L"");
    if (have < need) {
        Warn(L"Not enough free space on that volume; the build would stop early.");
        Line(L"");
    }
}

// Runs the build with one progress line per stage. The backend reports each
// stage before it starts, so the line always names the work in progress.
void RunIsoBuild(Session& s) {
    ClearScreen();
    Banner();
    Head(L"Build ISO \x1b[0m\x1b[90m> Building");
    Crumb(s.isoMedia);

    struct Live {
        std::wstring* stage = nullptr;
    };
    std::wstring stage = L"preparing";
    Live live{&stage};

    const isobuild::Result result = isobuild::Build(
        s.isoMedia, s.mountedEntry.mountDir, s.isoOptions,
        [](const wchar_t* text, void* ctx) {
            Live* state = static_cast<Live*>(ctx);
            *state->stage = text;
            Progress(0, 0, text);
        },
        &live);

    ProgressDone();
    if (!result.ok) {
        Fail(L"Could not build the ISO: " + text::Widen(result.tail));
        Blank();
        Detail(L"The mount and the source ISO are untouched.");
        Pause();
        return;
    }

    Ok(L"Built " + result.isoPath);
    Detail(text::HumanBytes(result.bytes) + L", " + std::wstring(ModeName(s.isoOptions.mode)));
    Blank();
    Detail(L"The mount is still open; unmount it with save to keep the edits.");
    Blank();
    Pause();
}

// ----------------------------- write USB screens -----------------------------

// The sticks that can be written: everything ListDisks marked usable.
std::vector<usb::Disk> UsableDisks(const Session& s) {
    std::vector<usb::Disk> out;
    for (const usb::Disk& disk : s.disks) {
        if (disk.problem.empty()) out.push_back(disk);
    }
    return out;
}

std::wstring DiskName(const usb::Disk& disk) {
    return L"disk " + std::to_wstring(disk.number) + L"  " + disk.model;
}

// The label the stick carries: the Windows version and the release the media is
// for, so two sticks from different builds are told apart at a glance. A FAT32
// volume label is capped at 11 characters, which is why the build number cannot
// join them on the label itself; it stays in the name shown on screen.
std::wstring LabelFromMedia(const std::wstring& media) {
    std::wstring raw = media;
    const size_t cut = raw.find_last_of(L"\\/");
    if (cut != std::wstring::npos) raw = raw.substr(cut + 1);
    const size_t dot = raw.find_last_of(L'.');
    if (dot != std::wstring::npos) raw = raw.substr(0, dot);
    if (raw.empty()) return L"WINTER";

    const auto digit = [](wchar_t c) { return c >= L'0' && c <= L'9'; };

    // Build number: the first standalone run of five digits, as in "26300".
    long long build = 0;
    for (size_t i = 0; i + 5 <= raw.size(); ++i) {
        bool run = true;
        for (size_t k = 0; k < 5; ++k) run = run && digit(raw[i + k]);
        if (!run) continue;
        if (i > 0 && digit(raw[i - 1])) continue;
        if (i + 5 < raw.size() && digit(raw[i + 5])) continue;
        for (size_t k = 0; k < 5; ++k) build = build * 10 + (raw[i + k] - L'0');
        break;
    }

    // Release token: two digits, an H and the half, as in "26H2".
    std::wstring release;
    for (size_t i = 0; i + 4 <= raw.size(); ++i) {
        if (!digit(raw[i]) || !digit(raw[i + 1])) continue;
        if (raw[i + 2] != L'H' && raw[i + 2] != L'h') continue;
        if (raw[i + 3] != L'1' && raw[i + 3] != L'2') continue;
        if (i > 0 && digit(raw[i - 1])) continue;
        release.push_back(raw[i]);
        release.push_back(raw[i + 1]);
        release.push_back(L'H');
        release.push_back(raw[i + 3]);
        break;
    }
    if (release.empty() && build > 0) release = std::to_wstring(build);

    // The build alone names the version: 22000 and above is Windows 11.
    std::wstring out = L"W";
    if (build >= 22000) {
        out += L"11";
    } else if (build > 0) {
        out += L"10";
    }
    if (!release.empty()) out += L"_" + release;

    if (out.size() > 11) out.resize(11);
    while (!out.empty() && out.back() == L'_') out.pop_back();
    return out.empty() ? std::wstring(L"WINTER") : out;
}

const wchar_t* LayoutName(usb::Layout layout) {
    return layout == usb::Layout::UefiGpt ? L"FAT32, GPT, UEFI" : L"FAT32, MBR, BIOS";
}

// The boot mode is the one choice the media cannot make for the user: a stick
// that boots in an old BIOS machine and one that boots under UEFI carry the
// same files, but a different partition table and boot sector.
void DrawUsbLayout(const Session& s) {
    BeginScreen(L"Write USB \x1b[0m\x1b[90m> How should it boot?");
    Crumb(s.usbMedia);

    Line(L"  \x1b[90mThe files are the same either way; only the partition table\x1b[0m");
    Line(L"  \x1b[90mand the boot code differ. Pick what the target machine uses.\x1b[0m");
    Line(L"");
    Numbered(1, L"UEFI", L"GPT, FAT32, for anything made after 2012");
    Numbered(2, L"BIOS (legacy)", L"MBR, FAT32, for older machines and VMs");
    Line(L"");
    Line(L"  \x1b[90mNot sure? Check whether the firmware screen says UEFI or Legacy.\x1b[0m");
    BackRow();
}

void DrawUsbSource(const Session& s) {
    BeginScreen(L"Write USB \x1b[0m\x1b[90m> Choose the source media");
    Crumb(L"The Windows image comes from the mount, the boot files from this ISO");

    if (s.usbIsos.empty()) {
        Detail(L"No .iso found in " + paths::Iso() + L" or " + paths::Output() + L".");
        Detail(L"You can type the full path to any .iso instead.");
    } else {
        for (size_t i = 0; i < s.usbIsos.size(); ++i) {
            const std::wstring path = s.usbIsos[i];
            const size_t cut = path.find_last_of(L'\\');
            const std::wstring name = cut == std::wstring::npos ? path : path.substr(cut + 1);
            Numbered((int)i + 1, name, text::HumanBytes(fs::Size(path)));
        }
    }

    Line(L"");
    Detail(L"Type a number, or paste the full path to a Windows .iso.");
    Line(L"");
    Line(L"  \x1b[1m0\x1b[0m  Back");
    Line(L"");
}

void DrawUsbDisk(const Session& s) {
    BeginScreen(L"Write USB \x1b[0m\x1b[90m> Choose the stick");
    Crumb(s.usbMedia);

    const std::vector<usb::Disk> usable = UsableDisks(s);
    if (usable.empty()) {
        Detail(L"No removable USB disk of 8 GB or more is attached.");
        Detail(L"Everything that was found is listed below with the reason it is unusable.");
    } else {
        int row = 0;
        for (const usb::Disk& disk : s.disks) {
            if (!disk.problem.empty()) continue;
            Numbered(++row, DiskName(disk),
                     text::HumanBytes(disk.bytes) + L"   " + disk.bus);
        }
    }

    bool anyProblem = false;
    for (const usb::Disk& disk : s.disks) {
        if (disk.problem.empty()) continue;
        if (!anyProblem) {
            Line(L"");
            Line(L"  \x1b[90mNot usable\x1b[0m");
            anyProblem = true;
        }
        Line(L"  \x1b[90m  -  disk " + std::to_wstring(disk.number) + L"  " + disk.model +
             L"   " + text::HumanBytes(disk.bytes) + L"   " + disk.problem + L"\x1b[0m");
    }

    Line(L"");
    Detail(L"The whole disk is erased and repartitioned, so only a spare stick qualifies.");
    Line(L"");
    Line(L"  \x1b[1m0\x1b[0m  Back");
    Line(L"");
}

void DrawUsbPlan(const Session& s) {
    BeginScreen(L"Write USB \x1b[0m\x1b[90m> Confirm");
    Crumb(MountLabel(s) + L"  index " + std::to_wstring(s.mountedEntry.index));

    const std::wstring edition = s.mountName.empty() ? std::wstring(L"Windows") : s.mountName;
    Line(L"  \x1b[90mImage\x1b[0m   " + edition + L"   \x1b[90mfrom the live mount\x1b[0m");
    Line(L"  \x1b[90mMedia\x1b[0m   " + MediaLabel(s.usbMedia));
    Line(L"  \x1b[90mLabel\x1b[0m   " + s.usbPlan.label);
    Line(L"  \x1b[90mLayout\x1b[0m  " + std::wstring(LayoutName(s.usbPlan.layout)));
    Line(L"  \x1b[90mCopies\x1b[0m  the debloated image from the live mount");
    Line(L"");
    Line(L"  \x1b[90mTarget\x1b[0m  " + DiskName(s.usbTarget));
    Line(L"  \x1b[90mSize\x1b[0m    " + text::HumanBytes(s.usbTarget.bytes));
    Line(L"  \x1b[90mNeeds\x1b[0m   " + text::HumanBytes(s.usbPlan.need));
    Line(L"");

    if (s.usbPlan.need + (16LL * 1024 * 1024) > s.usbTarget.bytes) {
        Warn(L"The media is larger than the stick; nothing would fit.");
        Line(L"");
        BackRow();
        return;
    }

    Line(L"  \x1b[1;31mEverything on this disk is erased.\x1b[0m");
    Line(L"");
}

// Joins the two halves of a stick: the media tree from the chosen ISO, and the
// image from the live mount. The capture happens here rather than at build time
// so the stick always holds what the mount holds right now.
bool StageUsbTree(Session& s, std::string& error) {
    const std::wstring stage = usb::StagingDir();

    // A tree that is already complete is the tree that was last written. Rebuilding
    // it would discard a verified install image and pay the whole staging cost
    // again, so an intact one is reused as it stands. The check is the same one
    // the write itself uses, which keeps the two from disagreeing.
    if (fs::DirExists(stage)) {
        usb::Plan existing = usb::Inspect(stage, s.usbPlan.label);
        if (existing.ok) {
            log::Step(L"usb: reuse staged tree", 0, stage);
            return true;
        }
    }

    fs::RemoveTree(stage);
    paths::Ensure(stage);

    if (!isobuild::UnpackMedia(s.usbMedia, stage, error)) return false;

    // The unpacked install image is replaced by the captured one, so the source
    // layout never decides what the stick carries.
    const std::wstring sources = paths::Join(stage, L"sources");
    for (const std::wstring& file : fs::ListFiles(sources)) {
        const std::wstring lower = text::Widen(text::Lower(text::Narrow(file)));
        if (lower.rfind(L"install.", 0) == 0) fs::RemoveFile(paths::Join(sources, file));
    }

    // Export from the mounted image rather than capturing the mount folder.
    // The folder is a forest of sparse files whose data lives in the backing
    // image, so a capture of it writes holes and a 750 MB "image" that installs
    // nothing. Export reads the image itself, which holds the real payload.
    const std::wstring target = paths::Join(sources, L"install.wim");
    if (!isobuild::ExportMedia(s.mountedEntry.imageFile, s.mountedEntry.index, target, error)) {
        return false;
    }

    return true;
}

// Runs the write. Staging is always thrown away afterwards, so an interrupted
// run cannot leave gigabytes behind or be picked up by the next one.
void RunUsbWrite(Session& s) {
    ClearScreen();
    Banner();
    Head(L"Write USB \x1b[0m\x1b[90m> Writing");
    Crumb(MountLabel(s) + L" to " + DiskName(s.usbTarget));

    std::string error;
    bool ok = false;

    {
        Spinner spin(L"staging the media tree");
        ok = StageUsbTree(s, error);
    }

    if (!ok) {
        Fail(L"Could not stage the media: " + text::Widen(error));
        Blank();
        fs::RemoveTree(usb::StagingDir());
        Pause();
        return;
    }

    // Two last checks on the staged tree: it must still look like setup media,
    // and the layout has to be settled before a partition table is written.
    usb::Plan plan = usb::Inspect(usb::StagingDir(), s.usbPlan.label);
    if (!plan.ok) {
        Fail(L"The staged media is not usable: " + text::Widen(plan.error));
        Blank();
        fs::RemoveTree(usb::StagingDir());
        Pause();
        return;
    }

    // The layout on the confirm screen is what the user agreed to erase the
    // disk for. It is pinned here so a later staging step cannot quietly swap
    // NTFS for FAT32; the staged image only decides how it is packaged.
    plan.layout = s.usbPlan.layout;
    plan.layoutPinned = true;

    if (!usb::Prepare(plan, error)) {
        Fail(L"The image could not be prepared: " + text::Widen(error));
        Blank();
        fs::RemoveTree(usb::StagingDir());
        Pause();
        return;
    }

    // A short, explicit readback before the erase: the layout the user
    // approved, and the shape the image actually ended up in. When the two
    // are stated side by side, a mismatch is visible instead of implied.
    {
        const std::wstring sources = paths::Join(usb::StagingDir(), L"sources");
        long long wimBytes = 0;
        int swmParts = 0;
        bool esd = false;
        for (const std::wstring& name : fs::ListFiles(sources)) {
            const std::wstring lower = text::Widen(text::Lower(text::Narrow(name)));
            if (lower == L"install.wim") {
                wimBytes = fs::Size(paths::Join(sources, name));
            } else if (lower.rfind(L"install", 0) == 0 &&
                       lower.find(L".swm") != std::wstring::npos) {
                ++swmParts;
            } else if (lower == L"install.esd") {
                esd = true;
            }
        }

        std::wstring shape;
        if (esd) {
            shape = L"install.esd";
        } else if (swmParts > 0) {
            shape = L"install.wim split into " + std::to_wstring(swmParts) + L" parts";
        } else if (wimBytes > 0) {
            shape = L"install.wim " + text::HumanBytes(wimBytes);
        } else {
            shape = L"no install image yet";
        }

        // The layout cannot differ from what was approved: it is pinned to
        // that choice before Prepare runs, so printing it twice only raised
        // the question of why the same words appeared on two rows. One row
        // states how the stick is shaped, the next what goes on it.
        Line(L"  \x1b[90mLayout\x1b[0m  " + std::wstring(LayoutName(plan.layout)));
        Line(L"  \x1b[90mImage\x1b[0m   " + shape);
        Line(L"");
    }

    struct Live {
        const wchar_t* stage = L"";
    } live;

    usb::Progress progress;
    progress.step = [](const wchar_t* stage, void* ctx) {
        static_cast<Live*>(ctx)->stage = stage;
        Progress(0, 0, stage);
    };
    progress.bytes = [](long long done, long long total, void* ctx) {
        Progress(done, total, static_cast<Live*>(ctx)->stage);
    };
    progress.ctx = &live;

    Progress(0, 0, L"preparing");
    std::wstring report;
    const bool written = usb::Write(s.usbTarget, plan, progress, error, report);
    if (written) ProgressDone();

    Blank();
    if (!written) {
        Fail(L"Could not write the stick: " + text::Widen(error));
        Detail(L"The staged media was kept only until this message; nothing else changed.");
    } else {
        Ok(L"Wrote the stick on " + DiskName(s.usbTarget) + L".");
        Detail(std::wstring(LayoutName(plan.layout)) + L", " +
               (report.empty() ? text::HumanBytes(plan.need) : report) + L" verified on the stick");
    }

    fs::RemoveTree(usb::StagingDir());
    Blank();
    Pause();
}

// ----------------------------- cleanup -----------------------------

// Cleanup is deliberately one action, not a list: it deletes the whole private
// workspace, logs included, and nothing else. Finished images live beside
// WINTER.exe on purpose, so they are never in reach of this and survive a wipe
// by construction.
int RunCleanup(Session& s) {
    BeginScreen(L"Cleanup \x1b[0m\x1b[90m> Clear the workspace");

    // A mounted image lives inside the workspace. Deleting the tree under it
    // would rip the mount out of DISM's hands, so this refuses instead.
    if (!s.mountedEntry.mountDir.empty()) {
        Line(L"  An image is mounted, and its folder is inside the workspace.");
        Line(L"  Clearing the workspace now would pull the mount out from under DISM.");
        Blank();
        Detail(L"at " + s.mountedEntry.mountDir);
        Detail(L"Unmount it with menu 3, then run this again.");
        Blank();
        Pause();
        return 0;
    }

    const std::wstring root = paths::Root();
    if (!fs::DirExists(root)) {
        Line(L"  There is nothing to clear.");
        Blank();
        Detail(L"the workspace at " + root);
        Blank();
        Pause();
        return 0;
    }

    // Walk the tree once, both to total it and to name the cost before asking,
    // so the confirmation is about real contents rather than an assumption.
    long long total = 0;
    int files = 0;
    for (const std::wstring& file : fs::FindRecursive(root, L"*")) {
        const long long size = fs::Size(file);
        if (size > 0) total += size;
        ++files;
    }

    Line(L"  \x1b[90mWorkspace\x1b[0m  " + root);
    Line(L"  \x1b[90mDeletes\x1b[0m    " + text::Format(L"%d files, %s", files,
                                                        text::HumanBytes(total).c_str()));
    Line(L"  \x1b[90mKept\x1b[0m       finished images beside WINTER.exe, and WINTER.exe itself");
    Line(L"");
    Detail(L"Packages, build output, unpacked tools, staged backups, mounts and logs.");
    Detail(L"Every one of them is rebuilt or re-downloaded the next time it is needed.");
    Line(L"");

    if (!Confirm(L"Delete everything in " + root + L"?")) {
        Blank();
        Detail(L"Nothing was deleted.");
        Blank();
        Pause();
        return 0;
    }

    ClearScreen();
    Banner();
    Head(L"Cleanup \x1b[0m\x1b[90m> Clearing the workspace");
    Crumb(root);
    Line(L"  Deleting " + text::HumanBytes(total) + L" ...");
    Line(L"");

    // Logged before the logs go, so the record shows the wipe even when the
    // delete is only partial. The log file sits inside the tree being removed.
    log::Step(L"cleanup: workspace", 0, text::Format(L"%d files, %lld bytes", files, total));

    const bool removed = fs::RemoveTree(root);

    if (!removed && (fs::DirExists(root) || fs::FileExists(root))) {
        Fail(L"Could not delete everything in " + root);
        Blank();
        Detail(L"Something still has files open there. Unmount any image, close");
        Detail(L"anything else using the workspace, and run this again.");
        Blank();
        Detail(L"What was deleted is gone; running it again finishes the rest.");
        Blank();
        Pause();
        return 0;
    }

    // Rebuild the named roots and reopen the log, so no later feature has to
    // care that a wipe ran.
    paths::Init();
    log::Init();

    Ok(L"Deleted " + text::HumanBytes(total) + L".");
    Blank();
    Detail(L"The workspace is empty again, and every cache refills on demand.");
    Blank();
    Pause();
    return 0;
}

// ----------------------------- input -----------------------------

// Re-prompts in place on a typo instead of redrawing the screen. False only
// when the console is gone.
bool Ask(int lo, int hi, int& value) {
    for (;;) {
        if (ReadInt(value, lo, hi, L"  Select: ")) return true;
        if (InputClosed()) return false;
        Warn(L"Enter a number from the list.");
    }
}

bool ReadNumber(const std::wstring& raw, int& value) {
    if (raw.empty()) return false;
    wchar_t* end = nullptr;
    const long parsed = wcstol(raw.c_str(), &end, 10);
    if (end == raw.c_str() || *end != L'\0') return false;
    value = (int)parsed;
    return true;
}

// ----------------------------- download flow -----------------------------

// Short name for the confirm summary, matching the "Choose image format" rows.
std::wstring FormatLabel(uup::ConvertLevel level) {
    switch (level) {
        case uup::ConvertLevel::Base:
            return L"Base image only";
        case uup::ConvertLevel::UpdatesAndEsd:
            return L"Updates plus a solid install.esd";
        case uup::ConvertLevel::Updates:
        default:
            return L"Integrate the downloaded updates";
    }
}

void RunDownload(Session& s, const uup::KeyName& language, const uup::KeyName& edition) {
    ClearScreen();
    Banner();
    Head(L"Download Windows ISO \x1b[0m\x1b[90m> Confirm");

    // Two volumes matter now: the workspace holds the packages and the media
    // tree while the image is assembled, and the exe's folder receives the
    // finished ISO. Either one running out aborts the run late and expensively.
    const long long freeWork = fs::FreeSpace(paths::Root());
    const long long freeOut = fs::FreeSpace(paths::Iso());

    Line(L"  Product   " + text::Widen(s.build.product));
    Line(L"  Release   " + text::Widen(s.build.release));
    Line(L"  Build     " + text::Widen(s.build.build + "  " + s.build.arch));
    Line(L"  Language  " + text::Widen(language.label));
    Line(L"  Edition   " + text::Widen(edition.label));
    Line(L"  Format    " + FormatLabel(s.level));
    Line(L"  Output    " + paths::Iso());
    Line(L"");
    Line(L"  Free space, workspace: " + text::HumanBytes(freeWork) + L"   (needs about 20 GB)");
    Line(L"  Free space, output:    " + text::HumanBytes(freeOut) + L"   (needs about 6 GB)");
    Line(L"");

    bool tooTight = false;
    if (freeWork >= 0 && freeWork < (20LL << 30)) {
        Warn(L"Not enough room for the packages and media tree in " + paths::Root() + L".");
        tooTight = true;
    }
    if (freeOut >= 0 && freeOut < (6LL << 30)) {
        Warn(L"Not enough room for the finished image in " + paths::Iso() + L".");
        tooTight = true;
    }
    if (tooTight) {
        Line(L"  Free space on a different volume first, then try again.");
        Line(L"");
        return;
    }

    if (!Confirm(L"Download and build this ISO?")) {
        Line(L"  Cancelled.");
        return;
    }

    // ---------------- packages ----------------
    std::string error;
    std::vector<uup::Package> packages;
    Line(L"");
    Line(L"  Resolving the package list ...");
    if (!uup::LoadPackages(s.build.uuid, language.key, edition.key, packages, error)) {
        Fail(L"Could not resolve the package list: " + text::Widen(error));
        Pause();
        return;
    }

    long long totalBytes = 0;
    for (const uup::Package& p : packages) totalBytes += p.size;

    Ok(text::Format(L"%d packages, %s", (int)packages.size(),
                    text::HumanBytes(totalBytes).c_str()));

    const std::wstring stage =
        paths::Join(paths::Uup(), text::Widen(s.build.build + "-" + s.build.arch));
    const std::wstring packageDir = paths::Join(stage, L"packages");
    Detail(L"Staging: " + packageDir);

    // ---------------- download ----------------
    Line(L"");
    Line(L"  Downloading ...");

    // One row for the whole run, the same shape as debloat: a Detail line per
    // package scrolled the console and pushed the counters off screen. The
    // engine takes plain function pointers, so the counters live outside the
    // lambdas and are shared through static storage.
    static int fileIndex = 0;
    static int fileTotal = 0;
    static std::wstring fileLabel;
    auto onFile = [](int index, int total, const std::string& /*name*/) {
        fileIndex = index + 1;
        fileTotal = total;
        fileLabel = text::Format(L"%d / %d files", fileIndex, fileTotal);
    };
    auto onBytes = [](long long done, long long total) {
        Progress(done, total, fileLabel.empty() ? std::wstring(L"downloading") : fileLabel);
    };

    // Signed links expire within minutes, so the engine asks for a new list
    // whenever its URLs have gone stale or a file is refused.
    struct RefreshContext {
        std::string uuid;
        std::string language;
        std::string edition;
    } context{s.build.uuid, language.key, edition.key};

    auto refetch = [](void* raw, std::vector<uup::Package>& out, std::string& why) {
        const RefreshContext* c = static_cast<const RefreshContext*>(raw);
        return uup::LoadPackages(c->uuid, c->language, c->edition, out, why);
    };

    uup::RefreshOptions refresh;
    refresh.fetch = refetch;
    refresh.ctx = &context;

    const uup::DownloadReport report =
        uup::DownloadPackages(packages, packageDir, onFile, onBytes, refresh);
    ProgressDone();

    Line(L"");
    Ok(text::Format(L"%d of %d files verified", report.filesDone, report.filesTotal));

    if (report.filesFailed > 0) {
        Fail(text::Format(L"%d files could not be downloaded", report.filesFailed));
        for (const std::string& name : report.failed) Detail(text::Widen(name));
        Blank();
        Line(L"  The verified files are kept, so running this again resumes instead of restarting.");
        Pause();
        return;
    }

    // ---------------- conversion ----------------
    ClearScreen();
    Banner();
    Head(L"Building the ISO");

    Line(L"  This runs the official UUP converter and typically takes 15-40 minutes.");
    Line(L"  It runs windowless; the live line below shows the current step, the bytes");
    Line(L"  written and the elapsed time.");
    Line(L"");

    uup::ConvertOptions options;
    options.level = s.level;
    const uup::ConvertResult result = uup::Convert(s.build, language, edition, packageDir, options);
    Line(L"");
    if (!result.ok) {
        Fail(L"Conversion failed.");
        if (!result.tail.empty()) Detail(text::Widen(result.tail));
        Blank();
        Detail(L"The downloaded packages are kept in: " + packageDir);
        Pause();
        return;
    }

    Ok(L"ISO ready: " + result.isoPath);
    const long long size = fs::Size(result.isoPath);
    Detail(text::HumanBytes(size));

    // Binaries cannot clean their own folder, but the staging set is large and
    // no longer needed once the ISO is verified on disk.
    Blank();
    if (Confirm(L"Delete the downloaded package staging folder now?")) {
        if (fs::RemoveTree(stage)) {
            Ok(L"Staging cleared.");
        } else {
            Warn(L"Some staged files were in use and were left behind: " + stage);
        }
    } else {
        Detail(L"Kept: " + stage);
    }

    Pause();
}

// Loads the language list for the chosen build and moves to that screen.
// Returns false when the list could not be fetched.
bool EnterLanguages(Session& s) {
    ClearScreen();
    Banner();
    Head(L"Download Windows ISO \x1b[0m\x1b[90m> Choose language");
    Crumb(text::Widen(s.build.product) + L"  \x1b[90m/\x1b[0m  " + text::Widen(s.build.release) +
          L"  \x1b[90m/\x1b[0m  " + text::Widen(s.build.build + "  " + s.build.arch));
    Line(L"  Fetching languages ...");

    std::string error;
    if (!uup::LoadLanguages(s.build.uuid, s.languages, error)) {
        Fail(L"Could not list languages: " + text::Widen(error));
        Blank();
        Pause();
        return false;
    }
    return true;
}

}  // namespace

int Run() {
    Session session;

    // A previous run that was killed mid-servicing leaves an entry in DISM's
    // own mount table, and DISM refuses to mount that image again until it is
    // cleared. Settling it before the menu appears is what keeps every later
    // mount from failing for a reason the user cannot see.
    session.screen = Screen::MountRecovery;

    while (true) {
        switch (session.screen) {
            case Screen::Main: {
                DrawMain(session);
                int choice = -1;
                if (!Ask(0, 7, choice)) return Finish(session, 0);
                if (choice == 0) return Finish(session, 0);
                if (choice == 6) {
                    session.screen = Screen::Credits;
                    break;
                }
                if (choice == 7) {
                    session.screen = Screen::Cleanup;
                    break;
                }

                // Hard guard: a mounted image owns the workspace until it is
                // unmounted, so nothing that writes images may run beside it.
                // Debloat and Build ISO are the exceptions: both service the
                // live mount on purpose, so a bad change can still be thrown
                // away and the build never writes to the image at all.
                if (!session.mountedEntry.mountDir.empty() && choice != 2 && choice != 3 &&
                    choice != 4 && choice != 5) {
                    Warn(L"An image is mounted. Unmount it before using that entry.");
                    Blank();
                    Pause();
                    break;
                }

                if (choice == 2) {
                    // Route by what actually exists: a live mount goes to its
                    // own screen, otherwise the user picks an image to mount.
                    if (!session.mountedEntry.mountDir.empty()) {
                        session.screen = Screen::MountActive;
                        break;
                    }
                    session.images = CollectImages();
                    session.screen = Screen::MountImage;
                    break;
                }
                if (choice == 3) {
                    // Debloat always works on the live mount: one flow, and it
                    // can never service a different image than the one mounted.
                    if (session.mountedEntry.mountDir.empty()) {
                        Warn(L"No image is mounted.");
                        Blank();
                        Detail(L"Debloat changes a mounted image so a bad removal can be discarded.");
                        Detail(L"Mount one first with \"Mount / unmount image\".");
                        Blank();
                        Pause();
                        break;
                    }
                    session.debCat = debloat::Category::Apps;
                    session.debPresent.clear();
                    session.debPlan.clear();
                    session.debCustom = false;
                    session.screen = Screen::DebloatCategory;
                    break;
                }
                if (choice == 4) {
                    // A stick carries the live image, so there has to be one:
                    // writing a stick from an unserviced source would quietly
                    // undo the debloat the user just did.
                    if (session.mountedEntry.mountDir.empty()) {
                        Warn(L"No image is mounted.");
                        Blank();
                        Detail(L"The stick carries the mounted image, so it has to be live.");
                        Detail(L"Mount one first with \"Mount / unmount image\".");
                        Blank();
                        Pause();
                        break;
                    }

                    // The boot files come from a real ISO. The one the mount
                    // came from is the natural default when it is still there.
                    session.usbIsos = CollectIsos();
                    session.usbPlan = usb::Plan();
                    session.usbTarget = usb::Disk();

                    // The disks are read once here rather than on the picker
                    // screen, so both routes to it - the mount's own ISO and a
                    // hand-picked one - see the same list. A failure to read
                    // them is reported now instead of as an empty picker.
                    std::string listError;
                    if (!usb::ListDisks(session.disks, listError)) {
                        Fail(L"Could not list the disks: " + text::Widen(listError));
                        Blank();
                        Pause();
                        break;
                    }

                    if (IsIsoPath(session.mountOrigin) && fs::FileExists(session.mountOrigin)) {
                        session.usbMedia = session.mountOrigin;
                        session.screen = Screen::UsbDisk;
                        break;
                    }
                    session.screen = Screen::UsbSource;
                    break;
                }
                if (choice == 5) {
                    // A build always reads the live mount, so the same guard as
                    // debloat applies: no mount, nothing to capture.
                    if (session.mountedEntry.mountDir.empty()) {
                        Warn(L"No image is mounted.");
                        Blank();
                        Detail(L"A build captures the mounted image, so the edits have to be live.");
                        Detail(L"Mount one first with \"Mount / unmount image\".");
                        Blank();
                        Pause();
                        break;
                    }

                    // The mount's own ISO is the natural source: it brings the
                    // matching boot files and media tree. Only a mount that
                    // came from a bare .wim or .esd, or whose ISO has since
                    // been moved, has to be pointed at a source by hand.
                    if (IsIsoPath(session.mountOrigin) && fs::FileExists(session.mountOrigin)) {
                        session.isoMedia = session.mountOrigin;
                        session.screen = Screen::IsoPlan;
                        break;
                    }
                    session.isoCandidates = CollectIsos();
                    session.screen = Screen::IsoSource;
                    break;
                }

                if (!session.catalogLoaded) {
                    ClearScreen();
                    Banner();
                    Head(L"Loading the build catalogue");
                    Line(L"  Querying UUP dump ...");
                    std::string error;
                    if (!uup::LoadCatalog(session.catalog, error)) {
                        Fail(L"Could not load the catalogue: " + text::Widen(error));
                        Blank();
                        Detail(L"Check the logs for the failing query:");
                        Detail(log::CurrentFile());
                        Pause();
                        break;
                    }
                    session.catalogLoaded = true;
                }
                session.screen = Screen::DownloadProduct;
                break;
            }

            case Screen::DownloadProduct: {
                const std::vector<std::string> products = Products(session.catalog);
                if (products.empty()) {
                    session.screen = Screen::Main;
                    break;
                }
                DrawProducts(session);
                int choice = -1;
                if (!Ask(0, (int)products.size(), choice)) return Finish(session, 0);
                if (choice == 0) {
                    session.screen = Screen::Main;
                    break;
                }
                session.product = products[(size_t)choice - 1];
                session.screen = Screen::DownloadRelease;
                break;
            }

            case Screen::DownloadRelease: {
                const std::vector<std::string> releases =
                    Releases(Filter(session.catalog, session.product, std::string(), std::string()));
                if (releases.empty()) {
                    session.screen = Screen::DownloadProduct;
                    break;
                }
                DrawReleases(session);
                int choice = -1;
                if (!Ask(0, (int)releases.size(), choice)) return Finish(session, 0);
                if (choice == 0) {
                    session.screen = Screen::DownloadProduct;
                    break;
                }
                session.release = releases[(size_t)choice - 1];
                session.screen = Screen::DownloadArch;
                break;
            }

            case Screen::DownloadArch: {
                const std::vector<std::string> arches =
                    Arches(Filter(session.catalog, session.product, session.release, std::string()));
                if (arches.empty()) {
                    session.screen = Screen::DownloadRelease;
                    break;
                }
                DrawArches(session);
                int choice = -1;
                if (!Ask(0, (int)arches.size(), choice)) return Finish(session, 0);
                if (choice == 0) {
                    session.screen = Screen::DownloadRelease;
                    break;
                }
                session.arch = arches[(size_t)choice - 1];
                session.candidates =
                    Filter(session.catalog, session.product, session.release, session.arch);
                session.screen = Screen::DownloadBuild;
                break;
            }

            case Screen::DownloadBuild: {
                if (session.candidates.empty()) {
                    session.screen = Screen::DownloadArch;
                    break;
                }
                DrawBuilds(session);

                // One prompt takes either a row number or any build number.
                int picked = -1;
                for (;;) {
                    const std::wstring raw = text::Trim(ReadLine(L"  Select: "));
                    if (InputClosed()) return Finish(session, 0);
                    if (raw.empty()) {
                        Warn(L"Type a row number, or a build number such as " +
                             text::Widen(session.candidates[0].build) + L".");
                        continue;
                    }
                    if (raw == L"0") {
                        picked = 0;
                        break;
                    }
                    if (raw.size() < 4) {
                        int row = -1;
                        if (ReadNumber(raw, row) && row >= 1 &&
                            row <= (int)session.candidates.size()) {
                            picked = row;
                            break;
                        }
                    }

                    // A build number: exact match first, otherwise a prefix such
                    // as "26100" picks the newest build on that line.
                    const std::string typed = text::Narrow(raw);
                    size_t hit = session.candidates.size();
                    for (size_t i = 0; i < session.candidates.size(); ++i) {
                        if (session.candidates[i].build == typed) {
                            hit = i;
                            break;
                        }
                    }
                    if (hit == session.candidates.size()) {
                        for (size_t i = 0; i < session.candidates.size(); ++i) {
                            if (BuildMatches(session.candidates[i].build, typed)) {
                                hit = i;
                                break;
                            }
                        }
                    }
                    if (hit < session.candidates.size()) {
                        picked = (int)hit + 1;
                        break;
                    }
                    Warn(L"No build matches " + raw + L" in this release.");
                }

                if (picked == 0) {
                    session.screen = Screen::DownloadArch;
                    break;
                }
                session.build = session.candidates[(size_t)picked - 1];
                if (!EnterLanguages(session)) break;
                session.screen = Screen::DownloadLanguage;
                break;
            }

            case Screen::DownloadLanguage: {
                DrawLanguages(session);
                int choice = -1;
                if (!Ask(0, (int)session.languages.size(), choice)) return Finish(session, 0);
                if (choice == 0) {
                    session.screen = Screen::DownloadBuild;
                    break;
                }

                session.language = session.languages[(size_t)choice - 1];

                ClearScreen();
                Banner();
                Head(L"Download Windows ISO \x1b[0m\x1b[90m> Choose edition");
                Crumb(text::Widen(session.build.product) + L"  \x1b[90m/\x1b[0m  " +
                      text::Widen(session.build.release) + L"  \x1b[90m/\x1b[0m  " +
                      text::Widen(session.build.build + "  " + session.build.arch) +
                      L"  \x1b[90m/\x1b[0m  " + text::Widen(session.language.label));
                Line(L"  Fetching editions ...");

                std::string error;
                if (!uup::LoadEditions(session.build.uuid, session.language.key, session.editions,
                                       error)) {
                    Fail(L"Could not list editions: " + text::Widen(error));
                    Blank();
                    Pause();
                    break;
                }
                session.screen = Screen::DownloadEdition;
                break;
            }

            case Screen::DownloadEdition: {
                DrawEditions(session);
                int choice = -1;
                if (!Ask(0, (int)session.editions.size(), choice)) return Finish(session, 0);
                if (choice == 0) {
                    session.screen = Screen::DownloadLanguage;
                    break;
                }

                session.edition = session.editions[(size_t)choice - 1];
                session.screen = Screen::DownloadUpdate;
                break;
            }

            case Screen::DownloadUpdate: {
                DrawUpdateTreatment(session);
                int choice = -1;
                if (!Ask(0, 3, choice)) return Finish(session, 0);
                if (choice == 0) {
                    session.screen = Screen::DownloadEdition;
                    break;
                }

                session.level = choice == 1   ? uup::ConvertLevel::Base
                                : choice == 2 ? uup::ConvertLevel::Updates
                                              : uup::ConvertLevel::UpdatesAndEsd;
                RunDownload(session, session.language, session.edition);
                session.screen = Screen::Main;
                break;
            }

            case Screen::MountRecovery: {
                if (session.recoveryChecked) {
                    session.screen = Screen::Main;
                    break;
                }

                mount::Recovery again = mount::Inspect();
                session.recovery = again;
                session.recoveryChecked = true;

                if (again.entries.empty() && again.orphans.empty()) {
                    session.screen = Screen::Main;
                    break;
                }

                DrawMountRecovery(session);
                const int count = (int)(again.entries.size() + again.orphans.size());
                int choice = -1;
                if (!Ask(0, count, choice)) return Finish(session, 0);
                if (choice == 0) {
                    // One healthy read-write entry is exactly the mount the rest
                    // of the program services, so it is adopted rather than left
                    // as an unknown entry the other menus refuse to use.
                    const bool adopted = again.entries.size() == 1 &&
                                         again.entries[0].readWrite && again.entries[0].ok;
                    if (adopted) {
                        AdoptMount(session, again.entries[0]);
                        Ok(L"Using the image already mounted.");
                        Blank();
                        Pause();
                    } else if (!again.entries.empty()) {
                        Warn(L"That image stays mounted, and DISM will keep refusing to mount it.");
                        Blank();
                        Pause();
                    }
                    session.screen = Screen::Main;
                    break;
                }

                if (choice <= (int)again.entries.size()) {
                    const mount::Entry& entry = again.entries[(size_t)choice - 1];
                    Line(L"");
                    Line(L"  \x1b[1m1\x1b[0m  Save the changes and unmount");
                    Line(L"  \x1b[1m2\x1b[0m  Throw the changes away and unmount");
                    Line(L"  \x1b[1m0\x1b[0m  Leave it alone");
                    Line(L"");
                    int action = -1;
                    if (!Ask(0, 2, action)) return Finish(session, 0);
                    if (action == 0) break;

                    ClearScreen();
                    Banner();
                    Head(L"Mount \x1b[0m\x1b[90m> Clearing the previous mount");
                    Crumb(entry.imageFile);
                    std::string error;
                    if (!mount::Unmount(entry.mountDir, action == 1, error)) {
                        Fail(L"Could not unmount that image: " + text::Widen(error));
                        Blank();
                        Detail(L"It is still registered, so mounting it again will fail.");
                        Pause();
                        break;
                    }
                    Ok(action == 1 ? L"Changes saved and unmounted." : L"Changes discarded and unmounted.");
                    Blank();
                    Pause();
                    session.screen = Screen::MountRecovery;
                    break;
                }

                // Leftover folder: DISM does not know it, so it can only be deleted.
                const std::wstring folder = again.orphans[(size_t)choice - (again.entries.size() + 1)];
                Line(L"");
                Line(L"  That folder holds no mount. Deleting it frees the space it uses.");
                Line(L"");
                if (!Confirm(L"Delete the folder " + folder + L"?")) {
                    Warn(L"Left it in place.");
                    session.screen = Screen::MountRecovery;
                    break;
                }

                std::string error;
                if (!mount::ClearOrphan(folder, error)) {
                    Fail(L"Could not delete that folder: " + text::Widen(error));
                    Blank();
                    Pause();
                    break;
                }
                Ok(L"Folder deleted.");
                Blank();
                Pause();
                session.screen = Screen::MountRecovery;
                break;
            }

            case Screen::MountImage: {
                DrawMountImage(session);

                std::wstring picked;
                for (;;) {
                    const std::wstring raw = text::Trim(ReadLine(L"  Select: "));
                    if (InputClosed()) return Finish(session, 0);
                    if (raw.empty()) {
                        Warn(L"Type a number, a path, or 0 to go back.");
                        continue;
                    }
                    if (raw == L"0") break;

                    int row = -1;
                    if (ReadNumber(raw, row)) {
                        if (row >= 1 && row <= (int)session.images.size()) {
                            picked = session.images[(size_t)row - 1];
                            break;
                        }
                        Warn(L"There is no image with that number.");
                        continue;
                    }

                    std::wstring path = raw;
                    if (path.size() >= 2 && path.front() == L'"' && path.back() == L'"') {
                        path = path.substr(1, path.size() - 2);
                    }
                    if (!image::IsImageFile(path)) {
                        Warn(L"That is not a .wim, .esd, .swm or .iso file.");
                        continue;
                    }
                    picked = path;
                    break;
                }

                if (picked.empty()) {
                    session.screen = Screen::Main;
                    break;
                }

                // Mounting needs a real image file, so an ISO has its install
                // image unpacked into the workspace first. The original pick is
                // remembered separately: a build needs the whole media tree
                // back, and the unpacked install image alone cannot provide it.
                session.mountImage = picked;
                session.mountOrigin = picked;
                ClearScreen();
                Banner();
                Head(L"Mount \x1b[0m\x1b[90m> Reading the source");
                Crumb(picked);

                std::string error;
                const std::wstring resolved = image::ResolveForMount(picked, error);
                if (resolved.empty()) {
                    Fail(L"Could not read that image: " + text::Widen(error));
                    Blank();
                    Pause();
                    session.screen = Screen::MountImage;
                    break;
                }

                ClearScreen();
                Banner();
                Head(L"Mount \x1b[0m\x1b[90m> Reading the indexes");
                Crumb(resolved);
                Detail(L"Querying with wimlib ...");

                if (!image::ListIndexes(resolved, session.indexes, error)) {
                    Fail(L"Could not read the index table: " + text::Widen(error));
                    Blank();
                    Pause();
                    session.screen = Screen::MountImage;
                    break;
                }
                session.mountImage = resolved;
                session.screen = Screen::MountIndex;
                break;
            }

            case Screen::MountIndex: {
                if (session.indexes.empty()) {
                    session.screen = Screen::MountImage;
                    break;
                }
                DrawMountIndexes(session);

                int choice = -1;
                if (!Ask(0, (int)session.indexes.size(), choice)) return Finish(session, 0);
                if (choice == 0) {
                    session.screen = Screen::MountImage;
                    break;
                }

                const image::Index& chosen = session.indexes[(size_t)choice - 1];
                const std::wstring label =
                    text::Widen(chosen.name.empty() ? chosen.description : chosen.name);
                const std::wstring point = mount::MountPointFor(session.mountImage, chosen.number);

                ClearScreen();
                Banner();
                Head(L"Mount \x1b[0m\x1b[90m> Mounting");
                Crumb(session.mountImage);
                Line(L"  Index  " + label);
                Line(L"  Mode   read-write");
                Line(L"  Folder " + point);
                Line(L"");
                Detail(L"Writing the image to the mount folder takes a few minutes.");

                std::string error;
                bool mounted = false;
                {
                    Spinner spin(L"mounting the image, this cannot be interrupted");
                    mounted = mount::Mount(session.mountImage, chosen.number, point, true, error);
                }
                if (!mounted) {
                    Fail(L"Could not mount that image: " + text::Widen(error));
                    Blank();
                    Detail(L"The image on disk is untouched.");
                    Pause();
                    session.screen = Screen::MountIndex;
                    break;
                }

                session.mountedEntry = mount::Entry();
                session.mountedEntry.mountDir = point;
                session.mountedEntry.imageFile = session.mountImage;
                session.mountedEntry.index = chosen.number;
                session.mountedEntry.readWrite = true;
                session.mountedEntry.ok = true;
                session.mountName = label;
                session.mountDesc = text::Widen(
                    chosen.description.empty() ? chosen.name : chosen.description);
                // Mounting is the end of this flow, not a step in it: the image
                // is now live and every entry from here works on it, so the
                // menu comes back rather than a screen that only offers unmount.
                session.screen = Screen::Main;
                break;
            }

            case Screen::MountActive: {
                if (session.mountedEntry.mountDir.empty()) {
                    session.screen = Screen::Main;
                    break;
                }
                DrawMountActive(session);

                int choice = -1;
                if (!Ask(0, 2, choice)) return Finish(session, 0);
                if (choice == 0) {
                    session.screen = Screen::Main;
                    break;
                }
                const bool commit = (choice == 1);
                ClearScreen();
                Banner();
                Head(L"Mount \x1b[0m\x1b[90m> Unmounting");
                Crumb(session.mountedEntry.mountDir);
                Line(L"  " + std::wstring(commit ? L"Saving the changes back into the image."
                                               : L"Discarding every change."));
                Line(L"");

                std::string error;
                bool unmounted = false;
                {
                    Spinner spin(L"unmounting the image, this cannot be interrupted");
                    unmounted = mount::Unmount(session.mountedEntry.mountDir, commit, error);
                }
                if (!unmounted) {
                    Fail(L"Could not unmount: " + text::Widen(error));
                    Blank();
                    Detail(L"It is still registered, so mounting it again will fail.");
                    Detail(L"Close anything using " + session.mountedEntry.mountDir + L" and try again.");
                    Pause();
                    break;
                }

                Ok(commit ? L"Changes saved and unmounted." : L"Changes discarded and unmounted.");
                Detail(session.mountedEntry.imageFile);
                Blank();
                Pause();
                session.mountedEntry = mount::Entry();
                session.screen = Screen::Main;
                break;
            }

            // ---------------------------- debloat ----------------------------

            case Screen::DebloatCategory: {
                if (session.mountedEntry.mountDir.empty()) {
                    session.screen = Screen::Main;
                    break;
                }
                DrawDebloatCategory(session);

                int choice = -1;
                if (!Ask(0, 3, choice)) return Finish(session, 0);
                if (choice == 0) {
                    session.screen = Screen::Main;
                    break;
                }
                session.debCat = (choice == 1)   ? debloat::Category::Apps
                                 : (choice == 2) ? debloat::Category::Packages
                                                 : debloat::Category::Features;

                // The inventory is read once per category: the tier rules need
                // to know what the image really carries before they can plan.
                ClearScreen();
                Banner();
                Head(L"Debloat \x1b[0m\x1b[90m> Reading the image");
                Crumb(std::wstring(debloat::CategoryName(session.debCat)) + L" from " +
                      MountLabel(session));
                Line(L"  Asking DISM what this image carries ...");
                Line(L"");

                std::string error;
                if (!debloat::Inventory(session.debCat, session.mountedEntry.mountDir,
                                        session.debPresent, error)) {
                    Fail(L"Could not read the image: " + text::Widen(error));
                    Blank();
                    Pause();
                    session.screen = Screen::Main;
                    break;
                }
                if (session.debPresent.empty()) {
                    // Apps is the one category a normal image can legitimately
                    // carry nothing in: apps are provisioned .appx packages
                    // staged for new users, and a trimmed, servicing-only or
                    // already-debloated image carries none. Saying that plainly
                    // beats opening a tier screen that can only do nothing.
                    if (session.debCat == debloat::Category::Apps) {
                        Warn(L"This image ships no provisioned Store apps.");
                        Blank();
                        Detail(L"Apps in this category are the .appx packages an image stages for");
                        Detail(L"new accounts. A trimmed or servicing-only image, or one that has");
                        Detail(L"already been debloated, carries none.");
                        Blank();
                        Detail(L"Packages and Features still apply to this image.");
                    } else {
                        Warn(L"This image carries nothing in that category.");
                        Blank();
                        Detail(L"Nothing matched what " +
                               std::wstring(debloat::CategoryName(session.debCat)) +
                               L" treats as removable here.");
                    }
                    Blank();
                    Pause();
                    session.screen = Screen::DebloatCategory;
                    break;
                }
                Ok(text::Format(L"%d found.", (int)session.debPresent.size()));
                Blank();
                session.screen = Screen::DebloatTier;
                break;
            }

            case Screen::DebloatTier: {
                if (session.mountedEntry.mountDir.empty()) {
                    session.screen = Screen::Main;
                    break;
                }
                DrawDebloatTier(session);

                int choice = -1;
                if (!Ask(0, 4, choice)) return Finish(session, 0);
                if (choice == 0) {
                    session.screen = Screen::DebloatCategory;
                    break;
                }

                const debloat::Tier tier = (choice == 1)   ? debloat::Tier::One
                                           : (choice == 2) ? debloat::Tier::Two
                                           : (choice == 3) ? debloat::Tier::Three
                                                           : debloat::Tier::Four;
                session.debPlan.clear();
                session.debCustom = (tier == debloat::Tier::Four);

                if (session.debCustom) {
                    // The custom row hands the list to the user instead of planning.
                    session.screen = Screen::DebloatList;
                    break;
                }

                session.debPlan = debloat::Plan(session.debCat, tier, session.debPresent);
                if (session.debPlan.empty()) {
                    Warn(L"That tier has nothing to do: the image is already clean.");
                    Blank();
                    Pause();
                    session.screen = Screen::DebloatTier;
                    break;
                }
                session.screen = Screen::DebloatPlan;
                break;
            }

            case Screen::DebloatList: {
                if (session.mountedEntry.mountDir.empty() || session.debPresent.empty()) {
                    session.screen = Screen::Main;
                    break;
                }
                DrawDebloatList(session);

                // Typed selections re-prompt in place, so a bad range does not
                // throw away the list the user is reading.
                const std::wstring typed = ReadLine(L"  Select (0 to go back): ");
                if (InputClosed()) return Finish(session, 0);
                if (text::Trim(typed) == L"0") {
                    session.debPlan.clear();
                    session.screen = Screen::DebloatTier;
                    break;
                }

                std::vector<size_t> picked;
                std::wstring error;
                if (!debloat::ParseSelection(typed, session.debPresent.size(), picked, error)) {
                    Warn(error);
                    Blank();
                    Pause();
                    break;
                }

                session.debPlan.clear();
                for (size_t index : picked) session.debPlan.push_back(session.debPresent[index]);
                for (const debloat::Item& item : session.debPlan) {
                    if (item.core) {
                        Warn(L"\"" + item.label + L"\" is core; removing it may leave the image unbootable.");
                    }
                }
                session.screen = Screen::DebloatPlan;
                break;
            }

            case Screen::DebloatPlan: {
                if (session.debPlan.empty()) {
                    session.screen = Screen::DebloatCategory;
                    break;
                }
                DrawDebloatPlan(session);

                // The question names the exact target and the exact effect, and
                // is the only thing on the row: a numbered row above it asked
                // the same question twice.
                const std::wstring question =
                    std::wstring(debloat::ActionVerb(session.debCat)) +
                    text::Format(L" %d items from ", (int)session.debPlan.size()) +
                    MountLabel(session) + L" index " +
                    std::to_wstring(session.mountedEntry.index) + L" ?";
                if (!Confirm(question)) {
                    session.debPlan.clear();
                    session.screen = session.debCustom ? Screen::DebloatList : Screen::DebloatTier;
                    break;
                }

                session.debIndex = 0;
                session.debFailed.clear();
                session.debError.clear();
                session.screen = Screen::DebloatRun;
                break;
            }

            case Screen::DebloatRun: {
                DrawDebloatRun(session);

                // One item failing must not abandon the rest: a stale package
                // variant that the image does not carry answers 0x800f0805 on
                // every image, and stopping there would leave the plan half done
                // with nothing said about the items after it.
                const size_t total = session.debPlan.size();
                std::vector<std::wstring> failed;
                for (session.debIndex = 0; session.debIndex < total; ++session.debIndex) {
                    const debloat::Item& item = session.debPlan[session.debIndex];
                    ProgressCount((long long)session.debIndex, (long long)total, item.label);
                    std::string error;
                    if (!debloat::Apply(session.debCat, session.mountedEntry.mountDir, item, error)) {
                        if (session.debFailed.empty()) session.debError = text::Widen(error);
                        session.debFailed = item.label;
                        failed.push_back(item.label);
                    }
                }
                ProgressDone();

                if (!failed.empty()) {
                    const size_t done = total - failed.size();
                    Ok(text::Format(L"%d of %d items changed in the mounted image.",
                                    (int)done, (int)total));
                    Blank();
                    Warn(text::Format(L"%d could not be changed; each is in the log with its error:",
                                      (int)failed.size()));
                    const size_t shown = failed.size() < 10 ? failed.size() : 10;
                    for (size_t i = 0; i < shown; ++i) Detail(failed[i]);
                    if (failed.size() > shown) {
                        Detail(text::Format(L"... and %d more", (int)(failed.size() - shown)));
                    }
                    Blank();
                    Detail(L"The items that did change are in the mounted image.");
                    Detail(L"Unmount with discard to throw all of it away, or save to keep them.");
                } else {
                    Ok(text::Format(L"%d items changed in the mounted image.", (int)total));
                    Blank();
                    Detail(L"Nothing reaches the .wim until the mount is unmounted with save.");
                }

                Blank();
                Pause();
                session.debPlan.clear();
                // Back to the debloat menu, not the main menu: servicing one
                // category is usually the first of several, and dropping the
                // user out to the top makes them walk the whole path again.
                session.screen = Screen::DebloatCategory;
                break;
            }

            case Screen::IsoSource: {
                if (session.isoCandidates.empty() && !InputClosed()) {
                    // Nothing to list, but a typed path is still allowed, so
                    // the screen is drawn and the prompt accepts either.
                }
                DrawIsoSource(session);

                std::wstring picked;
                for (;;) {
                    const std::wstring raw = text::Trim(ReadLine(L"  Select: "));
                    if (InputClosed()) return Finish(session, 0);
                    if (raw.empty()) {
                        Warn(L"Type a number, a path, or 0 to go back.");
                        continue;
                    }
                    if (raw == L"0") break;

                    int row = -1;
                    if (ReadNumber(raw, row)) {
                        if (row >= 1 && row <= (int)session.isoCandidates.size()) {
                            picked = session.isoCandidates[(size_t)row - 1];
                            break;
                        }
                        Warn(L"There is no media with that number.");
                        continue;
                    }

                    std::wstring path = raw;
                    if (path.size() >= 2 && path.front() == L'"' && path.back() == L'"') {
                        path = path.substr(1, path.size() - 2);
                    }
                    if (!IsIsoPath(path)) {
                        Warn(L"That is not a .iso file.");
                        continue;
                    }
                    if (!fs::FileExists(path)) {
                        Warn(L"There is no file at that path.");
                        continue;
                    }
                    picked = path;
                    break;
                }

                if (picked.empty()) {
                    session.screen = Screen::Main;
                    break;
                }
                session.isoMedia = picked;
                session.screen = Screen::IsoPlan;
                break;
            }

            case Screen::IsoPlan: {
                if (session.mountedEntry.mountDir.empty() || session.isoMedia.empty()) {
                    session.screen = Screen::Main;
                    break;
                }

                // The source is read once per pick: it decides the layout the
                // build follows and whether the ISO can boot at all.
                if (!session.isoCheck.ok || session.isoCheck.bytes <= 0) {
                    ClearScreen();
                    Banner();
                    Head(L"Build ISO \x1b[0m\x1b[90m> Reading the source media");
                    Crumb(session.isoMedia);
                    Detail(L"Looking for the boot files and the install image ...");

                    session.isoCheck = isobuild::Inspect(session.isoMedia);
                    if (!session.isoCheck.ok) {
                        Fail(L"That ISO cannot be used: " + text::Widen(session.isoCheck.error));
                        Blank();
                        session.isoCheck = isobuild::Preflight();

                        // A mount from a bare .wim or .esd has no media of its
                        // own, so the only way forward is another source ISO.
                        // One that came from an ISO that has since broken is
                        // better served from the main screen, where the mount
                        // can be unmounted or remounted.
                        if (IsIsoPath(session.mountOrigin) && fs::FileExists(session.mountOrigin)) {
                            Detail(L"Pick another source, or go back and unmount first.");
                            Pause();
                            session.screen = Screen::Main;
                        } else {
                            Detail(L"Pick another source ISO.");
                            Pause();
                            session.isoCandidates = CollectIsos();
                            session.screen = Screen::IsoSource;
                        }
                        break;
                    }

                    // Following the source keeps the result familiar: media
                    // that ships an .esd stays an .esd, media with an .wim stays
                    // editable, pre-split media stays split.
                    session.isoOptions.mode = ModeFor(session.isoCheck.image);
                    session.isoOptions.label = BuildLabel(session);
                    session.isoOptions.imageName = session.mountName;
                    session.isoOptions.imageDesc = session.mountDesc;
                }

                DrawIsoPlan(session);

                if (fs::FreeSpace(paths::Iso()) < isobuild::RequiredSpace(session.isoCheck.bytes)) {
                    Warn(L"Not enough free space; the build would stop early.");
                    Blank();
                    Pause();
                    session.isoCheck = isobuild::Preflight();
                    session.screen = Screen::Main;
                    break;
                }

                // The build is gated by the y/n question itself, the same shape
                // as every other destructive step. There is no row to press
                // first, so back costs nothing more than answering n.
                // The confirm names the exact source and the exact file written.
                const std::wstring question =
                    L"Build " + BuildLabel(session) + L".iso from " +
                    MediaLabel(session.isoMedia) + L" ?";
                if (!Confirm(question)) {
                    session.isoCheck = isobuild::Preflight();
                    session.screen = Screen::Main;
                    break;
                }

                RunIsoBuild(session);
                session.isoCheck = isobuild::Preflight();
                session.screen = Screen::Main;
                break;
            }

            case Screen::UsbSource: {
                DrawUsbSource(session);

                std::wstring picked;
                for (;;) {
                    const std::wstring raw = text::Trim(ReadLine(L"  Select: "));
                    if (InputClosed()) return Finish(session, 0);
                    if (raw.empty()) {
                        Warn(L"Type a number, a path, or 0 to go back.");
                        continue;
                    }
                    if (raw == L"0") break;

                    int row = -1;
                    if (ReadNumber(raw, row)) {
                        if (row >= 1 && row <= (int)session.usbIsos.size()) {
                            picked = session.usbIsos[(size_t)row - 1];
                            break;
                        }
                        Warn(L"There is no media with that number.");
                        continue;
                    }

                    std::wstring path = raw;
                    if (path.size() >= 2 && path.front() == L'"' && path.back() == L'"') {
                        path = path.substr(1, path.size() - 2);
                    }
                    if (!IsIsoPath(path)) {
                        Warn(L"That is not a .iso file.");
                        continue;
                    }
                    if (!fs::FileExists(path)) {
                        Warn(L"There is no file at that path.");
                        continue;
                    }
                    picked = path;
                    break;
                }

                if (picked.empty()) {
                    session.screen = Screen::Main;
                    break;
                }

                // The media has to boot and carry setup before a stick is
                // erased for it, so it is checked the same way a build is.
                ClearScreen();
                Banner();
                Head(L"Write USB \x1b[0m\x1b[90m> Reading the source media");
                Crumb(picked);
                Detail(L"Looking for the boot files and the setup tree ...");

                const isobuild::Preflight check = isobuild::Inspect(picked);
                if (!check.ok) {
                    Fail(L"That ISO cannot be used: " + text::Widen(check.error));
                    Blank();
                    Detail(L"Pick another source ISO.");
                    Pause();
                    break;
                }

                session.usbMedia = picked;
                std::string error;
                if (!usb::ListDisks(session.disks, error)) {
                    Fail(L"Could not list the disks: " + text::Widen(error));
                    Blank();
                    Pause();
                    break;
                }
                session.screen = Screen::UsbDisk;
                break;
            }

            case Screen::UsbDisk: {
                DrawUsbDisk(session);

                const std::vector<usb::Disk> usable = UsableDisks(session);
                int choice = -1;
                if (!Ask(0, (int)usable.size(), choice)) return Finish(session, 0);
                if (choice == 0) {
                    session.screen = Screen::Main;
                    break;
                }

                session.usbTarget = usable[(size_t)choice - 1];

                // The plan is built from what the ISO already carries: the
                // layout is decided by the install image, never asked.
                ClearScreen();
                Banner();
                Head(L"Write USB \x1b[0m\x1b[90m> Reading the source media");
                Crumb(session.usbMedia);

                // Inspecting the ISO's own install image decides the layout, so
                // it is read here rather than from the staged tree later.
                std::string error;
                {
                    Spinner spin(L"reading the media layout");
                    session.usbPlan = usb::InspectIso(session.usbMedia, LabelFromMedia(session.usbMedia));
                }
                if (!session.usbPlan.ok) {
                    Fail(L"That media cannot be written: " + text::Widen(session.usbPlan.error));
                    Blank();
                    Pause();
                    break;
                }

                // The layout shown on the confirm screen is the layout that
                // gets written. Marking it here means every later step can only
                // follow it, never re-derive a different one.
                session.usbPlan.layoutPinned = true;
                session.screen = Screen::UsbLayout;
                break;
            }

            case Screen::UsbLayout: {
                DrawUsbLayout(session);

                int choice = -1;
                if (!Ask(0, 2, choice)) return Finish(session, 0);
                if (choice == 0) {
                    session.screen = Screen::UsbDisk;
                    break;
                }

                // The chosen mode is the shape the stick is built in, and it is
                // pinned here so no later step can re-derive a different one
                // from the image size.
                session.usbPlan.layout =
                    choice == 1 ? usb::Layout::UefiGpt : usb::Layout::Mbr;
                session.usbPlan.layoutPinned = true;
                log::Step(session.usbPlan.layout == usb::Layout::UefiGpt
                              ? L"usb: layout pinned FAT32/GPT for UEFI"
                              : L"usb: layout pinned FAT32/MBR for BIOS",
                          0, session.usbMedia);
                session.screen = Screen::UsbPlan;
                break;
            }

            case Screen::UsbPlan: {
                DrawUsbPlan(session);

                // The erase gate is the y/n question itself. There is no row to
                // press first, so "back" costs nothing more than answering n,
                // and the sentence that gets confirmed is the one on screen.
                if (session.usbPlan.need + (16LL * 1024 * 1024) > session.usbTarget.bytes) {
                    Pause();
                    session.screen = Screen::UsbDisk;
                    break;
                }

                {
                    // The gate names the exact disk, its size and its model,
                    // because the erase is irreversible and the number alone is
                    // easy to misread.
                    const std::wstring question =
                        L"Erase " + DiskName(session.usbTarget) + L", " +
                        text::HumanBytes(session.usbTarget.bytes) + L", and write " +
                        session.usbPlan.label + L" to it?";
                    if (!Confirm(question)) {
                        Warn(L"Nothing was written.");
                        session.screen = Screen::Main;
                        break;
                    }
                }

                RunUsbWrite(session);
                session.usbPlan = usb::Plan();
                session.screen = Screen::Main;
                break;
            }

            case Screen::Cleanup: {
                RunCleanup(session);
                // The workspace it reported on may be different now, so the main
                // screen is redrawn from scratch rather than resumed.
                session.screen = Screen::Main;
                break;
            }

            case Screen::Credits: {
                ClearScreen();
                ShowCredits();
                Pause();
                session.screen = Screen::Main;
                break;
            }

            case Screen::Exit:
                return Finish(session, 0);
        }
    }
}

}  // namespace winter::ui
