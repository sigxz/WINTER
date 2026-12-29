#include "iso/uup_catalog.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <regex>

#include "core/http.h"
#include "core/json.h"
#include "core/log.h"
#include "core/text.h"

namespace winter::uup {
namespace {

const char* kBase = "https://api.uupdump.net/";

struct Query {
    const char* product;
    std::string url;
};

bool Parse(const std::string& body, json::Value& root, std::string& error) {
    if (body.empty()) {
        error = "empty response body";
        return false;
    }
    if (!json::Parse(body, root)) {
        error = "response is not valid JSON";
        return false;
    }
    return true;
}

long long RankOf(const std::string& build) {
    const size_t dot = build.find('.');
    const long long major = _strtoi64(build.substr(0, dot).c_str(), nullptr, 10);
    const long long rev =
        dot == std::string::npos ? 0 : _strtoi64(build.substr(dot + 1).c_str(), nullptr, 10);
    return major * 1000000 + rev;
}

// Case-insensitive substring test on ASCII.
bool Contains(const std::string& hay, const char* needle) {
    return text::Lower(hay).find(text::Lower(needle)) != std::string::npos;
}

}  // namespace

bool IsFullImage(const std::string& title, std::string& product, std::string& release) {
    if (title.empty()) return false;

    // Update noise. Filtered on the whole title before any pattern match, so a
    // KB number inside a feature-update title cannot smuggle an update through.
    static const char* noise[] = {"cumulative", "security update", ".net framework",
                                  "net framework", "update for", "insider", "canary",
                                  "prerelease", "flight", "dynamic update"};
    for (const char* word : noise) {
        if (Contains(title, word)) return false;
    }
    if (Contains(title, "kb5") || Contains(title, "kb4")) return false;

    // Windows 10 is published as "Feature update to Windows 10, version 22H2
    // (19045.xxxx)". That prefix marks a full image, so it is stripped before
    // matching while the noise scan above has already seen it.
    static const std::string featurePrefix = "feature update to ";
    std::string candidate = title;
    const std::string lower = text::Lower(title);
    if (lower.compare(0, featurePrefix.size(), featurePrefix) == 0) {
        candidate = title.substr(featurePrefix.size());
    }

    static const std::regex desktop(R"(^Windows (?:11|10), version ([0-9]{2}H[0-9]) +\(([0-9]{5}\.[0-9]+)\)$)",
                                    std::regex::ECMAScript);
    static const std::regex server(R"(^Windows Server ([0-9]{4}) +\(([0-9]{5}\.[0-9]+)\)$)",
                                   std::regex::ECMAScript);

    std::smatch m;
    if (std::regex_match(candidate, m, desktop)) {
        product = Contains(title, "Windows 11") ? "Windows 11" : "Windows 10";
        release = m[1].str();
        return true;
    }
    if (std::regex_match(candidate, m, server)) {
        product = "Windows Server";
        release = m[1].str();
        return true;
    }
    return false;
}

bool LoadCatalog(std::vector<Build>& out, std::string& error) {
    out.clear();

    const Query queries[] = {
        {"Windows 11", std::string(kBase) + "listid.php?search=Windows%2011&sortByDate=1"},
        {"Windows 10", std::string(kBase) + "listid.php?search=Windows%2010&sortByDate=1"},
        {"Windows Server", std::string(kBase) + "listid.php?search=Windows%20Server&sortByDate=1"},
    };

    int succeeded = 0;
    for (const Query& q : queries) {
        const http::Response response = http::Get(q.url);
        if (!response.ok()) {
            log::Warn(text::Widen(text::FormatA("catalog query %s failed: %s (HTTP %d)", q.product,
                                                response.message.c_str(), response.status)));
            continue;
        }

        json::Value root;
        if (!Parse(response.body, root, error)) continue;

        const json::Value* builds = root.Get("response");
        builds = builds ? builds->Get("builds") : nullptr;
        if (!builds || !builds->IsObject()) continue;

        for (const auto& entry : builds->object) {
            const json::Value& node = entry.second;
            Build build;
            build.title = node.Str("title");
            build.build = node.Str("build");
            build.arch = node.Str("arch");
            build.uuid = node.Str("uuid");
            build.created = node.Num("created");
            if (build.uuid.empty() || build.build.empty()) continue;

            std::string product, release;
            if (!IsFullImage(build.title, product, release)) continue;
            if (product != q.product) continue;

            build.product = product;
            build.release = release;
            build.rank = RankOf(build.build);
            out.push_back(build);
        }
        ++succeeded;
    }

    if (succeeded == 0) {
        if (error.empty()) error = "the UUP dump API could not be reached";
        return false;
    }

    std::sort(out.begin(), out.end(), [](const Build& a, const Build& b) {
        if (a.product != b.product) return a.product < b.product;
        if (a.release != b.release) return a.release > b.release;
        if (a.arch != b.arch) return a.arch < b.arch;
        return a.rank > b.rank;
    });
    return !out.empty();
}

bool LoadLanguages(const std::string& uuid, std::vector<KeyName>& out, std::string& error) {
    out.clear();
    const std::string url = std::string(kBase) + "listlangs.php?id=" + http::UrlEncode(uuid);
    const http::Response response = http::Get(url);
    if (!response.ok()) {
        error = text::FormatA("language list unavailable (HTTP %d)", response.status);
        return false;
    }

    json::Value root;
    if (!Parse(response.body, root, error)) return false;

    const json::Value* resp = root.Get("response");
    if (!resp) {
        error = "language list missing";
        return false;
    }
    const json::Value* list = resp->Get("langList");
    const json::Value* fancy = resp->Get("langFancyNames");
    if (!list || !list->IsArray()) {
        error = "language list missing";
        return false;
    }

    for (const json::Value& item : list->array) {
        if (!item.IsString()) continue;
        KeyName kn;
        kn.key = item.str;
        kn.label = kn.key;
        if (fancy) {
            const json::Value* nice = fancy->Get(kn.key.c_str());
            if (nice && nice->IsString() && !nice->str.empty()) kn.label = nice->str;
        }
        out.push_back(kn);
    }
    return !out.empty();
}

bool LoadEditions(const std::string& uuid, const std::string& lang, std::vector<KeyName>& out,
                  std::string& error) {
    out.clear();
    const std::string url = std::string(kBase) + "listeditions.php?id=" + http::UrlEncode(uuid) +
                            "&lang=" + http::UrlEncode(lang);
    const http::Response response = http::Get(url);
    if (!response.ok()) {
        error = text::FormatA("edition list unavailable (HTTP %d)", response.status);
        return false;
    }

    json::Value root;
    if (!Parse(response.body, root, error)) return false;

    const json::Value* resp = root.Get("response");
    if (!resp) {
        error = "edition list missing";
        return false;
    }
    const json::Value* list = resp->Get("editionList");
    const json::Value* fancy = resp->Get("editionFancyNames");
    if (!list || !list->IsArray()) {
        error = "edition list missing";
        return false;
    }

    for (const json::Value& item : list->array) {
        if (!item.IsString()) continue;
        KeyName kn;
        kn.key = item.str;
        kn.label = kn.key;
        if (fancy) {
            const json::Value* nice = fancy->Get(kn.key.c_str());
            if (nice && nice->IsString() && !nice->str.empty()) kn.label = nice->str;
        }
        out.push_back(kn);
    }

    // Pro first, then the N variant, then Home. Everything else keeps API order.
    static const char* order[] = {"PROFESSIONAL", "PROFESSIONALN", "CORE", "COREN", "SERVERSTANDARD"};
    auto rank = [](const std::string& key) {
        for (int i = 0; i < 5; ++i) {
            if (text::IEquals(key, order[i])) return i;
        }
        return 99;
    };
    std::stable_sort(out.begin(), out.end(),
                     [&](const KeyName& a, const KeyName& b) { return rank(a.key) < rank(b.key); });
    return !out.empty();
}

bool LoadPackages(const std::string& uuid, const std::string& lang, const std::string& edition,
                  std::vector<Package>& out, std::string& error) {
    out.clear();
    const std::string url = std::string(kBase) + "get.php?id=" + http::UrlEncode(uuid) +
                            "&lang=" + http::UrlEncode(lang) + "&edition=" + http::UrlEncode(edition);
    const http::Response response = http::Get(url);
    if (!response.ok()) {
        error = text::FormatA("package list unavailable (HTTP %d)", response.status);
        return false;
    }

    json::Value root;
    if (!Parse(response.body, root, error)) return false;

    const json::Value* resp = root.Get("response");
    const json::Value* files = resp ? resp->Get("files") : nullptr;
    if (!files || !files->IsObject()) {
        error = "package list missing";
        return false;
    }

    for (const auto& entry : files->object) {
        Package pkg;
        pkg.name = entry.first;
        pkg.url = entry.second.Str("url");
        pkg.sha1 = entry.second.Str("sha1");
        pkg.sha256 = entry.second.Str("sha256");
        pkg.size = entry.second.Num("size");
        if (pkg.url.empty()) continue;
        out.push_back(pkg);
    }

    if (out.empty()) {
        error = "the package list came back empty";
        return false;
    }
    return true;
}

namespace {

std::string Trim(const std::string& s) {
    size_t begin = 0;
    size_t end = s.size();
    while (begin < end && (s[begin] == ' ' || s[begin] == '\t' || s[begin] == '\r')) ++begin;
    while (end > begin && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r')) --end;
    return s.substr(begin, end - begin);
}

bool IsHex40(const std::string& s) {
    if (s.size() != 40) return false;
    for (char c : s) {
        if (!isxdigit((unsigned char)c)) return false;
    }
    return true;
}

// uupdump's own downloader does not read the app page. It asks get.php for the
// aria2 script (&aria2=2) and hands that file straight to aria2c, which is the
// behaviour this mirrors. A record is three lines:
//   http://tlu.dl.delivery.mp.microsoft.com/...
//     out=Microsoft.WindowsStore_8wekyb3d8bbwe.msixbundle
//     checksum=sha-1=0f3b...
void ParseAria2Script(const std::string& body, std::vector<Package>& out) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= body.size()) {
        const size_t end = body.find('\n', start);
        const size_t stop = end == std::string::npos ? body.size() : end;
        lines.push_back(Trim(body.substr(start, stop - start)));
        if (end == std::string::npos) break;
        start = end + 1;
    }

