#pragma once
// Package download engine with per-file engine failover.
//
// Ladder: WinHTTP (baseline) → BITS (reboot-safe) → aria2c (multi-connection).
// Demotion is per file, not per run, and every file is only accepted once its
// recorded hash matches. Incomplete files are left on disk so the next attempt
// resumes instead of starting over.
#include <string>
#include <vector>

#include "iso/uup_catalog.h"

namespace winter::uup {

struct DownloadReport {
    int filesTotal = 0;
    int filesDone = 0;
    int filesFailed = 0;
    long long bytesDone = 0;
    std::vector<std::string> failed;   // package names that never verified
};

// UUP dump signs every file link with a short-lived token (P1), so a list
// fetched at the start of a long run is worthless after a few minutes. This
// lets the caller hand in a way to re-issue the URLs without the engine
// knowing anything about the API.
struct RefreshOptions {
    // Re-fetches the package list; only the `url` fields are taken from it.
    bool (*fetch)(void* ctx, std::vector<Package>& out, std::string& error) = nullptr;
    void* ctx = nullptr;
    // The list the caller already holds. A refresh is refused while the host
    // throttles, and the stored list is then reused as it was: an app set that
    // cannot be re-issued must not make the OS list look unavailable too.
    void (*cache)(void* ctx, std::vector<Package>& out) = nullptr;
    long long issuedAt = 0;    // unix seconds when the current URLs were issued
    long long staleAfter = 600;   // refresh before a file older than this
    // A refused refresh is throttling, not a dead end. These two carry the
    // backoff across the call so the engine stops asking once per file when the
    // host answers 429, and so the caller can reuse a list it already holds.
    int failures = 0;          // refused refreshes in a row
    long long nextTryAt = 0;   // unix seconds before which no refresh is sent
};

// Downloads every package into `packagesDir`, verifying each against its SHA-1.
// `onFile` is called with (index, total, name) before each file.
//
// `onNet` carries bytes actually received from the network, for a transfer
// speed that is real. `onBytes` moves on its own schedule and jumps whenever a
// finished file is credited, so a rate taken from it measures the disk, not the
// link: a batch that verifies without fetching would read as an impossible
// speed. The two are separate for that reason.
//
// `onNote` carries one short sentence about the run rather than its numbers,
// which is how the retry pass explains its wait without adding a second row.
DownloadReport DownloadPackages(const std::vector<Package>& packages, const std::wstring& packagesDir,
                                void (*onFile)(int index, int total, const std::string& name),
                                void (*onBytes)(long long done, long long total),
                                void (*onNet)(long long bytesSoFar),
                                void (*onNote)(const std::wstring& text),
                                const RefreshOptions& refresh = RefreshOptions());

// True when the file exists and its hash matches.
bool Verify(const std::wstring& path, const Package& pkg);

}  // namespace winter::uup
