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

namespace {

// Speed sampling state. The window is short on purpose: a wireless drop or a
// stalled connection shows up within a second instead of being averaged away
// by a minute of faster history. The first sample only sets the baseline, so
// the figure appears one tick after the run starts rather than as a spike.
ULONGLONG g_rateTime = 0;
long long g_rateBytes = 0;
double g_rateSpeed = 0.0;
bool g_rateSeeded = false;

// Redraw throttle. The download engine reports progress once per socket read,
// which on a fast link is thousands of calls a second. Redrawing on every one
// floods the console with carriage-return erases faster than the terminal can
// paint them, and the row visibly stutters. A repaint every ~120 ms is smooth to
// the eye and cheap, and the last call before the run ends still lands because
// the caller's final report is forced through by the byte-delta test.
ULONGLONG g_rateDraw = 0;
long long g_rateDrawn = -1;

// The download runs one file at a time and each one is fetched by several
// competing tiers of a single connection, so the raw per-read figure swings
// wildly: a fresh connection starts at a trickle, a retry rewinds, a small
// bundle finishes in one tick. Averaging over a short sliding window instead of
// over the last socket read turns that into a figure that moves steadily, while
// still reacting to a real stall within a couple of seconds.
const size_t kRateWindow = 8;
struct RateSample {
    ULONGLONG time = 0;
    long long bytes = 0;
};
RateSample g_rateSamples[kRateWindow];
size_t g_rateCount = 0;
size_t g_rateNext = 0;

std::wstring RateText() {
    if (g_rateSpeed < 1.0) return std::wstring();
    return text::HumanBytes((long long)g_rateSpeed) + L"/s";
}

// Link speed for the download row, sampled from bytes received rather than
// bytes on disk. The disk figure leaps whenever a verified file is credited,
// which produced rates no connection could reach. This sampler sees only the
// socket, so its figure is the internet speed the user asked for.
//
// Three states are possible and each is deliberate:
//   no figure yet        nothing has been received in this window
//   a figure             WinHTTP is transferring and the link is measurable
//   no figure again      BITS or aria2c has the file; they report nothing
//                        per byte, so silence beats a guess
ULONGLONG g_netDraw = 0;
long long g_netDrawn = -1;
long long g_netLast = 0;          // last net total handed in
RateSample g_netSamples[kRateWindow];
size_t g_netSamplesValid = 0;
size_t g_netNext = 0;
double g_netSpeed = 0.0;

std::wstring NetRateText() {
    if (g_netSpeed < 1.0) return std::wstring();
    return text::HumanBytes((long long)g_netSpeed) + L"/s";
}

}  // namespace

// Same bar as Progress, plus the current transfer speed. Kept separate so the
// rows that have no meaningful rate (an item count, a DISM phase) never show a
// zero that would read as a stall. An unfinished download shows speed alone;
// once it is done the speed would only be a memory of the past.
//
void ProgressRate(long long done, long long total, const std::wstring& label) {
    const ULONGLONG now = GetTickCount64();

    // Sample into a fixed ring. The oldest sample stays put until the ring is
    // full, so the figure is a real average over the traffic that has landed
    // rather than a spike off a single socket read.
    const size_t newest = (g_rateNext + kRateWindow - 1) % kRateWindow;
    if (g_rateCount == 0 || now - g_rateSamples[newest].time >= 120) {
        g_rateSamples[g_rateNext] = RateSample{now, done};
        g_rateNext = (g_rateNext + 1) % kRateWindow;
        if (g_rateCount < kRateWindow) ++g_rateCount;

        if (g_rateCount >= 2) {
            // A ring that has just wrapped covers about one second, which is long
            // enough to smooth a burst and short enough that a stall shows up
            // immediately.
            const size_t oldest = (g_rateNext - g_rateCount + kRateWindow) % kRateWindow;
            const RateSample& from = g_rateSamples[oldest];
            const ULONGLONG span = now - from.time;
            if (span >= 200) {
                const long long delta = done - from.bytes;
                // A rewind is a retry, not negative speed: report zero and let
                // the window recover instead of drawing a nonsense figure.
                g_rateSpeed = delta > 0 ? (double)delta / ((double)span / 1000.0) : 0.0;
            }
        }
    }

    // The rate sampler still sees every call, so the average stays fresh; only
    // the repaint is throttled. A finished run is always drawn, so the last
    // visible figure is the real total rather than a frame a moment early.
    const bool settled = total > 0 && done >= total;
    if (!settled && done == g_rateDrawn) return;
    if (!settled && g_rateDraw != 0 && now - g_rateDraw < 120) return;
    g_rateDraw = now;
    g_rateDrawn = done;

    const std::wstring rate = RateText();
    if (total <= 0) {
        DrawProgressWithLabel(text::Format(L"  %s  %s  ", text::HumanBytes(done).c_str(),
                                           rate.c_str()),
                              label);
        return;
    }

    const double ratio = (double)done / (double)total;
    if (rate.empty()) {
        DrawProgressWithLabel(text::Format(L"  [%s] %5.1f%%  %s / %s  ", Bar(ratio).c_str(),
                                           ratio * 100.0, text::HumanBytes(done).c_str(),
                                           text::HumanBytes(total).c_str()),
                              label);
        return;
    }
    DrawProgressWithLabel(text::Format(L"  [%s] %5.1f%%  %s / %s  %s  ", Bar(ratio).c_str(),
                                       ratio * 100.0, text::HumanBytes(done).c_str(),
                                       text::HumanBytes(total).c_str(), rate.c_str()),
                          label);
}

