#pragma once
#include "LiteOnMeasurement.h"

// Vendor readback formats. Neither has calibrated units in OptiScan.
enum class JitterFormat { Unknown, LegacyA2, Addressed80 };
inline const char* JitterFormatName(JitterFormat format) {
    switch (format) {
    case JitterFormat::LegacyA2: return "DF 1B A2 (12 bytes)";
    case JitterFormat::Addressed80: return "DF 1B 80 (16 bytes)";
    default: return "unconfirmed";
    }
}

struct JitterSample : LiteOnPacket {
    int jitter=0, beta=0;
};

struct LiteOnJitterState : LiteOnReadbackState {
    JitterFormat format=JitterFormat::Unknown;
};
