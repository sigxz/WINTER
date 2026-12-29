#include "core/http.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>

#include "core/fs.h"
#include "core/text.h"

#pragma comment(lib, "winhttp.lib")

namespace winter::http {
namespace {

// The Microsoft delivery CDN binds a signed link to the User-Agent that asked
// for the listing. UUP dump issues its file tables and aria2 scripts against
// aria2's own agent, so anything else is answered with "Access Denied" even
// though the URL is intact and unexpired. Sending the agent UUP dump expects
// keeps one identity across the listing and every later download, which is what
// the app bundle set needs: those links are only reachable this way.
const wchar_t* kAgent = L"aria2/1.37.0";

struct UrlParts {
    std::wstring host;
    std::wstring path;
    INTERNET_PORT port = 0;
    bool secure = false;
};

bool Crack(const std::string& url, UrlParts& out, std::string& error) {
    const std::wstring wurl = text::Widen(url);
    if (wurl.empty()) {
        error = "empty URL";
        return false;
    }

    URL_COMPONENTS uc = {};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {0};
    wchar_t path[8192] = {0};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 8192;

    if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0, &uc)) {
        error = "malformed URL";
        return false;
    }
    out.host = host;
    out.path = path;
    out.port = uc.nPort;
    out.secure = uc.nScheme == INTERNET_SCHEME_HTTPS;
    return true;
}

HINTERNET Session() {
    HINTERNET s = WinHttpOpen(kAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) {
        s = WinHttpOpen(kAgent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                        WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (s) WinHttpSetTimeouts(s, 15000, 20000, 30000, 120000);
    return s;
}

// Everything needed to talk to one host, torn down by the destructor.
struct Connection {
    HINTERNET session = nullptr;
    HINTERNET connect = nullptr;

    ~Connection() {
        if (connect) WinHttpCloseHandle(connect);
        if (session) WinHttpCloseHandle(session);
    }

    bool Open(const std::string& url, UrlParts& parts, std::string& error) {
        if (!Crack(url, parts, error)) return false;
        session = Session();
        if (!session) {
            error = "WinHttpOpen failed";
            return false;
        }
        connect = WinHttpConnect(session, parts.host.c_str(), parts.port, 0);
        if (!connect) {
            error = text::FormatA("cannot reach %s", text::Narrow(parts.host).c_str());
            return false;
        }
        return true;
    }
};

DWORD StatusOf(HINTERNET request) {
    DWORD code = 0, len = sizeof(code);
    WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &code, &len, WINHTTP_NO_HEADER_INDEX);
    return code;
}

}  // namespace

