#include "iso/uup_download.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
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

struct Callbacks {
    void (*onFile)(int, int, const std::string&) = nullptr;
    void (*onBytes)(long long, long long) = nullptr;
    void (*onNet)(long long) = nullptr;
    void (*onNote)(const std::wstring&) = nullptr;
};

Callbacks g_cb;
long long g_grandTotal = 0;

std::wstring PackagePath(const std::wstring& dir, const std::string& name) {
    return paths::Join(dir, text::Widen(name));
}

// ----------------------------- progress ---------------------------------
//
// The row counts bytes this run has moved for the whole run, never the file in
// flight alone. Two faults made the old counters lie. A resumed aria2 batch
// reports no progress of its own, and the first figure was drawn before the
// fetch had been handed over, so a 178 KB app bundle showed as 18 KB. Both are
// fixed by measuring the staging folder instead of trusting a callback: a
// file's length on disk is true whoever wrote it.
//
// The walk runs on its own thread. Reading three thousand directory entries
// from inside a socket callback would stall the transfer it is reporting on.
std::wstring g_packagesDir;
std::unordered_map<std::string, long long> g_expected;  // lowercase name, size from the list
std::unordered_map<std::string, long long> g_before;    // lowercase name, bytes held when the run opened
std::atomic<long long> g_presentBytes{0};               // bytes credited to this run, as walked
std::atomic<long long> g_totalExtra{0};                 // bytes a verified file holds beyond its listed size
std::atomic<bool> g_tickerStop{false};
std::atomic<bool> g_tickerLive{false};
std::thread g_ticker;

// Names already verified. Keyed in lowercase because NTFS is case insensitive:
// two list entries that differ only in case name one file on disk, and crediting
// that file twice is how a finished run reported more bytes than it held.
std::mutex g_doneMutex;
std::unordered_map<std::string, char> g_done;

std::string FoldKey(const std::string& name) {
    std::string key = name;
    for (char& c : key) c = (char)tolower((unsigned char)c);
    return key;
}

bool AlreadyDone(const std::string& key) {
    std::lock_guard<std::mutex> lock(g_doneMutex);
    return g_done.find(key) != g_done.end();
}

void MarkVerified(const Package& pkg) {
    std::lock_guard<std::mutex> lock(g_doneMutex);
    g_done.emplace(FoldKey(pkg.name), 1);
}

void EmitBytes() {
    if (!g_cb.onBytes) return;
    const long long total = g_grandTotal + g_totalExtra.load();
    long long done = g_presentBytes.load();
    if (total > 0 && done > total) done = total;
    g_cb.onBytes(done, total);
}

// Bytes received from the network this run. Only the WinHTTP tier can report
// them; BITS and aria2c hand the file over whole, so a run served entirely by
// them shows no figure rather than a fabricated one.
std::atomic<long long> g_netBytes{0};

// The `done` figure the last tick reported. http::Download counts from a
// resumed prefix, so the baseline is seeded from the bytes already on disk
// before each attempt and only the growth is credited.
std::atomic<long long> g_netBase{0};

void EmitNet() {
    if (!g_cb.onNet) return;
    g_cb.onNet(g_netBytes.load());
}

void NetTick(long long done, long long /*total*/, void* /*ctx*/) {
    const long long previous = g_netBase.exchange(done);
    if (done > previous) g_netBytes.fetch_add(done - previous);
    EmitNet();
}

