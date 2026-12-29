#pragma once
// Console helpers: one place for reading input and drawing status.
#include <string>

namespace winter::ui {

void InitConsole();          // UTF-8 output, ANSI colours
void ClearScreen();
void Blank();
void Line(const std::wstring& text);
void Head(const std::wstring& text);          // section heading
void Ok(const std::wstring& text);
void Warn(const std::wstring& text);
void Fail(const std::wstring& text);
void Detail(const std::wstring& text);        // indented, dim

// Redraws one progress line in place. A non-positive total shows bytes only.
void Progress(long long done, long long total, const std::wstring& label);
// Same row with a live transfer speed after the counters. `done` must be a
// figure that only grows, so the bar reflects bytes really present and the
// speed sampler cannot read a fresh file as a stall. Reset by ProgressDone.
void ProgressRate(long long done, long long total, const std::wstring& label);
// The download row: the bar measures bytes on disk, while the speed is taken
// from bytes actually received over the link. They are separate counts because
// the disk figure jumps whenever a finished file is credited, which would read
// as a burst no connection ever made. A zero or non-growing net figure shows the
// row without a speed rather than a fabricated one.
void ProgressNet(long long done, long long total, long long net, const std::wstring& label);
// Same bar for work measured in items: prints "n / total items".
void ProgressCount(long long done, long long total, const std::wstring& label);
// One in-place line for a hidden tool: elapsed time plus its latest step. The
// clock starts on the first call, so the caller does not have to track it.
void PhaseLine(const std::wstring& text);
// Same line with live byte counters when the phase has measurable progress.
// A non-positive total keeps it as bare bytes, which is what the long DISM
// passes look like: no percentage exists, but the number still moves.
void PhaseProgress(long long done, long long total, const std::wstring& text);
// Same line driven by a ratio the caller has already worked out, which is how a
// multi stage tool gets one smooth percentage instead of a bar that jumps at
// each stage. The ratio is clamped to 0..1 and held above the last value drawn,
// so a tool that revisits an earlier stage cannot walk the bar backwards.
// `bytes` is the size of the file being written, or 0 for a stage that has none.
void PhaseRatio(double ratio, long long bytes, const std::wstring& text);
void PhaseDone();
void ProgressDone();

// Spinner for a blocking call that reports no progress of its own (DISM's
// mount and unmount). Draws on a worker thread so a long wait never looks
// like a hang; the destructor stops it and clears the line.
class Spinner {
public:
    explicit Spinner(std::wstring label);
    ~Spinner();

    Spinner(const Spinner&) = delete;
    Spinner& operator=(const Spinner&) = delete;

private:
    std::wstring label_;
    void* state_ = nullptr;   // thread handle and stop flag, allocated on start
};

std::wstring ReadLine(const std::wstring& prompt);
bool ReadInt(int& value, int lo, int hi, const std::wstring& prompt);

// Destructive gate: y or yes continues, anything else answers no.
bool Confirm(const std::wstring& question);

void Pause(const std::wstring& message = L"Press Enter to continue...");

bool InputClosed();          // true once stdin hit EOF

}  // namespace winter::ui
