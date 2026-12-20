#pragma once
#include <windows.h>
#include <array>
#include <cstdint>
#include <string>

// Stable dispatcher IDs for displayed buttons 31 and 33.
inline constexpr int JitterMenuOperation = 29;
inline constexpr int FeTeMenuOperation = 32;
inline constexpr bool IsLiteOnMeasurement(int operation) {
    return operation==JitterMenuOperation || operation==FeTeMenuOperation;
}

struct LiteOnPacket {
    DWORD lba=0, sectors=0, reportedLBA=0;
    std::array<BYTE,16> packet{};
    DWORD bytes=0;
};

struct LiteOnReadbackState {
    uint64_t session=0;
    DWORD cursor=0, last=0;
    int timeOffset=-1;
    LiteOnPacket trial;
    bool active=false;
    std::string detail;
};

struct FeTeSample : LiteOnPacket {
    int fe=0, te=0;
};

struct LiteOnFeTeState : LiteOnReadbackState {
    bool confirmed=false;
};
