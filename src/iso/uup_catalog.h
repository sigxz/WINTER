#pragma once
// UUP dump catalog: builds, languages, editions and the package list.
//
// The API is four calls deep — listid → listlangs → listeditions → get — and the
// only entry point that carries download URLs and checksums is get.php. Builds
// are filtered to full images: cumulative updates, .NET, security and Insider
// rings are all rejected before they ever reach the chooser.
#include <string>
#include <vector>

namespace winter::uup {

struct KeyName {
    std::string key;
    std::string label;
};

struct Build {
    std::string product;   // "Windows 11" / "Windows 10" / "Windows Server"
    std::string release;   // "24H2" / "22H2" / "2025"
    std::string title;     // exact API title
    std::string build;     // "26100.10253"
    std::string arch;      // "amd64" / "arm64"
    std::string uuid;
    long long created = 0;
    long long rank = 0;
};

struct Package {
    std::string name;      // e.g. "Microsoft-Windows-Client-Features-Package.ESD"
    std::string url;
    std::string sha1;
    std::string sha256;
    long long size = 0;

    // False when size is only an approximation. The JSON API reports exact
    // bytes, but the app pack page rounds to the nearest KiB, so a 19355 byte
    // bundle is listed as "19 KiB" and works out 101 bytes too long. Comparing
    // a download against a rounded figure rejects files that are complete and
    // correct, so verification falls back to the hash alone.
    bool sizeExact = true;
};

// Full-image test, exported so the UI can explain what was filtered out.
bool IsFullImage(const std::string& title, std::string& product, std::string& release);

// Newest first, grouped by product then release.
bool LoadCatalog(std::vector<Build>& out, std::string& error);
bool LoadLanguages(const std::string& uuid, std::vector<KeyName>& out, std::string& error);
bool LoadEditions(const std::string& uuid, const std::string& lang, std::vector<KeyName>& out,
                  std::string& error);

// The authoritative list for one build/language/edition selection.
bool LoadPackages(const std::string& uuid, const std::string& lang, const std::string& edition,
                  std::vector<Package>& out, std::string& error);

// The Store app set, which UUP dump ships as a second download separate from the
// OS packages. The converter only runs its app pass when UUPs holds app bundles,
// so a build made without this list comes out with no Store payload.
bool LoadAppPackages(const std::string& uuid, std::vector<Package>& out, std::string& error);

}  // namespace winter::uup
