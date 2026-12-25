// WINTER — Windows Downloader and Debloater.
//
// Entry point only: bring up the console, COM, the log, then hand control to the
// single dispatch loop. Every failure path must leave a line in the log.
#include <windows.h>
#include <objbase.h>

#include "core/log.h"
#include "core/paths.h"
#include "core/proc.h"
#include "ui/menu.h"
#include "ui/prompts.h"

int wmain(int argc, wchar_t** argv) {
    (void)argc;
    (void)argv;

    winter::ui::InitConsole();
    winter::paths::Init();
    winter::log::Init();

    // BITS needs a COM apartment; the download engine calls into it from here.
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    if (winter::proc::IsAlreadyRunning()) {
        winter::ui::Fail(L"WINTER is already running.");
        winter::log::Warn(L"second instance refused");
        return 1;
    }

    const int code = winter::ui::Run();

    winter::log::Info(L"exit");
    if (SUCCEEDED(com)) CoUninitialize();
    return code;
}
