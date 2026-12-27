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
// Same bar for work measured in items: prints "n / total items".
void ProgressCount(long long done, long long total, const std::wstring& label);
// One in-place line for a hidden tool: elapsed time plus its latest step. The
// clock starts on the first call, so the caller does not have to track it.
void PhaseLine(const std::wstring& text);
// Same line with live byte counters when the phase has measurable progress.
// A non-positive total keeps it as bare bytes, which is what the long DISM
// passes look like: no percentage exists, but the number still moves.
void PhaseProgress(long long done, long long total, const std::wstring& text);
// Same line counted in steps, for a run whose stages are known but whose
// duration is not. Shows "n / total steps" beside the elapsed clock.
void PhaseCount(long long done, long long total, const std::wstring& text);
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
