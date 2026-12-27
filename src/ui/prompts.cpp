#include "ui/prompts.h"

#include <windows.h>

#include "core/text.h"

namespace winter::ui {
namespace {

bool g_inputClosed = false;

// Set on the first read: a real console can be read with ReadConsoleW, a pipe
// or file cannot, so redirected input is decoded from raw bytes instead.
bool g_inputProbed = false;
bool g_consoleInput = false;
bool g_utf16Input = false;
std::string g_stdinBytes;

void Emit(const std::string& utf8) {
    if (utf8.empty()) return;
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD written = 0;
    // WriteConsoleA fails when stdout is redirected to a file or a pipe, so the
    // same UTF-8 bytes go out through the handle in that case.
    if (!WriteConsoleA(out, utf8.data(), (DWORD)utf8.size(), &written, nullptr)) {
        WriteFile(out, utf8.data(), (DWORD)utf8.size(), &written, nullptr);
    }
}

void EmitWrapped(const wchar_t* open, const std::wstring& text) {
    Emit(text::Narrow(open) + text::Narrow(text) + "\n");
}

void ProbeInput() {
    if (g_inputProbed) return;
    g_inputProbed = true;
    DWORD mode = 0;
    g_consoleInput = GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) != 0;
}

// Bytes to wide text. Redirected input may arrive as UTF-8 (the console code
// page) or, from PowerShell redirection, as UTF-16LE with a BOM.
std::wstring Decode(const std::string& bytes) {
    if (bytes.empty()) return std::wstring();
    if (bytes.size() >= 2) {
        const unsigned char b0 = (unsigned char)bytes[0];
        const unsigned char b1 = (unsigned char)bytes[1];
        if (b0 == 0xFF && b1 == 0xFE) {
            const size_t count = (bytes.size() - 2) / sizeof(wchar_t);
            return std::wstring(reinterpret_cast<const wchar_t*>(bytes.data() + 2), count);
        }
        if (b0 == 0xEF && b1 == 0xBB) return text::Widen(bytes.substr(3));   // UTF-8 BOM
    }
    if (g_utf16Input) {
        const size_t count = bytes.size() / sizeof(wchar_t);
        return std::wstring(reinterpret_cast<const wchar_t*>(bytes.data()), count);
    }
    const int need = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), (int)bytes.size(), nullptr, 0);
    if (need <= 0) return std::wstring();
    std::wstring out((size_t)need, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, bytes.data(), (int)bytes.size(), out.data(), need);
    return out;
}

// Reads one line from a redirected stdin. Returns false once input ends.
bool ReadRedirectedLine(std::wstring& out) {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    for (;;) {
        // Newlines are found in the raw bytes so a split UTF-16 unit or a split
        // UTF-8 sequence can never be decoded halfway.
        size_t cut = std::string::npos;
        size_t width = 1;
        if (g_utf16Input) {
            cut = g_stdinBytes.find(std::string("\x0A\x00", 2));
            width = 2;
        } else {
            cut = g_stdinBytes.find('\n');
        }
        if (cut != std::string::npos) {
            std::string line = g_stdinBytes.substr(0, cut);
            g_stdinBytes.erase(0, cut + width);
            while (!line.empty() && (line.back() == '\r' || line.back() == '\0')) line.pop_back();
            out = text::Trim(Decode(line));
            return true;
        }

        char buf[1024];
        DWORD got = 0;
        if (!ReadFile(in, buf, sizeof(buf), &got, nullptr) || got == 0) {
            // Trailing text without a newline still counts as one last line.
            if (g_stdinBytes.empty()) return false;
            std::string line = g_stdinBytes;
            g_stdinBytes.clear();
            while (!line.empty() && (line.back() == '\r' || line.back() == '\0')) line.pop_back();
            out = text::Trim(Decode(line));
            return true;
        }
        g_stdinBytes.append(buf, got);
        if (!g_utf16Input && g_stdinBytes.size() >= 2 &&
            (unsigned char)g_stdinBytes[0] == 0xFF && (unsigned char)g_stdinBytes[1] == 0xFE) {
            g_utf16Input = true;
        }
    }
}

}  // namespace

void InitConsole() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (GetConsoleMode(out, &mode)) {
        SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING | ENABLE_PROCESSED_OUTPUT);
    }
}

// Erase the visible screen *and* the scrollback, otherwise every previous
// screen stays reachable by scrolling and the app reads as one long feed.
void ClearScreen() { Emit("\x1b[H\x1b[2J\x1b[3J"); }
void Blank() { Emit("\n"); }
void Line(const std::wstring& text) { Emit(text::Narrow(text) + "\n"); }

void Head(const std::wstring& text) { Emit("\n\x1b[1;36m" + text::Narrow(text) + "\x1b[0m\n"); }

