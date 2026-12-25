#pragma once
// WinHTTP client: the baseline download tier and the transport for the UUP API.
//
// Downloads resume from whatever is already on disk, and a server that ignores
// the Range header is detected (status 200 instead of 206) so the file is
// restarted rather than silently prefixed with duplicate bytes.
#include <string>

namespace winter::http {

struct Response {
    int status = 0;         // 0 when the request never reached the server
    std::string body;
    unsigned long error = 0;
    std::string message;
    bool ok() const { return status == 200; }
};

// Small JSON/API fetch.
Response Get(const std::string& url);

// Progress callback: bytes done (including any resumed prefix) and total.
using Progress = void (*)(long long done, long long total, void* ctx);

struct DownloadHandle;

// One-shot whole-file download into `path`, appending to an existing partial.
// Returns bytes written (0 for an already-complete file), or -1 on failure.
long long Download(const std::string& url, const std::wstring& path, Progress progress, void* ctx,
                   std::string& error);

// Fetches a small URL to a file via the atomic temp+rename path.
bool FetchToFile(const std::string& url, const std::wstring& path, long long* bytesOut,
                 std::string& error);

std::string UrlEncode(const std::string& s);

}  // namespace winter::http
