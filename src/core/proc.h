#pragma once
// Child processes with real argument passing (no shell string building).
//
// Third-party tools that need a console (convert-UUP.cmd) are launched with
// Consoles::Run; everything else goes straight through CreateProcessW.
#include <string>
#include <vector>

namespace winter::proc {

struct Result {
    int exitCode = -1;
    std::string stdoutText;   // captured when capture==true
    std::string stderrText;
    bool launched = false;
};

// Runs to completion, waiting. `cwd` may be empty to inherit.
// `capture` routes the child's stdout/stderr into the result instead of the
// console; when false the child shares this console.
Result Run(const std::wstring& exe, const std::vector<std::wstring>& args,
           const std::wstring& cwd, bool capture, const std::wstring& stdinText = L"");

// Sends both streams to the console only — used for interactive tools that
// draw their own progress. Returns the exit code.
int RunInteractive(const std::wstring& exe, const std::vector<std::wstring>& args,
                   const std::wstring& cwd);

// Runs hidden, with its console output captured in the background and handed
// line by line to `onLine`. The converter in the download flow draws a whole
// console UI of its own; this is what lets WINTER show that progress in its own
// window instead of handing the screen over. `onLine` runs on a worker thread,
// so it must be safe to call from there and must not block on the wait.
using LineSink = void (*)(void* ctx, const std::string& line);
int RunHidden(const std::wstring& exe, const std::vector<std::wstring>& args,
              const std::wstring& cwd, LineSink onLine, void* ctx);

// Quotes a single argument for CommandLineToArgvW round-tripping.
std::wstring QuoteArg(const std::wstring& arg);

// Full command line as CreateProcessW expects it.
std::wstring BuildCommandLine(const std::wstring& exe, const std::vector<std::wstring>& args);

// True when another instance of the named mutex already exists.
bool IsAlreadyRunning();

// Last N lines of text, for "print the tool's own error tail".
std::wstring ErrorTail(const std::string& text, int lines = 12);

}  // namespace winter::proc
