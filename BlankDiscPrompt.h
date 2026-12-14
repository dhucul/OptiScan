#pragma once
#include <windows.h>
#include <string>

namespace BlankDiscPrompt {
constexpr UINT Buttons = MB_OKCANCEL | MB_ICONINFORMATION | MB_SETFOREGROUND;
constexpr bool Accepted(int response) { return response == IDOK; }

inline std::wstring Message(wchar_t writer, wchar_t source = 0) {
    std::wstring text;
    if (source == writer) text = L"Remove the source disc. ";
    text += L"Insert a blank CD-R or CD-RW into drive ";
    text += writer;
    text += L": and click OK.";
    if (source && source != writer) {
        text += L"\nLeave the source disc in drive ";
        text += source;
        text += L":";
    }
    return text + L"\n\nIf you selected the wrong drive, click Cancel.";
}
}