void ProgressNet(long long done, long long total, long long net, const std::wstring& label) {
    const ULONGLONG now = GetTickCount64();

    // A shrinking net figure means the engine restarted a transfer. Treat it as
    // a new baseline instead of a negative delta, so the speed never reads as a
    // rewind and recovers within one window.
    if (net < g_netLast) {
        g_netSamplesValid = 0;
        g_netNext = 0;
        g_netSpeed = 0.0;
    }
    g_netLast = net;

    // Sample at most every 120 ms, same cadence as the disk sampler, so a burst
    // of socket reads is averaged rather than drawn as a spike.
    const size_t newest = (g_netNext + kRateWindow - 1) % kRateWindow;
    const bool due = g_netSamplesValid == 0 || now - g_netSamples[newest].time >= 120;
    if (due) {
        g_netSamples[g_netNext] = RateSample{now, net};
        g_netNext = (g_netNext + 1) % kRateWindow;
        if (g_netSamplesValid < kRateWindow) ++g_netSamplesValid;

        if (g_netSamplesValid >= 2) {
            const size_t oldest = (g_netNext - g_netSamplesValid + kRateWindow) % kRateWindow;
            const RateSample& from = g_netSamples[oldest];
            const ULONGLONG span = now - from.time;
            if (span >= 200) {
                const long long delta = net - from.bytes;
                g_netSpeed = delta > 0 ? (double)delta / ((double)span / 1000.0) : 0.0;
            }
        }
    }

    // A figure received in the last second is still current; an older one is a
    // tier that reports nothing, and is dropped rather than shown stale.
    const size_t lastSample = (g_netNext + kRateWindow - 1) % kRateWindow;
    if (g_netSamplesValid > 0 && now - g_netSamples[lastSample].time > 1200) {
        g_netSpeed = 0.0;
    }

    const bool settled = total > 0 && done >= total;
    if (!settled && g_netDraw != 0) {
        const ULONGLONG since = now - g_netDraw;
        if (since < 120) return;
        // The bar can stand still while a slow transfer still needs a moving
        // speed, so a frame is allowed every 400 ms even with no new bytes.
        if (done == g_netDrawn && since < 400) return;
    }
    g_netDraw = now;
    g_netDrawn = done;

    const std::wstring rate = NetRateText();
    if (total <= 0) {
        DrawProgressWithLabel(text::Format(L"  %s  %s  ", text::HumanBytes(done).c_str(),
                                           rate.c_str()),
                              label);
        return;
    }

    const double ratio = (double)done / (double)total;
    if (rate.empty()) {
        DrawProgressWithLabel(text::Format(L"  [%s] %5.1f%%  %s / %s  ", Bar(ratio).c_str(),
                                           ratio * 100.0, text::HumanBytes(done).c_str(),
                                           text::HumanBytes(total).c_str()),
                              label);
        return;
    }
    DrawProgressWithLabel(text::Format(L"  [%s] %5.1f%%  %s / %s  %s  ", Bar(ratio).c_str(),
                                       ratio * 100.0, text::HumanBytes(done).c_str(),
                                       text::HumanBytes(total).c_str(), rate.c_str()),
                          label);
}

void ProgressDone() {
    Emit("\r\x1b[2K");
    g_rateSeeded = false;
    g_rateSpeed = 0.0;
    g_rateDraw = 0;
    g_rateDrawn = -1;
    g_netSpeed = 0.0;
    g_netSamplesValid = 0;
    g_netDraw = 0;
    g_netDrawn = -1;
    g_netLast = 0;
}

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

