#pragma once
#include "Recording.h"
#include <windows.h>
class ScsiDrive;
class OpticalDrive;
struct DiscInfo;

namespace CdRwErase {
    // Monotonic time in milliseconds. Tests advance time without sleeping.
    struct Clock {
        ULONGLONG (WINAPI *now)() = GetTickCount64;
        void (WINAPI *wait)(DWORD) = Sleep;
    };
    // For a recorded CD-RW, check the capacity of the identified medium
    // before offering the erase mode and final confirmation.
    [[nodiscard]] EraseResult PrepareForWrite(ScsiDrive& drive, DWORD sectors, Clock clock = {});
    int RunMenu(OpticalDrive& copier, DiscInfo& disc, wchar_t& letter, bool& hasTOC,
                Clock clock = {});
}
