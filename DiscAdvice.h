#pragma once
#include <algorithm>
#include <string>
#include <vector>
#include <iostream>
#include <optional>
#include <sstream>

// Advice explains the strongest observation. It never changes the scan grade,
// audio verification, track layout or the decision to start a write.
namespace DiscAdvice {
enum class Action { None, Test, Replace };
enum class Evidence { General, AudioRead, Reference, Subchannel, RecoveredLayout, BurnLayout, RWOnly, ReferenceFile, Coverage, Control };

// Observations survive a change of verdict. Group by track and cause, so
// a shifted clock producing thousands of differences is one listening check.
enum class Priority { Unresolved, Active, Reconstructed, Recovered };
struct Start {
    int track;
    Priority priority;
    std::string cause;
    long long first = -1, last = -1;
    unsigned count = 1;
    std::optional<int> shift;
    bool variable = false;

    std::string Describe() const {
        std::ostringstream out;
        out << "Track " << track << " - " << cause;
        if (shift && !variable && *shift)
            out << " (" << (*shift < 0 ? -*shift : *shift)
                << (*shift == 1 || *shift == -1 ? " frame" : " frames")
                << (*shift > 0 ? " later" : " earlier") << " than reference)";
        if (variable) out << " (varying offset)";
        if (first >= 0) {
            out << " at LBA " << first;
            if (last > first) {
                out << "-" << last;
                if (count) out << " (" << count << " positions)";
            }
        }
        return out.str();
    }
};
struct Starts {
    std::vector<Start> items;
    // A confirmed TOC omission is a recording defect. Neither a later Q
    // observation nor merging reports can make that track selectable.
    std::vector<int> missing;
    bool IsMissing(int track) const {
        return std::find(missing.begin(), missing.end(), track) != missing.end();
    }
    void MarkMissing(int track) {
        if (track < 1 || track > 99 || IsMissing(track)) return;
        missing.push_back(track);
        std::erase_if(items, [track](const Start& item) { return item.track == track; });
    }
    void Add(Start item) {
        if (item.track < 1 || item.track > 99 || IsMissing(item.track)) return;
        if (item.last < 0) item.last = item.first;
        for (auto& old : items) {
            if (old.track != item.track || old.cause != item.cause) continue;
            if (old.shift && item.shift && old.shift != item.shift) old.variable = true;
            if (!old.shift) old.shift = item.shift;
            old.variable |= item.variable;
            // A panel can include both today's finding and the very same
            // group carried forward from a previous batch step.
            if (old.first==item.first && old.last==item.last && old.count==item.count) return;
            const auto first = (std::min)(old.first, item.first);
            const auto last = (std::max)(old.last, item.last);
            if (!old.count || !item.count) old.count = 0;
            else if (item.first > old.last || item.last < old.first) old.count += item.count;
            else if (old.count == old.last-old.first+1 && item.count == item.last-item.first+1)
                old.count = static_cast<unsigned>(last-first+1);
            else old.count = 0; // Sparse overlapping groups cannot be counted from endpoints alone.
            old.first = first;
            old.last = last;
            return;
        }
        auto pos = std::lower_bound(items.begin(), items.end(), item, [](const Start& a, const Start& b) {
            return a.priority == b.priority ? a.track < b.track : a.priority < b.priority;
        });
        items.insert(pos, std::move(item));
    }
    void Merge(const Starts& other) {
        for (int track : other.missing) MarkMissing(track);
        for (const auto& i : other.items) Add(i);
    }
    std::vector<int> Tracks() const {
        std::vector<int> result;
        for (const auto& i : items)
            if (std::find(result.begin(), result.end(), i.track) == result.end()) result.push_back(i.track);
        return result;
    }
    void PrintMissing(std::ostream& out, const char* prefix = "") const {
        for (int track : missing)
            out << prefix << "Recording defect - Track " << track << " is missing from the recorded TOC.\n";
    }
    void Print(std::ostream& out, const char* prefix = "") const {
        for (const auto& i : items) out << prefix << i.Describe() << '\n';
    }
};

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
    // A recording can fail audio verification while a Q retry succeeds.
    // Only an independently established layout discrepancy confirms bad timing.
    bool confirmedTimingDifference = false;

    bool audioConflict = false, matchedSource = false, controlDifference = false;
    Starts starts;
    std::string detail;
    bool sampled = false, incompleteQ = false, recordable = false;

    Recommendation For(Evidence kind) const {
        auto tagged = *this;
        tagged.evidence = kind;
        return tagged;
    }

