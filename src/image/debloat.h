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

// 1 = safe bloat, 2 = everything but security, 3 = everything but the core,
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

const wchar_t* CategoryName(Category category);
const wchar_t* ActionVerb(Category category);

const wchar_t* TierName(Category category, Tier tier);
const wchar_t* TierDetail(Category category, Tier tier);

}  // namespace winter::debloat
