#pragma once
#include <ostream>

// Advice explains the strongest observation. It never changes the scan grade,
// audio verification, track layout or the decision to start a write.
namespace DiscAdvice {
enum class Action { None, Test, Replace };

struct Recommendation {
    Action action = Action::None;
    const char* reason = "";
    const char* next = "";

    void Consider(Recommendation other) {
        if (other.action > action) *this = other;
    }

    void Print(std::ostream& out, const char* prefix = "") const {
        if (action == Action::None) return;
        out << prefix << (action == Action::Replace ? "Replacement disc recommended" :
            "Further testing recommended") << '\n'
            << prefix << reason << '\n' << prefix << next << '\n';
    }
};

constexpr Recommendation Test(const char* reason,
    const char* next = "Run Full Multi-Pass Verification (12), preferably on another drive.") {
    return {Action::Test, reason, next};
}

constexpr Recommendation Replace(const char* reason,
    const char* next = "Make a secure backup now. Verify the audio before writing a new disc.") {
    return {Action::Replace, reason, next};
}

inline constexpr auto Uncorrectable = Replace("The drive reported uncorrectable errors.");
inline constexpr auto ReadFailures = Replace("Audio reads failed repeatedly.");
inline constexpr auto AudioDisagreement = Replace("Independent reads repeatedly returned different audio.");
inline constexpr auto RepeatedC2 = Replace("C2 activity recurred in the same area on independent reads.");
inline constexpr auto CheckAudio = Test("Audio reads failed or disagreed. Check whether the problem repeats.");
inline constexpr auto CheckC2 = Test("C2 activity needs independent confirmation.");
inline constexpr auto CheckQ = Test("Subchannel timing or integrity needs confirmation.",
    "Check track seeking and repeat the subchannel scan (17) on another drive.");
inline constexpr auto CheckReference = Test("Audio checksums differ from the AccurateRip reference.",
    "Check the pressing and drive offset, then verify the audio independently.");
inline constexpr auto BurnMismatch = Replace("Recorded audio or track layout differs from the write source.",
    "Verify the source image and settings before recording a replacement.");
inline constexpr auto CheckBurn = Test("The recorded copy needs further verification.",
    "Check the source and repeat readback on another drive before burning again.");

struct PregapFindings {
    bool audioErrors, unresolved, unverified, subchannelWarning, tocOnly;
};

constexpr Recommendation Pregap(PregapFindings findings) {
    // A boundary probe samples audio once. Even a completely unreadable
    // window needs independent audio verification before recommending a burn.
    if (findings.audioErrors) return CheckAudio;
    if (findings.unresolved || findings.unverified)
        return Test("One or more pregap boundaries remain uncertain.",
            "Rescan (27) on another drive before copying the exact track timing.");
    if (findings.subchannelWarning)
        return Test("The scan found a subchannel anomaly.",
            "Run Quality Scan (7) and Subchannel Integrity Check (17).");
    if (findings.tocOnly)
        return Test("Track 1 uses the TOC start without Q confirmation.",
            "If exact Track 1 timing matters, rescan (27) on another drive.");
    return {};
}
} // namespace DiscAdvice
