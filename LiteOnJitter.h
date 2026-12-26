#pragma once
#include "LiteOnMeasurement.h"
#include <optional>
#include <functional>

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
    int jitter=0, beta=0; // CL9P beta is separate from the one-second packets
    DWORD blockIndex=0;    // CL9P summary that verified this row
};

enum class Cl9pBetaCadence { Off, PerMinute, PerSecond };
using Cl9pBetaPrompt=std::function<Cl9pBetaCadence()>;

// A separate post-interval observation. Never assign it to a jitter sector.
struct Cl9pBeta {
    int code=0, high=0, reference=0, low=0;
    bool Valid() const {
        return high>0 && high<511 && low<0 && low>-512 && high>reference && reference>low &&
               code==8192*(high-reference)/(high-low);
    }
    double Percent() const { return 100.0*(code-4096)/4096; }
};

struct Cl9pJitterBlock {
    std::optional<Cl9pBeta> beta;
    std::array<BYTE,22> summary{};
    DWORD first=0, seconds=0; // absolute CD time, requested length
    DWORD Count() const { return 256u*summary[0]+summary[1]; }
};

struct LiteOnJitterState : LiteOnReadbackState {
    JitterFormat format=JitterFormat::Unknown;
};
