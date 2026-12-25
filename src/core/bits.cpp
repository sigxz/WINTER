#include "core/bits.h"

#include <windows.h>
#include <bits.h>
#include <comdef.h>
#include <oleauto.h>

#include "core/fs.h"
#include "core/text.h"

#pragma comment(lib, "bits.lib")
#pragma comment(lib, "ole32.lib")

namespace winter::bits {
namespace {

// BackgroundCopyManager must be created on an initialised apartment for this
// thread. WINTER initialises COM once in main; this guard covers direct calls.
struct ComGuard {
    bool owned = false;
    ComGuard() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        owned = SUCCEEDED(hr);
    }
    ~ComGuard() {
        if (owned) CoUninitialize();
    }
};

IBackgroundCopyManager* Manager() {
    IBackgroundCopyManager* mgr = nullptr;
    const HRESULT hr = CoCreateInstance(__uuidof(BackgroundCopyManager), nullptr, CLSCTX_LOCAL_SERVER,
                                        __uuidof(IBackgroundCopyManager), (void**)&mgr);
    return SUCCEEDED(hr) ? mgr : nullptr;
}

IBackgroundCopyJob* FindJob(const std::wstring& id, IBackgroundCopyManager* mgr) {
    if (!mgr || id.empty()) return nullptr;
    GUID guid = {};
    if (FAILED(CLSIDFromString(id.c_str(), &guid))) return nullptr;
    IBackgroundCopyJob* job = nullptr;
    if (FAILED(mgr->GetJob(guid, &job))) return nullptr;
    return job;
}

Status MapState(BG_JOB_STATE state, HRESULT hr) {
    switch (state) {
        case BG_JOB_STATE_TRANSFERRED:
        case BG_JOB_STATE_ACKNOWLEDGED:
            return Status::Complete;
        case BG_JOB_STATE_QUEUED:
        case BG_JOB_STATE_CONNECTING:
        case BG_JOB_STATE_TRANSFERRING:
            return Status::Pending;
        case BG_JOB_STATE_TRANSIENT_ERROR:
            return Status::Transient;
        case BG_JOB_STATE_ERROR:
            return hr == (HRESULT)BG_E_HTTP_ERROR_403 || hr == (HRESULT)BG_E_HTTP_ERROR_404
                       ? Status::Error
                       : Status::Transient;
        case BG_JOB_STATE_CANCELLED:
            return Status::Cancelled;
        default:
            return Status::Error;
    }
}

std::wstring GuidText(const GUID& g) {
    wchar_t* s = nullptr;
    if (FAILED(StringFromCLSID(g, &s)) || !s) return std::wstring();
    std::wstring out = s;
    CoTaskMemFree(s);
    return out;
}

}  // namespace

Job Add(const std::string& url, const std::wstring& localPath) {
    Job out;
    ComGuard com;
    IBackgroundCopyManager* mgr = Manager();
    if (!mgr) {
        out.hresult = GetLastError();
        return out;
    }

    const std::wstring wurl = text::Widen(url);
    IBackgroundCopyJob* job = nullptr;
    GUID guid = {};
    // OWNER_IS_CALLER keeps the job in this user's context; foreground priority
    // so it does not sit behind the system's own updates.
    const HRESULT hr = mgr->CreateJob(text::Widen("WINTER").c_str(), BG_JOB_TYPE_DOWNLOAD, &guid, &job);
    if (FAILED(hr) || !job) {
        out.hresult = (unsigned long)hr;
        mgr->Release();
        return out;
    }

    job->SetPriority(BG_JOB_PRIORITY_FOREGROUND);
    job->SetNoProgressTimeout(120);  // demote after two minutes of no bytes
    job->SetMinimumRetryDelay(5);

    if (FAILED(job->AddFile(wurl.c_str(), localPath.c_str()))) {
        out.hresult = (unsigned long)GetLastError();
        job->Cancel();
        job->Release();
        mgr->Release();
        return out;
    }
    if (FAILED(job->Resume())) {
        out.hresult = (unsigned long)GetLastError();
        job->Cancel();
        job->Release();
        mgr->Release();
        return out;
    }

    out.id = GuidText(guid);
    out.status = Status::Pending;
    job->Release();
    mgr->Release();
    return out;
}

Status Poll(const std::wstring& jobId, unsigned long& hresultOut) {
    ComGuard com;
    IBackgroundCopyManager* mgr = Manager();
    IBackgroundCopyJob* job = FindJob(jobId, mgr);
    if (!job) {
        if (mgr) mgr->Release();
        hresultOut = ERROR_NOT_FOUND;
        return Status::Error;
    }

    BG_JOB_STATE state = BG_JOB_STATE_ERROR;
    job->GetState(&state);

    HRESULT err = S_OK;
    IBackgroundCopyError* error = nullptr;
    if (SUCCEEDED(job->GetError(&error)) && error) {
        BG_ERROR_CONTEXT context = BG_ERROR_CONTEXT_NONE;
        error->GetError(&context, &err);
        error->Release();
    }
    hresultOut = (unsigned long)err;

    const Status status = MapState(state, err);
    if (status == Status::Complete) {
        job->Complete();  // acknowledge, otherwise the job stays "transferred"
    }
    if (status == Status::Error || status == Status::Cancelled) {
        job->Cancel();
    }

    job->Release();
    mgr->Release();
    return status;
}

Status Wait(const std::wstring& jobId, int timeoutMs, void (*tick)(long long, long long, void*),
            void* ctx) {
    ComGuard com;
    IBackgroundCopyManager* mgr = Manager();
    if (!mgr) return Status::Error;

    IBackgroundCopyJob* job = FindJob(jobId, mgr);
    if (!job) {
        mgr->Release();
        return Status::Error;
    }

    const DWORD started = GetTickCount();
    Status status = Status::Pending;
    for (;;) {
        BG_JOB_STATE state = BG_JOB_STATE_ERROR;
        job->GetState(&state);

        if (tick) {
            BG_JOB_PROGRESS progress = {};
            if (SUCCEEDED(job->GetProgress(&progress))) {
                tick((long long)progress.BytesTransferred, (long long)progress.BytesTotal, ctx);
            }
        }

        HRESULT err = S_OK;
        IBackgroundCopyError* error = nullptr;
        if (SUCCEEDED(job->GetError(&error)) && error) {
            BG_ERROR_CONTEXT context = BG_ERROR_CONTEXT_NONE;
            error->GetError(&context, &err);
            error->Release();
        }
        status = MapState(state, err);
        if (status != Status::Pending) break;

        if ((GetTickCount() - started) > (DWORD)timeoutMs) {
            job->Cancel();
            status = Status::Error;
            break;
        }
        if (state == BG_JOB_STATE_TRANSIENT_ERROR) job->Resume();
        Sleep(500);
    }

    if (status == Status::Complete) job->Complete();
    if (status == Status::Error || status == Status::Transient) job->Cancel();

    job->Release();
    mgr->Release();
    return status;
}

bool Cancel(const std::wstring& jobId) {
    ComGuard com;
    IBackgroundCopyManager* mgr = Manager();
    IBackgroundCopyJob* job = FindJob(jobId, mgr);
    if (!job) {
        if (mgr) mgr->Release();
        return false;
    }
    const bool ok = SUCCEEDED(job->Cancel());
    job->Release();
    mgr->Release();
    return ok;
}

}  // namespace winter::bits
