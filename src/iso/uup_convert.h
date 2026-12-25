#pragma once
// Drives the official UUP dump converter to turn a verified package set into a
// bootable ISO, then moves only the finished image into <root>\ISO.
//
// The converter owns its working folder: it creates ISOFOLDER\, expands the
// media tree there, and writes the .iso beside it. WINTER therefore runs it in
// <root>\output\convert\<build>\ and never lets the media tree reach ISO\.
#include <string>

#include "iso/uup_catalog.h"

namespace winter::uup {

struct ConvertResult {
    bool ok = false;
    std::wstring isoPath;     // final location inside <root>\ISO
    int exitCode = -1;
    std::string tail;         // converter output tail on failure
};

// How much post-processing the converter should do on top of the base media.
//
// A UUP package set carries the base image plus the cumulative update, the
// servicing stack and the .NET updates. With AddUpdates=0 the converter copies
// the base tree only, so the result keeps the base build number. Adding the
// updates is what makes the image report the build the catalogue lists.
enum class ConvertLevel {
    // Base media tree only. Fastest, and the image is a plain editable .wim,
    // but its build number stays at whatever the base tree was built from.
    Base,
    // Integrate the downloaded updates. The image reports the selected build
    // and remains an editable .wim, so mounting and editing stay fast.
    Updates,
    // Updates plus a solid install.esd and .NET 3.5, matching the layout of
    // official Microsoft media. Costs a long compression pass, and a solid
    // .esd can only be exported from, never mounted or edited in place.
    UpdatesAndEsd,
};

struct ConvertOptions {
    ConvertLevel level = ConvertLevel::Updates;
};

// Unpacks the converter archive once into <root>\tools\converter.
std::wstring EnsureConverter(std::string& error);

// Runs the conversion for one selection. `packagesDir` holds the verified set.
ConvertResult Convert(const Build& build, const KeyName& language, const KeyName& edition,
                      const std::wstring& packagesDir, const ConvertOptions& options);

}  // namespace winter::uup
