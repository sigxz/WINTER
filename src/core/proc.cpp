#include "core/proc.h"

#include <windows.h>

#include <algorithm>

#include "core/text.h"

namespace winter::proc {
namespace {

std::wstring QuoteArgImpl(const std::wstring& arg) {
    if (arg.empty()) return L"\"\"";
    const bool needs = arg.find_first_of(L" \t\n\v\"") != std::wstring::npos;
    if (!needs) return arg;

    std::wstring out = L"\"";
    for (auto it = arg.begin();; ++it) {
        size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (*it == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(*it);
        }
    }
    out.push_back(L'"');
    return out;
}

// Reads until the pipe closes; collects bytes.
void DrainPipe(HANDLE pipe, std::string& sink) {
    char buf[4096];
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(pipe, buf, sizeof(buf), &got, nullptr) || got == 0) break;
        sink.append(buf, got);
    }
}

}  // namespace

std::wstring QuoteArg(const std::wstring& arg) { return QuoteArgImpl(arg); }

std::wstring BuildCommandLine(const std::wstring& exe, const std::vector<std::wstring>& args) {
    std::wstring cmd = QuoteArgImpl(exe);
    for (const std::wstring& a : args) {
        cmd.push_back(L' ');
        cmd += QuoteArgImpl(a);
    }
    return cmd;
}

Result Run(const std::wstring& exe, const std::vector<std::wstring>& args,
           const std::wstring& cwd, bool capture, const std::wstring& stdinText) {
    Result result;

    SECURITY_ATTRIBUTES sa = {};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE outRead = nullptr, outWrite = nullptr, errRead = nullptr, errWrite = nullptr;
    HANDLE inRead = nullptr, inWrite = nullptr;

    auto closeIf = [](HANDLE& h) {
        if (h && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            h = nullptr;
        }
    };

    if (capture) {
        if (!CreatePipe(&outRead, &outWrite, &sa, 1 << 20) ||
            !CreatePipe(&errRead, &errWrite, &sa, 1 << 16) ||
            !CreatePipe(&inRead, &inWrite, &sa, 1 << 16)) {
            closeIf(outRead); closeIf(outWrite); closeIf(errRead); closeIf(errWrite);
            closeIf(inRead); closeIf(inWrite);
            return result;
        }
        SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
    }

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    if (capture) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = outWrite;
        si.hStdError = errWrite;
        si.hStdInput = inRead;
    }

    PROCESS_INFORMATION pi = {};
    std::wstring cmd = BuildCommandLine(exe, args);
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    const DWORD flags = capture ? CREATE_NO_WINDOW : 0;
    const BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, capture ? TRUE : FALSE,
                                   flags, nullptr, cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);

    closeIf(outWrite);
    closeIf(errWrite);
    closeIf(inRead);

    if (!ok) {
        result.exitCode = (int)GetLastError();
        closeIf(outRead); closeIf(errRead); closeIf(inWrite);
        return result;
    }
    result.launched = true;

    if (capture) {
        if (inWrite && !stdinText.empty()) {
            const std::string utf8 = text::Narrow(stdinText);
            DWORD written = 0;
            WriteFile(inWrite, utf8.data(), (DWORD)utf8.size(), &written, nullptr);
        }
        closeIf(inWrite);
        DrainPipe(outRead, result.stdoutText);
        DrainPipe(errRead, result.stderrText);
        closeIf(outRead);
        closeIf(errRead);
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    if (!GetExitCodeProcess(pi.hProcess, &code)) code = (DWORD)-1;
    result.exitCode = (int)code;

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return result;
}

namespace {

// Drains `pipe` on the calling thread, splitting on newlines and handing each
// complete line to the sink. The converter writes one progress line per step,
// so line granularity is exactly the update rate we want.
void DrainLines(HANDLE pipe, winter::proc::LineSink onLine, void* ctx) {
    std::string pending;
    char buf[4096];
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(pipe, buf, sizeof(buf), &got, nullptr) || got == 0) break;
        pending.append(buf, got);

        for (;;) {
            const size_t nl = pending.find('\n');
            if (nl == std::string::npos) break;
            std::string line = pending.substr(0, nl);
            pending.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (onLine) onLine(ctx, line);
        }
    }
    if (!pending.empty() && onLine) onLine(ctx, pending);
}

// Merged output can have the tail reach the UI after the process has already
// gone; keeping the result code out of the reader lets both finish cleanly.
struct ReaderArgs {
    HANDLE pipe;
    winter::proc::LineSink sink;
    void* ctx;
};

DWORD WINAPI ReaderProc(LPVOID param) {
    auto* args = static_cast<ReaderArgs*>(param);
    DrainLines(args->pipe, args->sink, args->ctx);
    return 0;
}

}  // namespace

int RunHidden(const std::wstring& exe, const std::vector<std::wstring>& args,
              const std::wstring& cwd, LineSink onLine, void* ctx) {
    SECURITY_ATTRIBUTES sa = {};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE read = nullptr, write = nullptr;
    if (!CreatePipe(&read, &write, &sa, 1 << 20)) return (int)GetLastError();
    SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = write;
    si.hStdError = write;
    si.hStdInput = nullptr;

    std::wstring cmd = BuildCommandLine(exe, args);
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    PROCESS_INFORMATION pi = {};
    const BOOL started = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr,
                                        cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);
    CloseHandle(write);
    if (!started) {
        const int code = (int)GetLastError();
        CloseHandle(read);
        return code;
    }

    ReaderArgs reader{read, onLine, ctx};
    HANDLE thread = CreateThread(nullptr, 0, ReaderProc, &reader, 0, nullptr);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);

    // The child is gone, so the last bytes are in the pipe already. Waiting for
    // the reader before closing keeps the final lines from being cut off.
    if (thread) {
        WaitForSingleObject(thread, 5000);
        CloseHandle(thread);
    }
    CloseHandle(read);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}

bool IsAlreadyRunning() {
    // Session-local name; two consoles on one box are allowed, one per desktop.
    HANDLE m = CreateMutexW(nullptr, TRUE, L"Global\\WINTER.Instance");
    if (!m) return true;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(m);
        return true;
    }
    return false;  // mutex stays open for process lifetime
}

std::wstring ErrorTail(const std::string& text, int lines) {
    if (text.empty()) return L"(no output)";
    std::vector<std::string> all;
    std::string cur;
    for (char c : text) {
        if (c == '\n') {
            if (!cur.empty() && cur.back() == '\r') cur.pop_back();
            all.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) all.push_back(cur);

    const size_t keep = (size_t)std::max(1, lines);
    const size_t start = all.size() > keep ? all.size() - keep : 0;
    std::string joined;
    for (size_t i = start; i < all.size(); ++i) {
        joined += all[i];
        joined += '\n';
    }
    return text::Trim(text::Widen(joined));
}

}  // namespace winter::proc