void Ok(const std::wstring& text) { EmitWrapped(L"  \x1b[32m[ok]\x1b[0m ", text); }
void Warn(const std::wstring& text) { EmitWrapped(L"  \x1b[33m[!]\x1b[0m ", text); }
void Fail(const std::wstring& text) { EmitWrapped(L"  \x1b[31m[x]\x1b[0m ", text); }
void Detail(const std::wstring& text) { EmitWrapped(L"      \x1b[90m", text); }

namespace {

// Shared bar drawing, so a byte run and a counted run look the same shape.
std::wstring Bar(double ratio) {
    const int slots = 24;
    int filled = (int)(ratio * slots);
    if (filled < 0) filled = 0;
    if (filled > slots) filled = slots;

    std::wstring bar;
    for (int i = 0; i < slots; ++i) bar += (i < filled) ? L'#' : L'-';
    return bar;
}

void DrawProgressLine(const std::wstring& text) { Emit("\r\x1b[2K" + text::Narrow(text)); }

// Usable width of the console window, in characters. Re-read on every draw, so
// a window that grows or shrinks mid-run is followed instead of guessed at once.
size_t ConsoleWidth() {
    CONSOLE_SCREEN_BUFFER_INFO info = {};
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) {
        const int width = (int)info.srWindow.Right - (int)info.srWindow.Left + 1;
        // A narrow window would otherwise elide the label down to nothing.
        if (width >= 40) return (size_t)width;
    }
    return 80;
}

// Shortens in the middle, keeping both ends of a package name: the family and
// the architecture stand at the front, the build and language at the back, and a
// tail-only cut hides exactly the part that tells two variants apart.
std::wstring ElideMiddle(const std::wstring& value, size_t room) {
    if (room == 0) return std::wstring();
    if (value.size() <= room) return value;
    if (room <= 3) return value.substr(0, room);

    const std::wstring mark = L"...";
    const size_t keep = room - mark.size();
    const size_t head = (keep + 1) / 2;
    const size_t tail = keep - head;
    return value.substr(0, head) + mark + value.substr(value.size() - tail);
}

// One row, always. The prefix is the bar and the counters and is never cut; only
// the label gives way. A line wider than the window wraps, and every wrapped line
// leaves a stale copy behind that the next redraw cannot clear.
void DrawProgressWithLabel(const std::wstring& prefix, const std::wstring& label) {
    const size_t width = ConsoleWidth();
    const size_t used = prefix.size();
    // One column is left free so a full row does not trigger an automatic wrap.
    const size_t room = width > used + 1 ? width - used - 1 : 0;
    DrawProgressLine(prefix + ElideMiddle(label, room));
}

}  // namespace

void Progress(long long done, long long total, const std::wstring& label) {
    if (total <= 0) {
        DrawProgressWithLabel(text::Format(L"  %s  ", text::HumanBytes(done).c_str()), label);
        return;
    }

    const double ratio = (double)done / (double)total;
    DrawProgressWithLabel(text::Format(L"  [%s] %5.1f%%  %s / %s  ", Bar(ratio).c_str(),
                                       ratio * 100.0, text::HumanBytes(done).c_str(),
                                       text::HumanBytes(total).c_str()),
                          label);
}

// Same line, rendered in items. Passing counts through the byte formatter is
// how a 142 item debloat run used to read "1 B / 128 B".
void ProgressCount(long long done, long long total, const std::wstring& label) {
    if (total <= 0) {
        DrawProgressWithLabel(L"  0 / 0 items  ", label);
        return;
    }

    const double ratio = (double)done / (double)total;
    DrawProgressWithLabel(text::Format(L"  [%s] %5.1f%%  %lld / %lld items  ", Bar(ratio).c_str(),
                                       ratio * 100.0, done, total),
                          label);
}

void ProgressDone() { Emit("\r\x1b[2K"); }

namespace {

// Elapsed clock for a hidden tool. It starts on the first phase call, so the
// caller can hand over a step name without keeping any timer of its own.
ULONGLONG g_phaseStart = 0;

std::wstring ElapsedClock() {
    if (g_phaseStart == 0) g_phaseStart = GetTickCount64();
    const ULONGLONG seconds = (GetTickCount64() - g_phaseStart) / 1000;
    const ULONGLONG hours = seconds / 3600;
    const ULONGLONG minutes = (seconds / 60) % 60;
    if (hours > 0) return text::Format(L"%llu:%02llu:%02llu", hours, minutes, seconds % 60);
    return text::Format(L"%02llu:%02llu", minutes, seconds % 60);
}

}  // namespace

void PhaseLine(const std::wstring& text) {
    DrawProgressWithLabel(text::Format(L"  %s  ", ElapsedClock().c_str()), text);
}

