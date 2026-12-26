#pragma once
#include "LiteOnMeasurement.h"

// Vendor readback formats. None has calibrated units in OptiScan.
enum class JitterFormat { Unknown, LegacyA2, Addressed80, Cl9pRaw };
inline const char* JitterFormatName(JitterFormat format) {
    switch (format) {
    case JitterFormat::LegacyA2: return "DF 1B A2 (12 bytes)";
    case JitterFormat::Addressed80: return "DF 1B 80 (16 bytes)";
    case JitterFormat::Cl9pRaw: return "CL9P FF 10 01 (10-byte raw records)";
    default: return "unconfirmed";
    }
}

struct JitterSample : LiteOnPacket {
    int jitter=0, beta=0; // beta is unavailable for Cl9pRaw
    DWORD blockIndex=0;    // CL9P summary that verified this row
};

struct Cl9pJitterBlock {
    std::array<BYTE,22> summary{};
    DWORD first=0, seconds=0; // absolute CD time, requested length
    DWORD Count() const { return 256u*summary[0]+summary[1]; }
};

struct LiteOnJitterState : LiteOnReadbackState {
    JitterFormat format=JitterFormat::Unknown;
};
