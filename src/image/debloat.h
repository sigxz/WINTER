#pragma once
// Image debloat: apps, packages and features removed from a mounted image.
//
// Everything here works on the folder produced by image::mount, never on a wim
// directly, so a removal that goes wrong can be thrown away with the mount
// instead of being baked into the file. The caller owns the unmount.
//
// Each category offers four tiers. A tier is a rule, not a stored list: it is
// resolved against what the image actually carries, so an edition that ships
// fewer apps does not fail on a missing one.
#include <string>
#include <vector>

namespace winter::debloat {

enum class Category { Apps, Packages, Features };

// 1 = safe bloat, 2 = everything but core and security, 3 = everything but the core,
// 4 = custom / everything.
// `Keep` is the removal ladder, not a display order: every tier is a strictly
// wider net than the one before it, so a user who asked for more is never
// given less.
enum class Tier { One, Two, Three, Four };

struct Item {
    std::wstring id;        // what DISM needs: package name, feature name
    std::wstring label;     // what the user reads
    std::wstring note;      // state, release type
    bool core = false;      // never touched by a rule-driven tier
    bool security = false;  // kept by tier 2 as well
    bool safeBloat = false; // tier 1 takes it
    // Kept on purpose even at the widest tier. Store and App Installer are the
    // only routes back to an app the image no longer carries, so removing them
    // would leave a machine that cannot install a package at all.
    bool keep = false;
    // OneDrive is not only an appx: on many images it is just Setup.exe copied
    // into System32 by OOBE, with no provisioned package at all. Such an item
    // carries no `id`, and Apply clears the binaries instead of calling DISM.
    bool oneDrive = false;
};

// Reads the image mounted at `mountDir`. Items come back sorted by label.
bool Inventory(Category category, const std::wstring& mountDir, std::vector<Item>& out,
               std::string& error);

// The items a tier would act on, resolved against `present`. Empty when the
// tier would do nothing (already clean, or nothing qualifies).
std::vector<Item> Plan(Category category, Tier tier, const std::vector<Item>& present);

// Parses "1,3,7-12" into zero-based indexes within `count`. False on anything
// out of range or unparseable, with a message for the screen.
bool ParseSelection(const std::wstring& raw, size_t count, std::vector<size_t>& out,
                    std::wstring& error);

// Removes or disables one item. Single-item so the caller can show progress and
// name the exact package that failed.
bool Apply(Category category, const std::wstring& mountDir, const Item& item, std::string& error);

// One leftover a consumer app leaves behind, or one inbox tool the debloated
// image drops: the shell hook, the policy template, the toast artwork and the
// accessibility launchers all outlive their package or have no package at all,
// and DISM never reports them. Kept as image-relative paths because they are
// removed from the image file, never from a live mount: DISM holds those files
// open and refuses the delete with access denied. Never a file that belongs to
// a package the image keeps: the registration would stay and the shell would
// report the missing executable at every logon.
struct Leftover {
    std::wstring path;   // image-relative, as in Windows\SystemApps\...
    std::wstring label;  // what the screen calls it
};

std::vector<Leftover> LeftoverTargets();

// The OneDrive installer Windows copies into the system folders on the first
// sign in. Kept apart from the leftovers above because it is the one entry that
// is not a package at all on some images. Cleared unconditionally on every save,
// stick export and ISO build: a tier cannot see it, and leaving it means OOBE
// runs it on the first sign in and OneDrive comes back on a debloated image.
std::vector<Leftover> OneDriveTargets();

inline constexpr const wchar_t* kStripLabel = L"app leftovers and extras";

// The registry switches behind "apps installed themselves". A stock image
// carries none of the consumer appx packages: Windows stages them after
// install, from first logon and from the Content Delivery Manager, on both the
// machine hive and every new profile. Removing packages therefore cannot stop
// it, while these values do. The OOBE expedited app updaters for new Outlook,
// Dev Home and Mobile devices are removed from the same hive for the same
// reason: Setup runs them before any of these switches are read and fetches
// the apps from Windows Update. The accessibility launchers are stripped from
// the image, the Client.CBS manifest entries for Get Started and Windows Backup
// are marked hidden so neither host appears in the Start menu, and Xbox mode,
// Game Bar, Game DVR and Game Mode are disabled by policy and per-profile
// registry values. Start menu recommendations, optimizations for windowed
// games, notifications and AutoPlay are turned off with their per-profile
// Settings values, and Bluetooth is disabled by default through the supported
// Connectivity policy. The old policies that hid Windows Spotlight are deleted
// rather than written. Written into the mounted image so the stick carries
// them before Setup ever runs.
bool BlockAppStaging(const std::wstring& mountDir, std::vector<std::wstring>& applied,
                     std::vector<std::wstring>& failed);

inline constexpr const wchar_t* kStagingLabel = L"app staging";

// Writes the Deprovisioned record for each app package removed from the
// mounted image. Without it an image edited offline leaves nothing behind, and
// the first boot pulls the app back from Windows Update as a stub. `packageNames`
// are the full provisioned names DISM reported; `marked` counts the keys that
// landed.
bool MarkDeprovisioned(const std::wstring& mountDir, const std::vector<std::wstring>& packageNames,
                       int& marked);

// Detaches any hive this program may have left attached to the image. A left
// behind hive holds the mounted SOFTWARE file open, and every DISM command on
// that mount then fails with "Error: 32" and no explanation. Run before a read.
void DetachStrayHives();

// The release the image is for, read from its own registry ("26H2"). False
// when the hive cannot be read, so the caller can fall back to a file name.
bool ReleaseToken(const std::wstring& mountDir, std::wstring& out);

const wchar_t* CategoryName(Category category);
const wchar_t* ActionVerb(Category category);

const wchar_t* TierName(Category category, Tier tier);
const wchar_t* TierDetail(Category category, Tier tier);

}  // namespace winter::debloat
