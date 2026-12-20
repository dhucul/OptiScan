#pragma once
#include <windows.h>
class OpticalDrive;
struct DiscInfo;

namespace CdRwErase {
    // Monotonic time in milliseconds. Tests advance time without sleeping.
    struct Clock {
        ULONGLONG (WINAPI *now)() = GetTickCount64;
        void (WINAPI *wait)(DWORD) = Sleep;
    };
    int RunMenu(OpticalDrive& copier, DiscInfo& disc, wchar_t& letter, bool& hasTOC,
                Clock clock = {});
}
