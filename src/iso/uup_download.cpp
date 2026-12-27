#include "iso/uup_download.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>

#include "core/bits.h"
#include "core/fs.h"
#include "core/hash.h"
#include "core/http.h"
#include "core/log.h"
#include "core/paths.h"
#include "core/payload.h"
#include "core/proc.h"
#include "core/text.h"

namespace winter::uup {
namespace {

// Shared with the progress callbacks, which are plain function pointers.
// Progress is measured from the disk, not from the callbacks' own arithmetic:
// g_bytesBase holds what has been verified, g_bytesCurrent holds what the file in
// flight has written so far. Those add up to the bytes really present.
std::atomic<long long> g_bytesBase{0};      // verified bytes, this run
std::atomic<long long> g_bytesCurrent{0};   // bytes on disk for the file in flight

void OnHttpProgress(long long done, long long /*total*/, void* /*ctx*/) {
    g_bytesCurrent.store(done);
}

struct Callbacks {
    void (*onFile)(int, int, const std::string&) = nullptr;
    void (*onBytes)(long long, long long) = nullptr;
};

Callbacks g_cb;
long long g_grandTotal = 0;

void EmitBytes() {
    if (!g_cb.onBytes) return;
    long long done = g_bytesBase.load() + g_bytesCurrent.load();
    if (g_grandTotal > 0 && done > g_grandTotal) done = g_grandTotal;
    g_cb.onBytes(done, g_grandTotal);
}

void BitsTick(long long done, long long /*total*/, void* /*ctx*/) {
    g_bytesCurrent.store(done);
    EmitBytes();
}

std::wstring PackagePath(const std::wstring& dir, const std::string& name) {
    return paths::Join(dir, text::Widen(name));
}

long long NowUnix() {
    return (long long)std::time(nullptr);
}

// Signed links carry their own expiry, so the list must be re-issued as a run
// gets long. Only the URL fields are copied over: the checksums are the anchor
// and must never come from a second response.
bool RefreshUrls(RefreshOptions& refresh, std::vector<Package>& items, std::string& error) {
    if (!refresh.fetch) {
        error = "no refresh source";
        return false;
    }
    std::vector<Package> fresh;
    if (!refresh.fetch(refresh.ctx, fresh, error)) return false;

    int updated = 0;
    for (Package& item : items) {
        for (const Package& candidate : fresh) {
            if (candidate.name == item.name && !candidate.url.empty()) {
                item.url = candidate.url;
                ++updated;
                break;
            }
        }
    }

    refresh.issuedAt = NowUnix();
    log::Info(text::Format(L"refreshed %d of %d package links", updated, (int)items.size()));
    if (updated == 0) {
        error = "the refreshed list carried no matching files";
        return false;
    }
    return true;
}

bool TooOld(const RefreshOptions& refresh) {
    if (!refresh.fetch || refresh.issuedAt <= 0) return false;
    return NowUnix() - refresh.issuedAt >= refresh.staleAfter;
}

}  // namespace

bool Verify(const std::wstring& path, const Package& pkg) {
    if (!fs::FileExists(path)) return false;
    const long long actual = fs::Size(path);
    if (pkg.size > 0 && actual != pkg.size) return false;

    if (!pkg.sha1.empty()) return hash::Sha1Matches(path, pkg.sha1);
    if (!pkg.sha256.empty()) return hash::Sha256Matches(path, pkg.sha256);
    return pkg.size > 0 && actual == pkg.size;
}

// ----------------------------- aria2c tier -----------------------------
namespace {

bool Aria2Pass(const std::vector<Package>& pending, const std::wstring& dir, std::string& error) {
    if (pending.empty()) return true;

    const std::wstring aria = payload::Tool(payload::Id::Aria2c);
    if (aria.empty()) {
        error = "aria2c payload could not be extracted";
        return false;
    }

    // One input file for the whole batch: aria2 verifies each entry's checksum
    // itself, so a corrupt byte is retried rather than reported as complete.
    std::string list;
    for (const Package& pkg : pending) {
        list += pkg.url;
        list += "\n  out=";
        list += pkg.name;
        list += "\n  dir=";
        list += text::Narrow(dir);
        if (!pkg.sha1.empty()) {
            list += "\n  checksum=sha-1=";
            list += pkg.sha1;
        } else if (!pkg.sha256.empty()) {
            list += "\n  checksum=sha-256=";
            list += pkg.sha256;
        }
        list += "\n";
    }

    const std::wstring listPath = paths::Join(dir, L".aria2-input.txt");
    if (!fs::WriteAtomic(listPath, list)) {
        error = "cannot write the aria2 input file";
        return false;
    }

    const std::vector<std::wstring> args = {
        L"--no-conf",
        L"--continue=true",
        L"--check-integrity=true",
        // The ceiling here is Microsoft's CDN, not this side, so the settings
        // favour many parallel requests: sixteen connections per file and eight
        // files at once keeps a fast line busy without splitting a small file
        // into more pieces than it has bytes.
        L"--max-concurrent-downloads=16",
        L"--max-connection-per-server=32",
        L"--split=32",
        L"--min-split-size=1M",
        L"--file-allocation=none",
        L"--auto-file-renaming=false",
        L"--allow-overwrite=true",
        L"--retry-wait=5",
        L"--max-tries=3",
        L"--console-log-level=warn",
        L"--summary-interval=0",
        L"--input-file=" + listPath,
    };

    const proc::Result result = proc::Run(aria, args, dir, true);
    fs::RemoveFile(listPath);

    if (result.exitCode != 0) {
        error = text::Narrow(proc::ErrorTail(result.stdoutText + result.stderrText, 8));
        return false;
    }
    return true;
}

// ----------------------------- single file -----------------------------
// A partial that is already as large as the real file can never be resumed:
// either the bytes are wrong (the hash will never match) or the server answers
// 416. Such a leftover is deleted so the fetch starts from zero instead of
// burning all three tiers on a file that is locally corrupt.
bool DropStalePartial(const std::wstring& path, const Package& pkg) {
    if (pkg.size <= 0 || !fs::FileExists(path)) return false;
    if (fs::Size(path) < pkg.size) return false;
    log::Warn(text::Format(L"discarding an unusable partial (%lld bytes) for %s",
                           fs::Size(path), text::Widen(pkg.name).c_str()));
    fs::RemoveFile(path);
    return true;
}

// Tries each tier in order and stops at the first one that produces a file
// passing verification. Every failure is recorded with its own reason.
// `forbidden` is set when a tier was refused (HTTP 403), which means the URL
// itself expired rather than the file being unavailable.
bool FetchOne(const Package& pkg, const std::wstring& dir, std::string& error, bool& forbidden) {
    const std::wstring path = PackagePath(dir, pkg.name);
    g_bytesCurrent.store(0);
    forbidden = false;
    DropStalePartial(path, pkg);

    // 1. WinHTTP, resumable.
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::string reason;
        const long long n = http::Download(pkg.url, path, OnHttpProgress, nullptr, reason);
        if (n >= 0 && Verify(path, pkg)) return true;
        if (reason.find("403") != std::string::npos) forbidden = true;

        // 416 means the server rejected the Range we offered, i.e. the local
        // partial is at or past the real end. Delete it and try once more from
        // zero rather than handing the same bad file to BITS and aria2c.
        if (reason.find("416") != std::string::npos && attempt == 0 && fs::FileExists(path)) {
            log::Warn(text::Format(L"HTTP 416 for %s: discarding the partial and restarting",
                                   text::Widen(pkg.name).c_str()));
            fs::RemoveFile(path);
            g_bytesCurrent.store(0);
            EmitBytes();
            continue;
        }

        log::Warn(text::Format(L"WinHTTP failed for %s: %s", text::Widen(pkg.name).c_str(),
                               text::Widen(reason).c_str()));
        EmitBytes();
        break;
    }