std::string UrlEncode(const std::string& s) {
    std::string out;
    static const char* hex = "0123456789ABCDEF";
    for (unsigned char c : s) {
        const bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                           (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (plain) {
            out.push_back((char)c);
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

Response Get(const std::string& url) {
    Response r;
    UrlParts parts;
    Connection conn;
    if (!conn.Open(url, parts, r.message)) return r;

    const DWORD flags = parts.secure ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET request = WinHttpOpenRequest(conn.connect, L"GET", parts.path.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request) {
        r.message = "WinHttpOpenRequest failed";
        return r;
    }

    if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request, nullptr)) {
        r.error = GetLastError();
        r.message = text::FormatA("request failed (0x%08lX)", r.error);
        WinHttpCloseHandle(request);
        return r;
    }

    r.status = (int)StatusOf(request);
    if (r.status == 200) {
        DWORD available = 0;
        while (WinHttpQueryDataAvailable(request, &available) && available > 0) {
            std::string chunk(available, '\0');
            DWORD got = 0;
            if (!WinHttpReadData(request, chunk.data(), available, &got) || got == 0) break;
            chunk.resize(got);
            r.body += chunk;
        }
    }
    WinHttpCloseHandle(request);
    return r;
}

long long Download(const std::string& url, const std::wstring& path, Progress progress, void* ctx,
                   std::string& error) {
    UrlParts parts;
    Connection conn;
    if (!conn.Open(url, parts, error)) return -1;

    const DWORD flags = parts.secure ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET request = WinHttpOpenRequest(conn.connect, L"GET", parts.path.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request) {
        error = "WinHttpOpenRequest failed";
        return -1;
    }

    // Resume from the existing partial, if any. A server that honours it answers
    // 206 and continues; a server that ignores it answers 200 with the whole
    // body again, so the partial must be discarded instead of appended to.
    long long have = fs::FileExists(path) ? fs::Size(path) : 0;
    if (have > 0) {
        const std::wstring header = text::Format(L"Range: bytes=%lld-\r\n", have);
        WinHttpAddRequestHeaders(request, header.c_str(), (DWORD)-1L,
                                 WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    }

    if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request, nullptr)) {
        // Never leave this blank: a silent failure is indistinguishable from a
        // rejected URL, and the log is the only record of why a file demoted.
        const DWORD code = GetLastError();
        error = code ? text::Narrow(fs::LastErrorText(code)) : std::string("request failed");
        WinHttpCloseHandle(request);
        return -1;
    }

    // The status is the single most useful fact about a refusal, so it is
    // always carried out of here. A caller that prints only GetLastError ends
    // up with a blank reason for every rejected link, which is what made an
    // entire failed run look like a silent socket fault.
    const DWORD code = StatusOf(request);
    if (code != 200 && code != 206) {
        wchar_t statusText[256] = {0};
        DWORD statusSize = sizeof(statusText);
        if (WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_TEXT, WINHTTP_HEADER_NAME_BY_INDEX,
                                statusText, &statusSize, WINHTTP_NO_HEADER_INDEX) &&
            statusText[0] != 0) {
            error = text::FormatA("HTTP %lu %s", code, text::Narrow(statusText).c_str());
        } else {
            error = text::FormatA("HTTP %lu", code);
        }
        WinHttpCloseHandle(request);
        return -1;
    }
    if (code == 200 && have > 0) {
        fs::RemoveFile(path);
        have = 0;
    }

    // Total = bytes already present (206) plus this response's length.
    wchar_t lengthText[64] = {0};
    DWORD lengthSize = sizeof(lengthText);
    long long total = -1;
    if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                            lengthText, &lengthSize, WINHTTP_NO_HEADER_INDEX)) {
        total = _wtoi64(lengthText) + have;
    }

    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = "cannot open destination file";
        WinHttpCloseHandle(request);
        return -1;
    }

    long long written = 0;
    std::string buffer;
    bool failed = false;
    for (;;) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request, &available)) {
            error = "connection dropped";
            failed = true;
            break;
        }
        if (available == 0) break;

        buffer.resize(available);
        DWORD got = 0;
        if (!WinHttpReadData(request, buffer.data(), available, &got) || got == 0) {
            error = "read failed";
            failed = true;
            break;
        }
        DWORD put = 0;
        if (!WriteFile(file, buffer.data(), got, &put, nullptr) || put != got) {
            error = "write failed";
            failed = true;
            break;
        }
        written += put;
        if (progress) progress(have + written, total, ctx);
    }

    CloseHandle(file);
    WinHttpCloseHandle(request);

    // Never hand back a bare failure. If the stream ended without an explicit
    // fault but nothing was written, the reason is that the server sent no
    // body, and saying so is better than an empty string in the log.
    if (failed && written == 0) {
        if (error.empty()) error = "transfer failed with no bytes written";
        return -1;
    }
    if (written == 0 && have == 0) {
        error = "the server sent an empty response";
        return -1;
    }
    return written;
}

bool FetchToFile(const std::string& url, const std::wstring& path, long long* bytesOut,
                 std::string& error) {
    const std::wstring tmp = path + L".part";
    fs::RemoveFile(tmp);

    const long long n = Download(url, tmp, nullptr, nullptr, error);
    if (n < 0) {
        fs::RemoveFile(tmp);
        return false;
    }
    if (!fs::MoveOverwrite(tmp, path)) {
        error = "cannot finalise downloaded file";
        fs::RemoveFile(tmp);
        return false;
    }
    if (bytesOut) *bytesOut = n;
    return true;
}

}  // namespace winter::http