    Package current;
    bool haveUrl = false;
    for (const std::string& line : lines) {
        if (line.empty()) {
            if (haveUrl && !current.name.empty() && IsHex40(current.sha1)) out.push_back(current);
            current = Package();
            haveUrl = false;
            continue;
        }
        if (line.compare(0, 4, "http") == 0) {
            current.url = line;
            haveUrl = true;
        } else if (line.compare(0, 4, "out=") == 0) {
            current.name = Trim(line.substr(4));
        } else if (line.compare(0, 9, "checksum=") == 0) {
            const std::string value = Trim(line.substr(9));
            if (value.compare(0, 6, "sha-1=") == 0) current.sha1 = value.substr(6);
            if (value.compare(0, 7, "sha-256=") == 0) current.sha256 = value.substr(7);
        }
    }
    if (haveUrl && !current.name.empty() && IsHex40(current.sha1)) out.push_back(current);
}

// The aria2 script carries no sizes, and the JSON API refuses edition=app with
// UNSUPPORTED_COMBINATION, so the only figure available before the bytes land is
// the one the app page prints beside each file. That page rounds to the nearest
// KiB, which is enough for a progress total and useless as a completeness test:
// the hash stays the only gate. A row looks like:
//   <a href="URL">NAME</a></td><td ...>DATE UTC</td>
//   <td ...><code>SHA1</code></td><td ...>412 KiB</td>
void ParseAppTable(const std::string& body, std::vector<Package>& out) {
    const std::string anchor = "<a href=\"";
    size_t pos = 0;
    while ((pos = body.find(anchor, pos)) != std::string::npos) {
        const size_t urlStart = pos + anchor.size();
        const size_t urlEnd = body.find('"', urlStart);
        if (urlEnd == std::string::npos) break;
        pos = urlEnd + 1;

        // The visible text of the link is the file name in UUPs.
        const size_t nameStart = body.find('>', urlEnd);
        if (nameStart == std::string::npos) break;
        const size_t nameEnd = body.find('<', nameStart);
        if (nameEnd == std::string::npos) break;

        Package pkg;
        pkg.url = body.substr(urlStart, urlEnd - urlStart);
        pkg.name = Trim(body.substr(nameStart + 1, nameEnd - nameStart - 1));
        if (pkg.name.empty() || pkg.url.empty()) continue;

        // The hash is the only 40 character hex run in the row, and the size is
        // the only value with a unit. Reading them from the same window keeps a
        // row that lost a column from borrowing its neighbour's values.
        const size_t windowEnd = (std::min)(body.size(), nameEnd + 600);
        const std::string row = body.substr(nameEnd, windowEnd - nameEnd);

        if (const size_t code = row.find("<code>"); code != std::string::npos) {
            const size_t codeEnd = row.find("</code>", code);
            if (codeEnd != std::string::npos) {
                pkg.sha1 = Trim(row.substr(code + 6, codeEnd - code - 6));
            }
        }

        static const char* units[] = {" KiB", " MiB", " GiB", " B"};
        static const double scale[] = {1024.0, 1024.0 * 1024.0, 1024.0 * 1024.0 * 1024.0, 1.0};
        for (int i = 0; i < 4; ++i) {
            const size_t unit = row.find(units[i]);
            if (unit == std::string::npos) continue;
            // The number sits immediately before the unit, so walk back over the
            // digits and the decimal point rather than searching forwards for a
            // figure that belongs to the date column.
            size_t begin = unit;
            while (begin > 0 && (isdigit((unsigned char)row[begin - 1]) || row[begin - 1] == '.')) {
                --begin;
            }
            if (begin == unit) break;
            pkg.size = (long long)(atof(row.substr(begin, unit - begin).c_str()) * scale[i]);
            pkg.sizeExact = false;
            break;
        }

        out.push_back(pkg);
        pos = nameEnd;
    }

    // The page carries footer links to the uupdump source repository beside the
    // file table. They share the anchor shape but have no hash, so anything
    // without a full SHA-1 is page chrome and dropped.
    out.erase(std::remove_if(out.begin(), out.end(),
                             [](const Package& p) { return !IsHex40(p.sha1); }),
              out.end());
}

}  // namespace