    // 2. BITS, reboot-safe.
    {
        const bits::Job job = bits::Add(pkg.url, path);
        if (!job.id.empty()) {
            const bits::Status status = bits::Wait(job.id, 30 * 60 * 1000, BitsTick, nullptr);
            if (status == bits::Status::Complete && Verify(path, pkg)) return true;
            bits::Cancel(job.id);
            log::Warn(text::Format(L"BITS failed for %s (status %d, hr 0x%08lX)",
                                   text::Widen(pkg.name).c_str(), (int)status, job.hresult));
            EmitBytes();
        } else {
            log::Warn(text::Format(L"BITS refused job for %s", text::Widen(pkg.name).c_str()));
        }
    }

    // 3. aria2c, multi-connection.
    {
        std::string reason;
        std::vector<Package> one{pkg};
        if (Aria2Pass(one, dir, reason) && Verify(path, pkg)) return true;
        log::Warn(text::Format(L"aria2c failed for %s: %s", text::Widen(pkg.name).c_str(),
                               text::Widen(reason).c_str()));
    }

    error = "all three download tiers failed";
    return false;
}

}  // namespace

DownloadReport DownloadPackages(const std::vector<Package>& packages, const std::wstring& packagesDir,
                                void (*onFile)(int, int, const std::string& name),
                                void (*onBytes)(long long, long long),
                                const RefreshOptions& refreshOptions) {
    DownloadReport report;
    report.filesTotal = (int)packages.size();
    g_cb.onFile = onFile;
    g_cb.onBytes = onBytes;

    // The list is copied so a refresh can rewrite the URLs in place without
    // disturbing the caller's vector, and so the checksums stay untouched.
    std::vector<Package> items = packages;
    RefreshOptions refresh = refreshOptions;

    // A fresh list from the caller has just been issued; record that so the
    // proactive check does not immediately spend an API call on file one.
    if (refresh.issuedAt <= 0) refresh.issuedAt = NowUnix();

    paths::Ensure(packagesDir);
    if (!packagesDir.empty()) {
        // Scratch space for aria2 control files and resumed partials.
        paths::Ensure(paths::Join(packagesDir, L".tmp"));
    }

    g_grandTotal = 0;
    for (const Package& pkg : packages) g_grandTotal += pkg.size;
    g_bytesBase.store(0);
    g_bytesCurrent.store(0);

    for (int i = 0; i < (int)items.size(); ++i) {
        Package& pkg = items[i];
        if (g_cb.onFile) g_cb.onFile(i, report.filesTotal, pkg.name);

        const std::wstring path = PackagePath(packagesDir, pkg.name);

        // Already present and verified: skip the network entirely.
        if (Verify(path, pkg)) {
            ++report.filesDone;
            report.bytesDone += pkg.size;
            g_bytesBase.store(report.bytesDone);
            g_bytesCurrent.store(0);
            EmitBytes();
            log::Step(text::Format(L"package %s", text::Widen(pkg.name).c_str()), 0, L"already verified");
            continue;
        }

        // A resumed file already has bytes on disk from an earlier run, so the
        // in-flight counter starts at its real size rather than at zero. Anything
        // above the expected size is a stale leftover and counts as nothing.
        {
            const long long partial = fs::Size(path);
            const long long known = pkg.size > 0 ? (std::min)(partial, pkg.size) : partial;
            g_bytesCurrent.store(known > 0 ? known : 0);
            EmitBytes();
        }

        // Ahead of the fetch: the links were issued a while ago, so re-issue them
        // now instead of spending three tiers discovering they expired.
        if (TooOld(refresh)) {
            std::string why;
            if (!RefreshUrls(refresh, items, why)) {
                log::Warn(text::Format(L"link refresh failed: %s", text::Widen(why).c_str()));
            }
        }

        std::string error;
        bool forbidden = false;
        bool ok = FetchOne(pkg, packagesDir, error, forbidden);

        // On demand: the tiers all refused the URL. Ask for fresh links once and
        // try the same file again; its partial stays on disk so it resumes.
        if (!ok && forbidden && refresh.fetch) {
            std::string why;
            if (RefreshUrls(refresh, items, why)) {
                log::Info(text::Format(L"retrying %s with refreshed links", text::Widen(pkg.name).c_str()));
                bool ignored = false;
                ok = FetchOne(items[i], packagesDir, error, ignored);
            } else {
                log::Warn(text::Format(L"link refresh failed: %s", text::Widen(why).c_str()));
            }
        }

        if (ok) {
            ++report.filesDone;
            report.bytesDone += pkg.size;
            g_bytesBase.store(report.bytesDone);
            g_bytesCurrent.store(0);
            EmitBytes();
            log::Step(text::Format(L"package %s", text::Widen(pkg.name).c_str()), 0, L"verified");
        } else {
            ++report.filesFailed;
            report.failed.push_back(pkg.name);
            log::Step(text::Format(L"package %s", text::Widen(pkg.name).c_str()), 1,
                      text::Widen(error));
        }
    }

    g_bytesBase.store(report.bytesDone);
    g_bytesCurrent.store(0);
    EmitBytes();
    return report;
}

}  // namespace winter::uup