// Bytes this run has moved, and the total they are measured against.
//
// Both figures come from one pass over the staging folder. Summing a running
// credit beside a directory walk let the two counts disagree: a file named twice
// with different case was credited twice, and the run reported 1.16 GB more than
// the disk held. A walk that adds each entry once cannot drift that way.
//
// A file that has verified counts at its real size, because a hash that matched
// is the strongest possible statement about what is on disk. A file still in
// flight counts from the size it held when the run opened, capped at what the
// list promises, so a resumed run opens where it left off rather than at zero.
// `extra` collects the bytes a verified file holds beyond its listed size, which
// is added to the total so the bar cannot finish before the last file does.
long long WalkBytes(long long& extra) {
    extra = 0;
    if (g_packagesDir.empty()) return 0;

    long long sum = 0;
    long long over = 0;
    WIN32_FIND_DATAW fd;
    const std::wstring pattern = paths::Join(g_packagesDir, L"*");
    HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::string key = FoldKey(text::Narrow(fd.cFileName));
        const auto known = g_expected.find(key);
        if (known == g_expected.end()) continue;
        const long long size = ((long long)fd.nFileSizeHigh << 32) | (long long)fd.nFileSizeLow;

        if (AlreadyDone(key)) {
            sum += size;
            if (known->second > 0 && size > known->second) over += size - known->second;
            continue;
        }

        const auto before = g_before.find(key);
        const long long held = before == g_before.end() ? 0 : before->second;
        const long long moved = size > held ? size - held : 0;
        sum += known->second > 0 ? (std::min)(moved, known->second) : moved;
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    extra = over;
    return sum;
}

// The size every expected file already has before the run touches anything.
std::unordered_map<std::string, long long> SnapshotSizes() {
    std::unordered_map<std::string, long long> out;
    if (g_packagesDir.empty()) return out;
    WIN32_FIND_DATAW fd;
    const std::wstring pattern = paths::Join(g_packagesDir, L"*");
    HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::string key = FoldKey(text::Narrow(fd.cFileName));
        if (g_expected.find(key) == g_expected.end()) continue;
        out[key] = ((long long)fd.nFileSizeHigh << 32) | (long long)fd.nFileSizeLow;
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    return out;
}