// The Store apps are not part of the OS package list. UUP dump publishes them as
// a second download of their own, and uupdump's own generated script fetches
// that one before the OS set. Without it UUPs never holds a single .appx, the
// converter's app pass never opens, and the built image installs with no Store,
// no Store Purchase App and no Desktop App Installer.
//
// The JSON API answers UNSUPPORTED_COMBINATION for edition=app, so the list has
// to come from get.php. The aria2 script is the source, for the same reason
// uupdump uses it: it is the exact list uupdump itself downloads, in its order,
// with its checksums. The app page is read afterwards only for its rounding
// sizes, so the progress row has a total to divide by.
bool LoadAppPackages(const std::string& uuid, std::vector<Package>& out, std::string& error) {
    out.clear();
    const std::string base = "https://uupdump.net/get.php?id=" + http::UrlEncode(uuid) +
                             "&pack=neutral&edition=app";
    const http::Response script = http::Get(base + "&aria2=2");
    if (!script.ok()) {
        error = text::FormatA("app pack script unavailable (HTTP %d)", script.status);
        return false;
    }
    ParseAria2Script(script.body, out);

    // The page is a convenience, not a dependency: if it is throttled the run
    // still proceeds and the row divides by the bytes found on disk instead.
    const http::Response page = http::Get(base);
    if (page.ok()) {
        std::vector<Package> rows;
        ParseAppTable(page.body, rows);
        for (Package& pkg : out) {
            for (const Package& row : rows) {
                if (row.name == pkg.name && row.size > 0) {
                    pkg.size = row.size;
                    pkg.sizeExact = false;
                    break;
                }
            }
        }
    }

    if (out.empty()) {
        error = "the app pack list came back empty";
        return false;
    }
    return true;
}

}  // namespace winter::uup
