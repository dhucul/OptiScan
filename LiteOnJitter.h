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

// A CL9P peak is a reason to inspect a window, never a quality grade.
// Larger values take precedence when several seconds share a graph column.
enum class PeakMark { None, Silence, Verified, Review, Unknown, NoMatch, Warning };
struct Cl9pTrackCheck {
    int number=0;
    DWORD first=0, end=0; // TOC index 01 to next index 01, exclusive
    unsigned paired=0, c2=0, changed=0, disputed=0, tail20=0;
    bool reference=false, calculated=false;
    uint32_t v1=0, v2=0;
    unsigned confidence1=0, confidence2=0;
    int verificationOffset=0; // AccurateRip shift after the CL9P +6 correction
    bool readWithoutReference=true; // A peak or servo warning still needs C2.
    bool NeedsRead() const { return reference || readWithoutReference; }
    bool Matched() const { return confidence1 || confidence2; }
    PeakMark Mark() const {
        if (c2 || changed) return PeakMark::Warning;
        if (reference && calculated && !Matched()) return PeakMark::NoMatch;
        if (paired!=end-first || disputed || (reference && !calculated)) return PeakMark::Unknown;
        return Matched() ? PeakMark::Verified : PeakMark::Review;
    }
};
struct Cl9pPeakReview {
    double rise=0;
    unsigned pairedSectors=0,tail20=0;
    bool silentEnd=false,c2=false,different=false,disputed=false;
    PeakMark Mark() const {
        if (c2 || different) return PeakMark::Warning;
        if (pairedSectors!=76 || disputed) return PeakMark::Unknown;
        return silentEnd ? PeakMark::Silence : PeakMark::Review;
    }
};

struct JitterSample : LiteOnPacket {
    std::optional<Cl9pPeakReview> peak;
    int jitter=0, beta=0; // CL9P beta is separate from the one-second packets
    DWORD blockIndex=0;    // CL9P summary that verified this row
};

enum class Cl9pBetaCadence { Off, PerSecond };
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
    bool betaRechecked=false;
    DWORD Count() const { return 256u*summary[0]+summary[1]; }
};

struct LiteOnJitterState : LiteOnReadbackState {
    JitterFormat format=JitterFormat::Unknown;
};