void TickerMain() {
    while (!g_tickerStop.load()) {
        long long extra = 0;
        const long long now = WalkBytes(extra);
        g_totalExtra.store(extra);
        if (now != g_presentBytes.load()) {
            g_presentBytes.store(now);
            EmitBytes();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
}

void StartTicker() {
    if (g_tickerLive.load()) return;
    g_tickerStop.store(false);
    g_tickerLive.store(true);
    g_ticker = std::thread(TickerMain);
}

void StopTicker() {
    if (!g_tickerLive.exchange(false)) return;
    g_tickerStop.store(true);
    if (g_ticker.joinable()) g_ticker.join();
}

void BitsTick(long long /*done*/, long long /*total*/, void* /*ctx*/) {
    // The walker already sees the bytes BITS has written, so the tick only needs
    // to nudge the row rather than add a second arithmetic on top of the first.
    EmitBytes();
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

    // A refusal already earned a wait. Asking again before it elapses is what
    // turned one 429 into forty-five minutes of refusals, so the call is skipped
    // outright and the caller carries on with the links it already holds.
    const long long now = NowUnix();
    if (refresh.nextTryAt > now) {
        error = text::FormatA("backing off for %lld more seconds", refresh.nextTryAt - now);
        return false;
    }

    std::vector<Package> fresh;
    if (!refresh.fetch(refresh.ctx, fresh, error)) {
        // Grow the wait so the host is left alone while it is throttling:
        // 30, 60, 120, 240 seconds, then it stays at 240.
        ++refresh.failures;
        const int step = (std::min)(refresh.failures, 4);
        const long long wait = 30LL << (step - 1);
        refresh.nextTryAt = now + wait;
        error += text::FormatA(" (retrying in %lld seconds)", wait);
        return false;
    }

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

    refresh.issuedAt = now;
    refresh.failures = 0;
    refresh.nextTryAt = 0;
    log::Info(text::Format(L"refreshed %d of %d package links", updated, (int)items.size()));
    if (updated == 0) {
        error = "the refreshed list carried no matching files";
        return false;
    }
    return true;
}

// The caller's own list, used when a refresh is refused. It carries the links
// the run started with; for files already fetched that is all that matters, and
// for a file that was refused outright it is no worse than the empty answer a
// failed refresh leaves behind.
void UseCachedList(RefreshOptions& refresh, std::vector<Package>& items, std::string& error) {
    std::vector<Package> cached;
    if (refresh.cache) refresh.cache(refresh.ctx, cached);
    int updated = 0;
    for (Package& item : items) {
        for (const Package& candidate : cached) {
            if (candidate.name == item.name && !candidate.url.empty()) {
                item.url = candidate.url;
                ++updated;
                break;
            }
        }
    }
    if (updated == 0) {
        error = "the held list carried no matching files";
        return;
    }
    log::Info(text::Format(L"reusing the held list for %d of %d links", updated, (int)items.size()));
}

bool TooOld(const RefreshOptions& refresh) {
    if (!refresh.fetch || refresh.issuedAt <= 0) return false;
    return NowUnix() - refresh.issuedAt >= refresh.staleAfter;
}

}  // namespace

// Why a file that is present is still not accepted. Without this the caller
// logs an empty reason whenever a tier finished its transfer but the result
// failed the hash, which made a whole run look like a silent network fault.
// A rounded size is never quoted as if it were the real one.
std::wstring WhyRejected(const std::wstring& path, const Package& pkg) {
    if (!fs::FileExists(path)) return L"no file on disk";
    const long long actual = fs::Size(path);
    if (pkg.sizeExact && pkg.size > 0 && actual != pkg.size) {
        return text::Format(L"%lld of %lld bytes on disk", actual, pkg.size);
    }
    if (!pkg.sha1.empty()) return L"the SHA-1 did not match";
    if (!pkg.sha256.empty()) return L"the SHA-256 did not match";
    return L"nothing could be checked";
}

bool Verify(const std::wstring& path, const Package& pkg) {
    if (!fs::FileExists(path)) return false;
    const long long actual = fs::Size(path);

    // A rounded size from the app page is a display figure, not a fact. Holding
    // a finished bundle to it rejected files that were complete and correct:
    // 19355 real bytes against a listed "19 KiB", which is 19456, cost every
    // affected bundle all three tiers. The hash is the only gate that can be
    // trusted there, and it still rejects a truncated download.
    if (pkg.sizeExact && pkg.size > 0 && actual != pkg.size) return false;

    if (!pkg.sha1.empty()) return hash::Sha1Matches(path, pkg.sha1);
    if (!pkg.sha256.empty()) return hash::Sha256Matches(path, pkg.sha256);

    // No hash at all is only acceptable when the size was exact to begin with.
    return pkg.sizeExact && pkg.size > 0 && actual == pkg.size;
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
        // favour many parallel requests: sixteen files at once, sixteen
        // connections each. Sixteen is also aria2's own hard limit for
        // connections per server: asking for more makes it reject the whole
        // batch before transferring a byte, which silently killed this tier
        // for every file that reached it.
        L"--max-concurrent-downloads=16",
        L"--max-connection-per-server=16",
        L"--split=16",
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
        // aria2 says why on stderr, and a batch that was killed by the console
        // abort leaves nothing there. Printing the exit code as well means the
        // log never shows an empty reason again.
        const std::string output = result.stdoutText + result.stderrText;
        const std::wstring tail = proc::ErrorTail(output, 8);
        if (!result.launched) {
            // Nothing was ever started, so there is no output to quote. The
            // Win32 code is the whole explanation and must not be dropped.
            error = text::FormatA("aria2c could not be started (win32 %d)", result.exitCode);
        } else if (tail.empty()) {
            error = text::FormatA("aria2c exited %d without a message", result.exitCode);
        } else {
            error = text::Narrow(tail);
        }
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
    // An approximate size cannot tell a stale leftover from a finished file:
    // a bundle of 19800 bytes against a listed "19 KiB" looks oversized and
    // would be deleted after it had already verified. Only exact sizes qualify.
    if (!pkg.sizeExact || pkg.size <= 0 || !fs::FileExists(path)) return false;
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
    forbidden = false;
    DropStalePartial(path, pkg);
    // Seed the network baseline with whatever is already on disk, so a resumed
    // partial is not counted again as fresh traffic.
    g_netBase.store(fs::FileExists(path) ? fs::Size(path) : 0);

    // 1. WinHTTP, resumable.
    for (int attempt = 0; attempt < 2; ++attempt) {
        // The byte bar is fed by the walker alone, so a socket read never adds
        // its own arithmetic on top of bytes already on disk and counts the same
        // transfer twice. The network counter is separate and only rises, so the
        // speed figure measures the link rather than the disk.
        std::string reason;
        const long long n = http::Download(pkg.url, path, NetTick, nullptr, reason);
        if (n >= 0 && Verify(path, pkg)) return true;
        if (n >= 0 && reason.empty()) reason = text::Narrow(WhyRejected(path, pkg));
        if (reason.find("403") != std::string::npos) forbidden = true;

        // 416 means the server rejected the Range we offered, i.e. the local
        // partial is at or past the real end. Delete it and try once more from
        // zero rather than handing the same bad file to BITS and aria2c.
        if (reason.find("416") != std::string::npos && attempt == 0 && fs::FileExists(path)) {
            log::Warn(text::Format(L"HTTP 416 for %s: discarding the partial and restarting",
                                   text::Widen(pkg.name).c_str()));
            fs::RemoveFile(path);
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
        if (reason.empty()) reason = text::Narrow(WhyRejected(path, pkg));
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
                                void (*onNet)(long long bytesSoFar),
                                void (*onNote)(const std::wstring& text),
                                const RefreshOptions& refreshOptions) {
    DownloadReport report;
    report.filesTotal = (int)packages.size();
    g_cb.onFile = onFile;
    g_cb.onBytes = onBytes;
    g_cb.onNet = onNet;
    g_cb.onNote = onNote;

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

    // Sizing table and the folder it measures, then the first honest figure
    // before any transfer starts. A resumed run therefore opens at the bytes it
    // already holds instead of at zero.
    g_packagesDir = packagesDir;
    g_expected.clear();
    for (const Package& pkg : packages) g_expected[FoldKey(pkg.name)] = pkg.size;

    // The opening figure is the size table as the run now finds it, so a resumed
    // run starts at what it already holds and a fresh one starts at zero.
    g_before = SnapshotSizes();
    {
        std::lock_guard<std::mutex> lock(g_doneMutex);
        g_done.clear();
    }
    long long openingExtra = 0;
    g_presentBytes.store(WalkBytes(openingExtra));
    g_totalExtra.store(openingExtra);
    // An opening figure that already equals the total is the forecast running
    // short of the files on disk. That is the state that used to draw a full bar
    // before the first byte moved, so it is named in the log when it happens.
    if (g_grandTotal > 0 && g_presentBytes.load() >= g_grandTotal + openingExtra) {
        log::Warn(text::Format(L"the list forecast is already met before the run starts (%lld of %lld bytes)",
                               g_presentBytes.load(), g_grandTotal + openingExtra));
    }
    EmitBytes();
    StartTicker();

    for (int i = 0; i < (int)items.size(); ++i) {
        Package& pkg = items[i];
        if (g_cb.onFile) g_cb.onFile(i, report.filesTotal, pkg.name);

        const std::wstring path = PackagePath(packagesDir, pkg.name);

        // Already present and verified: skip the network entirely. Credit it
        // through the same path a fetched file takes, so the row counts every
        // verified byte once and never double counts.
        if (Verify(path, pkg)) {
            ++report.filesDone;
            report.bytesDone += pkg.size;
            MarkVerified(pkg);
            EmitBytes();
            log::Step(text::Format(L"package %s", text::Widen(pkg.name).c_str()), 0, L"already verified");
            continue;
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
            MarkVerified(pkg);
            EmitBytes();
            log::Step(text::Format(L"package %s", text::Widen(pkg.name).c_str()), 0, L"verified");
        } else {
            ++report.filesFailed;
            report.failed.push_back(pkg.name);
            log::Step(text::Format(L"package %s", text::Widen(pkg.name).c_str()), 1,
                      text::Widen(error));
        }
    }

    // One wait, then one more pass at whatever was refused.
    //
    // A throttled host comes back within a couple of minutes, and a file that
    // only failed because its signed link had expired needs nothing more than a
    // fresh list. Letting the run end on those losses used to cost a manual
    // re-run for forty small files, so the wait is spent here instead.
    if (!report.failed.empty() && refresh.fetch) {
        const long long now = NowUnix();
        const long long wait = refresh.nextTryAt > now ? refresh.nextTryAt - now : 0;
        const std::wstring retryLabel =
            text::Format(L"retrying %d files", (int)report.failed.size());

        // The pause is the one thing a stalled row cannot explain, so it gets one
        // sentence above the bar. Written before the sleep, otherwise the screen
        // would sit still for the whole wait with no reason on it.
        if (g_cb.onNote) {
            g_cb.onNote(wait > 0
                            ? text::Format(L"Retrying %d files after a %lld second wait",
                                           (int)report.failed.size(), wait)
                            : text::Format(L"Retrying %d files", (int)report.failed.size()));
        }
        if (g_cb.onFile) g_cb.onFile(0, report.filesTotal, text::Narrow(retryLabel));

        if (wait > 0) {
            log::Info(text::Format(L"waiting %lld seconds before the retry pass", wait));
            std::this_thread::sleep_for(std::chrono::seconds(wait));
        }

        std::string why;
        if (!RefreshUrls(refresh, items, why)) {
            log::Warn(text::Format(L"retry pass has no fresh links: %s", text::Widen(why).c_str()));
            UseCachedList(refresh, items, why);
        }

        std::unordered_map<std::string, char> wanted;
        for (const std::string& name : report.failed) wanted[FoldKey(name)] = 1;

        std::vector<std::string> stillFailed;
        for (Package& item : items) {
            if (wanted.find(FoldKey(item.name)) == wanted.end()) continue;
            if (Verify(PackagePath(packagesDir, item.name), item)) {
                ++report.filesDone;
                --report.filesFailed;
                report.bytesDone += item.size;
                MarkVerified(item);
                EmitBytes();
                continue;
            }
            if (g_cb.onFile) g_cb.onFile(0, report.filesTotal, item.name);

            // From zero. The reason the first attempt failed was an expired link,
            // and a partial written by a refused transfer can hold bytes the
            // server never sent for the range it now asks for. Resuming on top of
            // that leaves a file whose length matches and whose hash does not,
            // which is the failure that looks like a broken package.
            const std::wstring retryPath = PackagePath(packagesDir, item.name);
            if (fs::FileExists(retryPath)) {
                fs::RemoveFile(retryPath);
                EmitBytes();
            }

            std::string error;
            bool ignored = false;
            if (FetchOne(item, packagesDir, error, ignored)) {
                ++report.filesDone;
                --report.filesFailed;
                report.bytesDone += item.size;
                MarkVerified(item);
                EmitBytes();
                log::Step(text::Format(L"package %s", text::Widen(item.name).c_str()), 0,
                          L"verified after the wait");
            } else {
                stillFailed.push_back(item.name);
                log::Step(text::Format(L"package %s", text::Widen(item.name).c_str()), 1,
                          text::Widen(error));
            }
        }
        report.failed.swap(stillFailed);
    }

    // One last walk so the final figure is the folder as it now stands, not the
    // last frame the ticker happened to catch.
    long long finalExtra = 0;
    g_presentBytes.store(WalkBytes(finalExtra));
    g_totalExtra.store(finalExtra);
    StopTicker();
    EmitBytes();

    // The row only reads correctly while the list forecast is at least as large
    // as what the run really moves. A forecast smaller than reality is exactly
    // what made the old bar jump to full on its first frame, so it is recorded
    // rather than left to be rediscovered on screen.
    const long long finalTotal = g_grandTotal + finalExtra;
    if (finalTotal > 0 && g_presentBytes.load() >= finalTotal) {
        log::Info(text::Format(L"download finished at the list total (%lld of %lld bytes)",
                               g_presentBytes.load(), finalTotal));
    }
    return report;
}

}  // namespace winter::uup
