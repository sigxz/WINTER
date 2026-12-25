#pragma once
// BITS job wrapper: the reboot-safe download tier.
//
// BITS keeps working when WINTER is closed and survives a reboot, which is the
// whole reason it sits between WinHTTP and aria2c in the ladder. One job per
// file; the job is cancelled on failure so it never blocks the next tier.
#include <string>

namespace winter::bits {

enum class Status { Complete, Pending, Error, Transient, Cancelled };

struct Job {
    std::wstring id;
    Status status = Status::Error;
    unsigned long hresult = 0;
};

// Starts a job for one file. `localPath` must be absolute.
Job Add(const std::string& url, const std::wstring& localPath);

// Polls once. Blocks for at most `waitMs`.
Status Poll(const std::wstring& jobId, unsigned long& hresultOut);

// Waits until the job finishes, refreshing every 500 ms. Calls `tick` with the
// current progress if provided.
Status Wait(const std::wstring& jobId, int timeoutMs, void (*tick)(long long done, long long total, void*), void* ctx);

bool Cancel(const std::wstring& jobId);

}  // namespace winter::bits
