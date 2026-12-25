#include "ui/credits.h"

#include <string>

#include "core/text.h"
#include "ui/prompts.h"

namespace winter::ui {
namespace {

struct Name {
    const wchar_t* who;
    const wchar_t* role;
};

const Name kAuthors[] = {
    {L"sigxz", L"author"},
    {L"OpenCode", L"agent harness"},
    {L"DeepSeek V4.1 Flash", L"pair programmer"},
};

// Pads on the right so the right-hand column lines up without printf widths.
std::wstring Pad(const std::wstring& text, size_t width) {
    if (text.size() >= width) return text + L" ";
    return text + std::wstring(width - text.size(), L' ');
}

}  // namespace

void ShowCredits() {
    Head(L"Credits");

    for (const Name& n : kAuthors) {
        Line(L"  \x1b[1;37m" + Pad(n.who, 20) + L"\x1b[0m\x1b[90m" + n.role + L"\x1b[0m");
    }

    Blank();
    Detail(L"Built with UUP dump, uup-converter-wimlib, wimlib, 7-Zip, aria2, cdimage and xorriso.");
    Detail(L"Windows components (DISM, BITS, bootmgr, bootsect) come from your own install.");
}

}  // namespace winter::ui