void PhaseProgress(long long done, long long total, const std::wstring& text) {
    // The long DISM passes have no meaningful total, so the number alone is the
    // honest form: it still moves, which is the point of showing it.
    if (total <= 0) {
        DrawProgressWithLabel(text::Format(L"  %s  %s  ", ElapsedClock().c_str(),
                                           text::HumanBytes(done).c_str()),
                              text);
        return;
    }

    const double ratio = (double)done / (double)total;
    if (ratio < 0.0 || ratio > 1.0) {
        DrawProgressWithLabel(text::Format(L"  %s  %s  ", ElapsedClock().c_str(),
                                           text::HumanBytes(done).c_str()),
                              text);
        return;
    }
    DrawProgressWithLabel(text::Format(L"  %s  [%s] %5.1f%%  %s / %s  ",
                                       ElapsedClock().c_str(), Bar(ratio).c_str(),
                                       ratio * 100.0, text::HumanBytes(done).c_str(),
                                       text::HumanBytes(total).c_str()),
                          text);
}

void PhaseCount(long long done, long long total, const std::wstring& text) {
    if (total <= 0) {
        PhaseLine(text);
        return;
    }
    if (done < 0) done = 0;
    if (done > total) done = total;
    const double ratio = (double)done / (double)total;
    DrawProgressWithLabel(text::Format(L"  %s  [%s] %5.1f%%  %lld / %lld steps  ",
                                       ElapsedClock().c_str(), Bar(ratio).c_str(),
                                       ratio * 100.0, done, total),
                          text);
}

void PhaseDone() {
    g_phaseStart = 0;
    ProgressDone();
}

namespace {

struct SpinnerState {
    HANDLE thread = nullptr;
    volatile LONG stop = 0;
    std::wstring label;
};

// Only animate when stdout is a real console: redirected output would gain a
// stream of carriage-return redraws that mean nothing in a file.
bool ConsoleOut() {
    DWORD mode = 0;
    return GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &mode) != 0;
}

DWORD WINAPI SpinProc(LPVOID param) {
    SpinnerState* state = static_cast<SpinnerState*>(param);
    const wchar_t frames[] = {L'|', L'/', L'-', L'\\'};
    size_t frame = 0;
    while (InterlockedCompareExchange(&state->stop, 1, 1) == 0) {
        std::wstring text = L"  ";
        text.push_back(frames[frame]);
        text += L"  ";
        text += state->label;
        Emit("\r\x1b[2K" + text::Narrow(text));
        frame = (frame + 1) % 4;
        // Waits in short slices so stopping never lags behind the caller.
        for (int i = 0; i < 6; ++i) {
            if (InterlockedCompareExchange(&state->stop, 1, 1) != 0) break;
            Sleep(20);
        }
    }
    return 0;
}

}  // namespace

Spinner::Spinner(std::wstring label) {
    if (!ConsoleOut()) return;

    SpinnerState* state = new SpinnerState();
    state->label = std::move(label);
    // Left on the parent thread's handle so the destructor can wait on it.
    state->thread = CreateThread(nullptr, 0, SpinProc, state, 0, nullptr);
    if (!state->thread) {
        delete state;
        return;
    }
    state_ = state;
}

Spinner::~Spinner() {
    if (!state_) return;
    SpinnerState* state = static_cast<SpinnerState*>(state_);
    InterlockedExchange(&state->stop, 1);
    WaitForSingleObject(state->thread, 2000);
    CloseHandle(state->thread);
    delete state;
    state_ = nullptr;
    ProgressDone();
}

std::wstring ReadLine(const std::wstring& prompt) {
    if (g_inputClosed) return std::wstring();
    Emit(text::Narrow(prompt));

    ProbeInput();
    if (!g_consoleInput) {
        std::wstring line;
        if (!ReadRedirectedLine(line)) {
            g_inputClosed = true;
            return std::wstring();
        }
        return line;
    }

    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    std::wstring line;
    wchar_t buf[256];
    for (;;) {
        DWORD got = 0;
        if (!ReadConsoleW(in, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])), &got, nullptr) || got == 0) {
            g_inputClosed = true;
            return text::Trim(line);
        }
        line.append(buf, got);
        if (line.find(L'\n') != std::wstring::npos) break;
    }
    return text::Trim(line);
}

bool ReadInt(int& value, int lo, int hi, const std::wstring& prompt) {
    const std::wstring raw = ReadLine(prompt);
    if (g_inputClosed || raw.empty()) return false;

    wchar_t* end = nullptr;
    const long parsed = wcstol(raw.c_str(), &end, 10);
    if (end == raw.c_str() || parsed < lo || parsed > hi) return false;
    value = (int)parsed;
    return true;
}

bool Confirm(const std::wstring& question) {
    // The question sits on its own row and the typed prompt on the next one:
    // targets such as a long image path plus an index number are wider than a
    // console row, and gluing the prompt to them wrapped the line mid-sentence.
    Line(L"  " + question);
    const std::wstring answer = ReadLine(L"  Continue? [y/N] ");
    const std::string typed = text::Narrow(text::Trim(answer));
    // y and yes are the same answer; anything else, including an empty line, is
    // a no. The long "type yes" form made every confirmation a spelling test.
    return text::IEquals(typed, "y") || text::IEquals(typed, "yes");
}

void Pause(const std::wstring& message) {
    if (g_inputClosed) return;
    ReadLine(L"  " + message + L" ");
}

bool InputClosed() { return g_inputClosed; }

}  // namespace winter::ui
