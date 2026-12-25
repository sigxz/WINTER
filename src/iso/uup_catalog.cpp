#include "iso/uup_catalog.h"

#include <algorithm>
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

}  // namespace winter::uup