// Write rate for a phase that reports bytes. Kept apart from the download
// sampler so the two rows never share an average, and so a new file inside a
// phase starts from its own baseline instead of the previous one's speed.
ULONGLONG g_phaseRateTime = 0;
long long g_phaseRateBytes = 0;
double g_phaseRateSpeed = 0.0;

// Highest ratio drawn so far in this phase run. Held here rather than inside the
// draw call so PhaseDone can clear it: a second converter run must start its bar
// at zero instead of inheriting the first run's finished curve.
double g_phaseRatioHigh = 0.0;

std::wstring PhaseRate(long long bytes) {
    const ULONGLONG now = GetTickCount64();
    if (g_phaseRateTime == 0 || bytes < g_phaseRateBytes) {
        g_phaseRateTime = now;
        g_phaseRateBytes = bytes;
        g_phaseRateSpeed = 0.0;
        return std::wstring();
    }
    // An unchanged figure means no new sample has landed, not that the write
    // stopped: the mount tree is walked on a slower cadence than the row is
    // redrawn. Keeping the last speed is honest; decaying it would make a busy
    // stage read as a stall every other second.
    if (bytes == g_phaseRateBytes) {
        if (g_phaseRateSpeed < 1.0) return std::wstring();
        return text::HumanBytes((long long)g_phaseRateSpeed) + L"/s";
    }
    const ULONGLONG elapsed = now - g_phaseRateTime;
    if (elapsed >= 400) {
        const double instant = (double)(bytes - g_phaseRateBytes) / ((double)elapsed / 1000.0);
        g_phaseRateSpeed = instant > 0.0 ? instant * 0.4 + g_phaseRateSpeed * 0.6
                                        : g_phaseRateSpeed * 0.6;
        g_phaseRateTime = now;
        g_phaseRateBytes = bytes;
    }
    if (g_phaseRateSpeed < 1.0) return std::wstring();
    return text::HumanBytes((long long)g_phaseRateSpeed) + L"/s";
}

// One shape for every phase row: bar, percentage, counters, optional speed,
// then the elapsed clock and the step. The bar always rests on a fraction that
// is really known, which is why a byte phase with no total reports its stage
// count instead of drawing a bar that could never move.
std::wstring PhasePrefix(double ratio, const std::wstring& counters, const std::wstring& rate) {
    std::wstring out = text::Format(L"  [%s] %5.1f%%  ", Bar(ratio).c_str(), ratio * 100.0);
    out += counters;
    if (!rate.empty()) {
        out += L"  ";
        out += rate;
    }
    out += text::Format(L"  %s  ", ElapsedClock().c_str());
    return out;
}

}  // namespace

void PhaseLine(const std::wstring& text) {
    DrawProgressWithLabel(PhasePrefix(0.0, std::wstring(), std::wstring()), text);
}

void PhaseProgress(long long done, long long total, const std::wstring& text) {
    if (done < 0) done = 0;
    // Without a total there is no honest percentage, so the row shows the bytes
    // and the clock alone rather than a bar invented on a guess.
    if (total <= 0) {
        DrawProgressWithLabel(PhasePrefix(0.0, text::HumanBytes(done), std::wstring()), text);
        return;
    }
    if (done > total) done = total;

    const double ratio = (double)done / (double)total;
    DrawProgressWithLabel(
        PhasePrefix(ratio, text::HumanBytes(done) + L" / " + text::HumanBytes(total),
                    PhaseRate(done)),
        text);
}

void PhaseRatio(double ratio, long long bytes, const std::wstring& text) {
    // Held above the last value drawn. A stage can be announced again after its
    // own file was deleted and rewritten, and a bar that steps backwards reads as
    // a restart even when the run is healthy.
    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;
    if (ratio < g_phaseRatioHigh) ratio = g_phaseRatioHigh;
    g_phaseRatioHigh = ratio;

    std::wstring counters;
    std::wstring rate;
    if (bytes > 0) {
        counters = text::HumanBytes(bytes);
        rate = PhaseRate(bytes);
    }
    DrawProgressWithLabel(PhasePrefix(ratio, counters, rate), text);
}

void PhaseDone() {
    g_phaseStart = 0;
    g_phaseRateTime = 0;
    g_phaseRateBytes = 0;
    g_phaseRateSpeed = 0.0;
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