    void Consider(Recommendation other) {
        // When a C2 trend and a repeated audio fault have the same
        // urgency, lead with the direct audio evidence. Keep both details.
        if (other.action > action || (other.action == action && other.action == Action::Replace &&
            other.evidence == Evidence::AudioRead && evidence == Evidence::General))
            std::swap(*this, other);
        confirmedTimingDifference |= other.confirmedTimingDifference;
        timingWarning |= other.timingWarning || other.evidence == Evidence::BurnLayout ||
            other.evidence == Evidence::Subchannel;
        audioConflict |= other.audioConflict;
        consistentAudio = !audioConflict && (consistentAudio || other.consistentAudio);
        matchedSource = !audioConflict && (matchedSource || other.matchedSource);
        controlDifference |= other.controlDifference;
        sampled |= other.sampled;
        incompleteQ |= other.incompleteQ;
        recordable |= other.recordable;
        starts.Merge(other.starts);
        if (!other.detail.empty() && other.detail != detail)
            detail += (detail.empty() ? "" : " ") + other.detail;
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
    bool rescan, batch;
    friend struct Recommendation;
public:
    explicit ConsoleSummary(bool isRescan = false, bool inBatch = false) : rescan(isRescan), batch(inBatch) { current = this; }
    ~ConsoleSummary() { current = previous; }
    ConsoleSummary(const ConsoleSummary&) = delete;
    ConsoleSummary& operator=(const ConsoleSummary&) = delete;

    static bool InBatch() { return current && current->batch; }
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
    bool Finish(bool completed, bool cancelled, std::optional<Recommendation> pregap = {}, bool listen = false) const {
        if (cancelled || (!scan && !pregap)) return false;
        Recommendation result = scan ? *scan : *pregap;
        if (scan && pregap) result.Consider(*pregap);
        // Only Rescan can present a clean pregap probe as the main result.
        if (result.action == Action::None && !listen && (!completed || (!scan && !rescan))) return false;

        std::ostringstream block;
        block << "\n=== Disc recommendation ===\n";
        // The player panel immediately below lists all affected starts once.
        listen |= !result.starts.items.empty();
        result.starts = {};
        if (result.action != Action::None) result.Print(block);
        else if (listen) {
            block << "Test the flagged starts on a regular CD player.\n";
            if (!result.detail.empty()) block << result.detail << '\n';
        }
        else if (!result.detail.empty()) block << result.detail << "\n";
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
    if (action != Action::None) out << prefix << (action == Action::Replace ? "Replacement disc recommended" :
        "Further testing recommended") << '\n'
        << prefix << reason << '\n' << prefix << next << '\n';
    if (!detail.empty()) out << prefix << detail << '\n';
    if (consistentAudio) out << prefix << (sampled ? "Audio consistent in sampled reads." :
        "Audio consistent in tested reads.") << '\n';
    if (matchedSource) out << prefix << "Audio matched the write source.\n";
    if (controlDifference) out << prefix << "Check track control flags, including pre-emphasis.\n";
    starts.PrintMissing(out, prefix);
    if (!starts.items.empty()) {
        out << prefix << "Test these starts on a regular CD player, including recovered starts.\n";
        starts.Print(out, prefix);
    }
}

inline Recommendation Test(const char* reason,
    const char* next = "Run Full Multi-Pass Verification (12, option 3), preferably on another drive.") {
    return {Action::Test, reason, next};
}

inline Recommendation Replace(const char* reason,
    const char* next = "Make a secure backup now. Verify the audio before writing a new disc.") {
    return {Action::Replace, reason, next};
}

inline const Recommendation Clean{.clean = true};
inline const auto CheckMeasurement = Test("The drive could not establish a reliable quality measurement.",
    "Repeat the scan on a compatible drive or run Full Multi-Pass Verification (12).");
inline const auto CheckQuality = Test("The scan reported elevated error levels.",
    "Make a secure backup and verify the audio independently with Full Multi-Pass Verification (12).");
inline const auto CheckLayout = Test("The original table of contents could not establish reliable track timing.",
    "Verify the recovered track boundaries on another drive before copying the disc.").For(Evidence::RecoveredLayout);
inline const auto Uncorrectable = Replace("The drive reported uncorrectable errors.").For(Evidence::AudioRead);
inline const auto ReadFailures = Replace("Audio reads failed repeatedly.").For(Evidence::AudioRead);
inline const auto AudioDisagreement = [] {
    auto finding=Replace("Independent reads repeatedly returned different audio.").For(Evidence::AudioRead);
    finding.audioConflict=true;
    return finding;
}();
inline const auto RepeatedC2 = Replace("C2 activity recurred in the same area on independent reads.");
inline const auto CheckAudio = Test("Audio reads failed or disagreed. Check whether the problem repeats.").For(Evidence::AudioRead);
inline const auto CheckRetries = Test("The drive recovered or retried reads.",
    "Repeat those reads and verify the audio independently.");
inline const auto CheckC2 = Test("C2 activity needs independent confirmation.");
inline const auto CheckQ = Test("Subchannel timing or integrity needs confirmation.",
    "Check track seeking and repeat the subchannel scan (17) on another drive.").For(Evidence::Subchannel);
inline const auto CheckReference = Test("Audio checksums differ from the AccurateRip reference.",
    "Check the pressing and drive offset, then verify the audio independently.").For(Evidence::Reference);
inline const auto BurnMismatch = Replace("Recorded audio or track layout differs from the write source.",
    "Verify the source image and settings before recording a replacement.");
inline const auto CheckBurn = Test("The recorded copy needs further verification.",
    "Check the source and repeat readback on another drive before burning again.");

struct PregapFindings {
    bool audioErrors, unresolved, unverified, subchannelWarning, tocOnly;
};

inline Recommendation Pregap(PregapFindings findings) {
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
