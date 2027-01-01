#pragma once
#include <iostream>
#include <optional>
#include <sstream>

// Advice explains the strongest observation. It never changes the scan grade,
// audio verification, track layout or the decision to start a write.
namespace DiscAdvice {
enum class Action { None, Test, Replace };
enum class Evidence { General, AudioRead, Reference, Subchannel, RecoveredLayout, BurnLayout, RWOnly };

struct Recommendation {
    Action action = Action::None;
    const char* reason = "";
    const char* next = "";
    // A missing verdict is not evidence that the scan was clean.
    bool clean = false;
    Evidence evidence = Evidence::General;
    // A multi-pass scan can establish audio agreement and report bad Q at once.
    bool consistentAudio = false;
    bool timingWarning = false;

    constexpr Recommendation For(Evidence kind) const {
        auto tagged = *this;
        tagged.evidence = kind;
        return tagged;
    }

    void Consider(Recommendation other) {
        const bool timing = timingWarning || other.timingWarning;
        if (other.action > action) *this = other;
        timingWarning = timing;
    }

    void Print(std::ostream& out, const char* prefix = "") const;
};

// Keep the console verdict until the menu has finished printing tracks,
// graphs, history and file paths. Log streams still receive their own advice
// immediately. Each button press or batch step owns a separate scope.
class ConsoleSummary {
    inline static thread_local ConsoleSummary* current = nullptr;
    ConsoleSummary* previous = current;
    std::optional<Recommendation> scan;
    bool rescan;
    friend struct Recommendation;
public:
    explicit ConsoleSummary(bool isRescan = false) : rescan(isRescan) { current = this; }
    ~ConsoleSummary() { current = previous; }
    ConsoleSummary(const ConsoleSummary&) = delete;
    ConsoleSummary& operator=(const ConsoleSummary&) = delete;

    static bool Active() { return current != nullptr; }
    const std::optional<Recommendation>& Scan() const { return scan; }

    static void PrintSource(const Recommendation& finding) {
        if (finding.action == Action::None) return;
        std::ostringstream block;
        block << "\n=== Source disc recommendation ===\n";
        finding.Print(block);
        std::cout << block.view() << std::flush;
    }

    // The caller supplies only the pregap result for the validated source.
    bool Finish(bool completed, bool cancelled, std::optional<Recommendation> pregap = {}) const {
        if (cancelled || (!scan && !pregap)) return false;
        Recommendation result = scan ? *scan : *pregap;
        if (scan && pregap) result.Consider(*pregap);
        // Only Rescan can present a clean pregap probe as the main result.
        if (result.action == Action::None && (!completed || (!scan && !rescan))) return false;

        std::ostringstream block;
        block << "\n=== Disc recommendation ===\n";
        if (result.action != Action::None) result.Print(block);
        else if (!result.clean) block << "This scan did not establish a disc recommendation.\n";
        else block << (scan ? "No action suggested by this scan.\n" :
            "No action suggested by the pregap scan.\n");
        std::cout << block.view() << std::flush;
        return true;
    }
};

inline void Recommendation::Print(std::ostream& out, const char* prefix) const {
    if (&out == &std::cout && ConsoleSummary::current) {
        auto& scan = ConsoleSummary::current->scan;
        if (!scan) scan = *this;
        else scan->Consider(*this);
        return;
    }
    if (action == Action::None) return;
    out << prefix << (action == Action::Replace ? "Replacement disc recommended" :
        "Further testing recommended") << '\n'
        << prefix << reason << '\n' << prefix << next << '\n';
}

constexpr Recommendation Test(const char* reason,
    const char* next = "Run Full Multi-Pass Verification (12), preferably on another drive.") {
    return {Action::Test, reason, next};
}

constexpr Recommendation Replace(const char* reason,
    const char* next = "Make a secure backup now. Verify the audio before writing a new disc.") {
    return {Action::Replace, reason, next};
}

inline constexpr Recommendation Clean{.clean = true};
inline constexpr auto CheckMeasurement = Test("The drive could not establish a reliable quality measurement.",
    "Repeat the scan on a compatible drive or run Full Multi-Pass Verification (12).");
inline constexpr auto CheckQuality = Test("The scan reported elevated error levels.",
    "Make a secure backup and verify the audio independently with Full Multi-Pass Verification (12).");
inline constexpr auto CheckLayout = Test("The original table of contents could not establish reliable track timing.",
    "Verify the recovered track boundaries on another drive before copying the disc.").For(Evidence::RecoveredLayout);
inline constexpr auto Uncorrectable = Replace("The drive reported uncorrectable errors.").For(Evidence::AudioRead);
inline constexpr auto ReadFailures = Replace("Audio reads failed repeatedly.").For(Evidence::AudioRead);
inline constexpr auto AudioDisagreement = Replace("Independent reads repeatedly returned different audio.").For(Evidence::AudioRead);
inline constexpr auto RepeatedC2 = Replace("C2 activity recurred in the same area on independent reads.");
inline constexpr auto CheckAudio = Test("Audio reads failed or disagreed. Check whether the problem repeats.").For(Evidence::AudioRead);
inline constexpr auto CheckC2 = Test("C2 activity needs independent confirmation.");
inline constexpr auto CheckQ = Test("Subchannel timing or integrity needs confirmation.",
    "Check track seeking and repeat the subchannel scan (17) on another drive.").For(Evidence::Subchannel);
inline constexpr auto CheckReference = Test("Audio checksums differ from the AccurateRip reference.",
    "Check the pressing and drive offset, then verify the audio independently.").For(Evidence::Reference);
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
    return Clean;
}
} // namespace DiscAdvice
