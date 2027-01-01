#pragma once
#include "CDStructures.h"
#include <algorithm>
#include <sstream>

// Estimate the risk of selecting tracks on a standalone player. This does
// not grade the disc, access a transport or authorize a copy or write.
namespace PlayerCompatibility {
using DiscAdvice::Action;
using DiscAdvice::Evidence;
using DiscAdvice::Recommendation;

enum class Risk { NotAssessed, Low, Moderate, High };
enum class Copy { Hold, Mixed, Backup, Playback, Readback, OriginalImage, PreserveRW };

struct Layout {
    int audio = 0, assessed = 0, repaired = 0, unverified = 0;
    bool mixed = false, firstSession = false, emphasis = false;
    bool tocOnly = false, recovered = false, reconstructed = false, qConfirmed = false;
    bool conflicting = false, unknown = false, mismatch = false, suspectQ = false;
    bool recoveredLayout = false, probeFailed = false;
    bool priorReadRisk = false, priorBurnMismatch = false;
    std::vector<int> checkTracks;

    bool Unresolved() const { return conflicting || unknown || recoveredLayout; }
    bool CheckTiming() const { return Unresolved() || tocOnly || unverified || assessed != audio; }
    int SensitiveTracks() const { return repaired + unverified; }

    const char* Summary() const {
        if (recoveredLayout) return "RECOVERED LAYOUT - VERIFY TRACK STARTS";
        if (conflicting) return "CONFLICTING";
        if (unknown) return "UNKNOWN";
        if (unverified) return "UNVERIFIED";
        if (tocOnly) return "TOC ONLY";
        if (repaired) return "CRC-RECOVERED";
        if (mismatch) return "TOC/Q MISMATCH";
        if (suspectQ) return "Q WARNINGS";
        if (reconstructed) return "RECONSTRUCTED";
        if (recovered) return "RECOVERED";
        if (qConfirmed) return "Q-CONFIRMED";
        if (!audio || !assessed) return "NOT ASSESSED";
        return assessed == audio ? "VERIFIED" : "PARTIAL";
    }
};

// Keep a small snapshot: some operations clear DiscInfo or load another disc.
// Use the same session that Copy Disc selects. Never parse translated log text.
inline Layout Inspect(const DiscInfo& disc) {
    Layout layout;
    if (disc.mediaIdentity) {
        layout.priorReadRisk = disc.confirmedReadRisk;
        layout.priorBurnMismatch = disc.confirmedBurnLayoutMismatch;
    }
    std::vector<int> unresolvedTracks;
    layout.firstSession = disc.sessionCount > 1;
    const int session = layout.firstSession ? 1 : disc.selectedSession;
    if (disc.pregapAdvice) {
        layout.recoveredLayout = disc.pregapAdvice->evidence == Evidence::RecoveredLayout;
        layout.probeFailed = disc.pregapAdvice->evidence == Evidence::AudioRead;
    }
    for (const auto& track : disc.tracks) {
        if (session && track.session != session) continue;
        if (!track.isAudio) { layout.mixed = true; continue; }
        ++layout.audio;
        layout.emphasis |= track.hasPreemphasis;
        bool check = true;
        bool unresolved = track.pregapUnresolved;
        switch (track.pregapStatus) {
        case PregapStatus::Verified:
        case PregapStatus::NoGap: check = false; break;
        case PregapStatus::TocOnly: layout.tocOnly = true; break;
        case PregapStatus::QConfirmed: layout.qConfirmed = true; break;
        case PregapStatus::Recovered: layout.recovered = true; break;
        case PregapStatus::Reconstructed: layout.reconstructed = true; break;
        case PregapStatus::CrcRecovered: ++layout.repaired; break;
        case PregapStatus::Unverified: ++layout.unverified; break;
        case PregapStatus::Conflicting:
        case PregapStatus::Overlap: layout.conflicting = unresolved = true; break;
        case PregapStatus::Unknown: layout.unknown = unresolved = true; break;
        case PregapStatus::NotScanned: check = track.pregapUnresolved; break;
        }
        if (track.pregapStatus != PregapStatus::NotScanned) ++layout.assessed;
        if (track.pregapUnresolved) { layout.unknown = true; check = true; }
        if (disc.subchannelWarnings) {
            const auto& warnings = *disc.subchannelWarnings;
            const auto contains = [&](const std::vector<int>& tracks) {
                return std::find(tracks.begin(), tracks.end(), track.trackNumber) != tracks.end();
            };
            if (contains(warnings.tocQMismatch)) { layout.mismatch = true; check = true; }
            if (contains(warnings.advancedRecovery)) { layout.suspectQ = true; check = true; }
            if (contains(warnings.conflictingPregaps)) layout.conflicting = unresolved = true;
        }
        if (unresolved) unresolvedTracks.push_back(track.trackNumber);
        else if (check) layout.checkTracks.push_back(track.trackNumber);
    }
    layout.checkTracks.insert(layout.checkTracks.begin(), unresolvedTracks.begin(), unresolvedTracks.end());
    return layout;
}

struct Assessment {
    const char* audio = "NOT VERIFIED";
    Risk risk = Risk::NotAssessed;
    Copy copy = Copy::Backup;
    bool replace = false, testAudio = false, testTiming = false;
};

inline Assessment Assess(const Layout& layout, int operation, bool completed,
                         const std::optional<Recommendation>& scan) {
    Assessment a;
    const auto finding = scan.value_or(Recommendation{});
    const bool clean = completed && finding.clean;
    const bool readback = operation == 3 || operation == 4 || operation == 33;
    const bool subchannelOnly = operation == 15 || operation == 16;
    const bool burnMismatch = layout.priorBurnMismatch || finding.evidence == Evidence::BurnLayout;
    const bool rwOnly = finding.evidence == Evidence::RWOnly;
    const bool qWarning = finding.evidence == Evidence::Subchannel || finding.timingWarning;
    a.replace = finding.action == Action::Replace || layout.priorReadRisk || burnMismatch;
    a.testAudio = layout.probeFailed || (scan && !clean && !subchannelOnly &&
        (finding.evidence != Evidence::Subchannel || (operation == 10 && !finding.consistentAudio)));
    a.testTiming = burnMismatch || qWarning || (subchannelOnly && scan && !clean && !rwOnly);
    if (readback) a.audio = clean ? "MATCHED WRITE SOURCE" : "CHECK READBACK";
    else if (operation == 34 && clean) a.audio = "VERIFIED (AccurateRip)";
    else if (finding.evidence == Evidence::Reference) a.audio = "REFERENCE MISMATCH";
    else if (finding.evidence == Evidence::AudioRead) a.audio = "READ ERRORS OR DISAGREEMENT";
    else if (layout.probeFailed) a.audio = "PREGAP READ ERRORS";
    else if (operation == 10 && completed && (clean || finding.consistentAudio))
        a.audio = "CONSISTENT IN TESTED READS";
    else if (!scan && layout.priorReadRisk) a.audio = "EARLIER READ WARNINGS";
    else if (a.testAudio) a.audio = "NEEDS VERIFICATION";
    else if (!scan || subchannelOnly) a.audio = "NOT TESTED BY THIS CHECK";

    if (layout.Unresolved() || layout.SensitiveTracks() >= 2 || burnMismatch)
        a.risk = Risk::High;
    else if (!layout.checkTracks.empty() || a.testTiming)
        a.risk = Risk::Moderate;
    else if (layout.audio && layout.assessed == layout.audio)
        a.risk = Risk::Low;

    if (readback) a.copy = Copy::Readback;
    else if (burnMismatch) a.copy = Copy::OriginalImage;
    else if (layout.mixed) a.copy = Copy::Mixed;
    else if (!layout.audio || layout.CheckTiming()) a.copy = Copy::Hold;
    else if (rwOnly && a.risk == Risk::Low && !a.testAudio && !a.replace) a.copy = Copy::PreserveRW;
    else if (a.risk != Risk::Low || a.testAudio || a.replace) a.copy = Copy::Playback;
    return a;
}

inline void PrintCopy(std::ostream& out, const Layout& layout, const Assessment& a) {
    if (a.copy == Copy::OriginalImage) {
        out << "Do not copy this recording. Its track timing differs from the reference SUB.\n"
            << "Confirm the original BIN/CUE/SUB belong together and verify the source audio and timing.\n"
            << "If verified, use Write disc (3) > original CUE > 1. Playback compatibility\n"
            << "  Post-burn verification 2 - Comprehensive\n";
        return;
    }
    if (a.copy == Copy::PreserveRW) {
        out << "R-W content differs. No timing repair is indicated by this comparison.\n"
            << "Check any CD+G graphics against the original SUB. To preserve them, use the original image\n"
            << "or copy the original disc with Subchannel Data 1 and Pre-gap Extraction 1.\n";
        return;
    }
    if (a.copy == Copy::Readback) {
        if (a.replace || a.testAudio)
            out << "Check the original image before another burn. With a validated SUB,\n"
                << "use Write disc (3) > 1. Playback compatibility > 2. Comprehensive.\n";
        else out << "Play through the transitions and try direct track selection on the recorded disc.\n";
        return;
    }
    if (a.copy == Copy::Mixed) {
        out << "Mixed audio/data disc. Preserve the original and data separately.\n"
            << "Use Rip tracks (2) for audio. Write disc (3) cannot preserve the data tracks.\n";
        return;
    }
    if (!layout.audio) {
        out << "Rescan disc (27) before choosing copy and write settings.\n";
        return;
    }
    if (layout.firstSession) out << "Copy covers audio session 1 only. Preserve any data session separately.\n";
    const bool playback = a.copy == Copy::Playback;
    out << (a.copy == Copy::Backup ? "Optional backup" : playback ? "Listening copy" : "Backup only")
        << "  |  Copy disc (1) > Subchannel Data 1 (BIN/CUE/SUB)\n"
        << "  Pre-gap Extraction " << (playback ? "4 - Prepare scanned pre-gaps for writing" : "1 - Include pre-gaps in image")
        << "\n  Error Handling 1 - Abort on error  |  Rip Mode "
        << (a.testAudio || a.replace ? "4 - Secure - Paranoid" : "3 - Secure - Standard") << "\n";
    if (a.copy == Copy::Hold) {
        out << "Wait to write. Rescan (27) on another drive and confirm the timing first.\n"
            << "Once verified, use Write disc (3) > 1. Playback compatibility with a validated SUB.\n";
        return;
    }
    if (playback)
        out << "  Generates fresh P/Q. Use Pre-gap Extraction 1 separately to preserve CD+G and extra indexes.\n";
    if (a.testAudio || a.replace)
        out << "Verify the extracted audio before burning. If reads fail, try Recovery rip (6).\n";
    out << "Write disc (3) > " << (playback ? "_Playback.cue" : "saved CUE")
        << " > 1. Playback compatibility\n"
        << "  Post-burn verification " << (playback ? "2 - Comprehensive" : "1 - Standard") << "\n";
    if (layout.emphasis)
        out << "Pre-emphasis detected. Use a Raw P-W recorder and decline SAO to keep PRE flags.\n";
}

inline void PrintTracks(std::ostream& out, const std::vector<int>& tracks) {
    for (size_t i = 0; i < tracks.size(); ++i) {
        if (i == 0) out << "Tracks to test        ";
        else if (i % 10 == 0) out << ",\n                      ";
        else out << ", ";
        out << tracks[i];
    }
    if (!tracks.empty()) out << '\n';
}

inline void Print(const Layout& layout, int operation, bool completed,
                  const std::optional<Recommendation>& scan) {
    const auto a = Assess(layout, operation, completed, scan);
    std::ostringstream out;
    out << "\n=== Standalone CD Player Compatibility Assessment ===\n"
        << "Audiolab 9000CDT  |  Estimate from disc readings\n"
        << "Audio integrity       " << a.audio << '\n'
        << "Pregap integrity      " << layout.Summary() << '\n'
        << "Track seeking risk    " << (a.risk == Risk::High ? "HIGH" : a.risk == Risk::Moderate ? "MODERATE" :
            a.risk == Risk::Low ? "LOW" : "NOT ASSESSED") << '\n';
    PrintTracks(out, layout.checkTracks);
    if (layout.priorReadRisk)
        out << "[WARN] An earlier scan of this disc reported serious read problems.\n";
    if (a.copy == Copy::OriginalImage)
        out << "[WARN] Use the verified original image for a replacement.\n";
    else if (a.replace)
        out << "[WARN] Playback copy recommended once the source audio and timing are verified.\n";
    else if (layout.Unresolved())
        out << "[WARN] Confirm the unresolved track boundaries before deciding to replace the disc.\n";
    else if (layout.SensitiveTracks() >= 2)
        out << "[WARN] " << layout.SensitiveTracks() << " repaired or unverified boundaries. Consider a verified listening copy.\n";
    else if (layout.SensitiveTracks())
        out << "Consider a listening copy if a track repeatedly starts late or skips.\n";
    else if (a.testAudio)
        out << "Verify the audio before deciding whether to replace the disc.\n";
    else if (a.risk == Risk::Moderate)
        out << "Test track starts before deciding whether to make a listening copy.\n";
    else if (a.risk == Risk::Low)
        out << "Keep the original if it plays and seeks reliably.\n";
    if (a.risk == Risk::High || a.risk == Risk::Moderate)
        out << "Read-ahead may help with read errors. Test direct selection and continuous playback.\n";
    PrintCopy(out, layout, a);
    std::cout << out.view() << std::flush;
}
} // namespace PlayerCompatibility
