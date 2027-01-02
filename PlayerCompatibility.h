#pragma once
#include "CDStructures.h"
#include <algorithm>
#include <map>
#include <sstream>

// Estimate the risk of selecting tracks on a standalone player. This does
// not grade the disc, access a transport or authorize a copy or write.
namespace PlayerCompatibility {
using DiscAdvice::Action;
using DiscAdvice::Evidence;
using DiscAdvice::Recommendation;

enum class Risk { NotAssessed, Low, Moderate, High };
enum class Copy { Hold, Mixed, Backup, Playback, Readback, OriginalImage, PreserveRW, Reference };

// Only tracks present in the selected audio session or in an actual
// readback observation belong on the strip. Never fill in skipped numbers.
struct TrackMark {
    std::optional<DWORD> gap;
    bool advanced = false;
    bool test = false;
    bool fromStop = false;
};
using TrackMap = std::map<int, TrackMark>;

struct Layout {
    int audio = 0, assessed = 0, repaired = 0, unverified = 0;
    bool mixed = false, firstSession = false, emphasis = false;
    bool tocOnly = false, recovered = false, reconstructed = false, qConfirmed = false;
    bool conflicting = false, unknown = false, mismatch = false, suspectQ = false;
    bool recoveredLayout = false, probeFailed = false;
    bool priorReadRisk = false, priorBurnMismatch = false, advanced = false;
    DiscAdvice::Starts starts;
    std::vector<int> checkTracks;
    TrackMap audioTracks;

    bool FromStop(int n, const DiscAdvice::Starts& findings) const {
        return n==1 || findings.IsMissing(n-1) || (!audioTracks.empty() && !audioTracks.contains(n-1));
    }

    TrackMap ListeningMap(const std::vector<int>& tracks, const DiscAdvice::Starts& findings = {}) const {
        if (tracks.empty()) return {};
        auto map=audioTracks;
        for (int n : findings.missing) map.erase(n);
        // A post-burn report can supply only the affected track numbers.
        for (int n : tracks) {
            if (n<1 || n>99 || findings.IsMissing(n)) continue;
            map[n].test=true;
            map[n].fromStop=FromStop(n,findings);
        }
        return map;
    }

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
        if (assessed!=audio) return "PARTIAL";
        return advanced ? "VERIFIED AFTER ADVANCED RECOVERY" : "VERIFIED";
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
    using DiscAdvice::Priority;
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
        const auto& probe = track.probeHistory;
        const auto edge = track.qIndexes ? track.qIndexes->index00LBA : track.pregapLBA;
        const auto start = track.qIndexes ? track.qIndexes->index01LBA : track.startLBA;
        const bool advanced = probe.advanced && !probe.metadataExplained;
        layout.advanced |= advanced;
        const bool corrected = probe.initialEdge && *probe.initialEdge != edge;
        bool check = true, mismatch = false, suspect = false;
        bool unresolved = track.pregapUnresolved || probe.focusedConflict;
        layout.conflicting |= probe.focusedConflict;
        switch (track.pregapStatus) {
        case PregapStatus::Verified:
        case PregapStatus::NoGap: check = advanced || corrected; break;
        case PregapStatus::TocOnly: layout.tocOnly = true; break;
        case PregapStatus::QConfirmed: layout.qConfirmed = true; break;
        case PregapStatus::Recovered: layout.recovered |= !probe.metadataExplained; check = !probe.metadataExplained; break;
        case PregapStatus::Reconstructed:
            layout.reconstructed = true;
            check = !probe.metadataExplained || corrected;
            break;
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
            if (contains(warnings.tocQMismatch)) { layout.mismatch = mismatch = check = true; }
            if (contains(warnings.advancedRecovery)) { layout.suspectQ = suspect = check = true; }
            if (contains(warnings.conflictingPregaps)) layout.conflicting = unresolved = true;
        }
        if (unresolved || check) {
            std::ostringstream reason;
            auto priority = Priority::Recovered;
            if (advanced) reason << "initial scan inconclusive, advanced recovery: ";
            if (corrected) reason << "initial INDEX 00 estimate LBA " << *probe.initialEdge << ", corrected: ";
            if (unresolved || track.pregapStatus == PregapStatus::Unverified ||
                track.pregapStatus == PregapStatus::TocOnly) {
                priority = Priority::Unresolved;
                reason << (track.pregapStatus == PregapStatus::TocOnly ? "TOC only" :
                    unresolved ? "unknown or conflicting boundary" : "unverified estimate")
                    << ", TOC INDEX 01 LBA " << track.startLBA;
            } else {
                if (track.pregapStatus == PregapStatus::Reconstructed || track.pregapStatus == PregapStatus::CrcRecovered) {
                    priority = Priority::Reconstructed;
                    reason << (track.pregapStatus == PregapStatus::CrcRecovered ? "CRC repair" : "reconstructed from Q timing");
                } else if (probe.pSupported) reason << "Q confirmed with P support";
                else if (advanced) reason << "Q confirmed without independent P support";
                else reason << "Q timing";
                if (track.qIndexes && start == edge) reason << ", confirmed zero pregap";
                else if (track.qIndexes || edge < start) reason << ", INDEX 00 LBA " << edge;
                reason << ", INDEX 01 LBA " << start;
            }
            if (mismatch) reason << ", TOC differs (LBA " << track.startLBA << ")";
            if (suspect) reason << ", Q warnings remain";
            if (probe.focusedConflict) reason << ", focused rereads conflict";
            layout.starts.Add({track.trackNumber, priority, reason.str()});
        }
        if (track.trackNumber>=1 && track.trackNumber<=99) {
            auto& mark=layout.audioTracks[track.trackNumber];
            mark.advanced=advanced;
            // Track 1 has its own Q verification path. It retains the
            // confirmed interval in pregapLBA/index01LBA without qIndexes.
            const auto status=track.pregapStatus;
            const bool firstConfirmed=track.trackNumber==1 && track.index01LBA==track.startLBA &&
                (status==PregapStatus::Verified || status==PregapStatus::QConfirmed ||
                 status==PregapStatus::Reconstructed || status==PregapStatus::CrcRecovered ||
                 status==PregapStatus::NoGap);
            if ((track.qIndexes || firstConfirmed) && start>=edge && !unresolved &&
                status!=PregapStatus::Unverified && status!=PregapStatus::TocOnly)
                mark.gap=start-edge;
        }
        if (disc.mediaIdentity)
            for (const auto& earlier : disc.earlierStarts.items)
                if (earlier.track == track.trackNumber) layout.starts.Add(earlier);
    }
    layout.checkTracks = layout.starts.Tracks();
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
    a.testAudio = layout.probeFailed || (scan && finding.action != Action::None && !clean && !subchannelOnly &&
        (finding.evidence != Evidence::Subchannel || (operation == 10 && !finding.consistentAudio)));
    const bool observedTiming = burnMismatch || qWarning || !finding.starts.items.empty();
    a.testTiming = observedTiming || finding.incompleteQ;
    if (finding.consistentAudio || finding.matchedSource || finding.evidence == Evidence::Control ||
        finding.evidence == Evidence::ReferenceFile || rwOnly) a.testAudio = layout.probeFailed;
    if (finding.audioConflict) a.audio = "READ ERRORS OR DISAGREEMENT";
    else if (readback) a.audio = (clean || finding.matchedSource) ? "MATCHED WRITE SOURCE" : "CHECK READBACK";
    else if (operation == 34 && finding.evidence==Evidence::Coverage) a.audio = "REFERENCE UNAVAILABLE";
    else if (operation == 34 && clean) a.audio = "VERIFIED (AccurateRip)";
    else if (finding.evidence == Evidence::Reference) a.audio = "REFERENCE MISMATCH";
    else if (finding.evidence == Evidence::AudioRead) a.audio = "READ ERRORS OR DISAGREEMENT";
    else if (layout.probeFailed) a.audio = "PREGAP READ ERRORS";
    else if (operation == 10 && completed && (clean || finding.consistentAudio))
        a.audio = finding.sampled ? "CONSISTENT IN SAMPLED READS" : "CONSISTENT IN TESTED READS";
    else if (!scan && layout.priorReadRisk) a.audio = "EARLIER READ WARNINGS";
    else if (a.testAudio) a.audio = "NEEDS VERIFICATION";
    else if (!scan || subchannelOnly) a.audio = "NOT TESTED BY THIS CHECK";

    if (layout.Unresolved() || layout.SensitiveTracks() >= 2 || burnMismatch ||
        (readback && finding.confirmedTimingDifference))
        a.risk = Risk::High;
    else if (!layout.checkTracks.empty() || observedTiming)
        a.risk = Risk::Moderate;
    else if (layout.audio && layout.assessed == layout.audio)
        a.risk = Risk::Low;

    if (readback) a.copy = Copy::Readback;
    else if (burnMismatch) a.copy = Copy::OriginalImage;
    else if (layout.mixed) a.copy = Copy::Mixed;
    else if (!layout.audio || layout.CheckTiming() ||
        std::any_of(finding.starts.items.begin(),finding.starts.items.end(),[](const auto& start) {
            return start.priority==DiscAdvice::Priority::Unresolved;
        }) || std::any_of(layout.starts.items.begin(),layout.starts.items.end(),[](const auto& start) {
            return start.priority==DiscAdvice::Priority::Unresolved;
        })) a.copy = Copy::Hold;
    else if (finding.evidence == Evidence::ReferenceFile && a.risk == Risk::Low && !a.replace)
        a.copy = Copy::Reference;
    else if (rwOnly && a.risk == Risk::Low && !a.testAudio && !a.replace) a.copy = Copy::PreserveRW;
    else if (a.risk != Risk::Low) a.copy = Copy::Playback;
    return a;
}

inline void PrintCopy(std::ostream& out, const Layout& layout, const Assessment& a) {
    if (a.copy == Copy::Reference) {
        out << "Validate the original BIN/CUE/SUB set and rerun menu 18. A damaged reference cannot establish a recording fault.\n";
        return;
    }
    if (a.copy == Copy::OriginalImage) {
        out << "Do not copy this recording. Its track timing differs from the reference SUB.\n"
            << "Confirm the original BIN/CUE/SUB belong together and verify the source audio and timing.\n"
            << "If verified, use Write disc (3) > original CUE > 1. Playback compatibility\n"
            << "  Post-burn verification 2 - Comprehensive\n";
        return;
    }
    if (a.copy == Copy::PreserveRW) {
        out << "Check R-W content. No timing repair is indicated by this comparison.\n"
            << "Check any CD+G graphics against the original SUB. To preserve them, use the original image\n"
            << "or copy the original disc with Subchannel Data 1 and Pre-gap Extraction 1.\n";
        return;
    }
    if (a.copy == Copy::Readback) {
        if (a.replace || a.testAudio || a.testTiming)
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
    if (playback)
        out << "Only if direct starts repeatedly fail: confirm the timing on another drive and verify audio first.\n";
    out << (a.copy == Copy::Backup ? (a.testAudio || a.replace ? "Secure backup" : "Optional backup") :
            playback ? "Listening copy" : "Backup only")
        << "  |  Copy disc (1) > Subchannel Data 1 (BIN/CUE/SUB)\n"
        << "  Pre-gap Extraction " << (playback ? "4 - Prepare scanned pre-gaps for writing" : "1 - Include pre-gaps in image")
        << "\n  Error Handling 1 - Abort on error  |  Rip Mode "
        << (a.testAudio || a.replace ? "4 - Secure - Paranoid" : "3 - Secure - Standard") << "\n";
    if (a.copy == Copy::Hold) {
        if (layout.emphasis) out << "Keep PRE flags with a compatible Raw P-W writer.\n";
        out << "Wait to write. Rescan (27) on another drive and confirm the timing first.\n"
            << "Once verified, use Write disc (3) > 1. Playback compatibility with a validated SUB.\n";
        return;
    }
    if (playback)
        out << "  Generates fresh P/Q. Use Pre-gap Extraction 1 separately to preserve CD+G and extra indexes.\n";
    if (a.testAudio || a.replace)
        out << "Verify the extracted audio before burning. If reads fail, try Recovery rip (6).\n";
    if (!playback && (a.testAudio || a.replace))
        out << "Use the verified backup for recovery. Timing regeneration cannot repair missing audio.\n";
    else out << "Write disc (3) > " << (playback ? "_Playback.cue" : "saved CUE")
        << " > 1. Playback compatibility\n"
        << "  Post-burn verification " << (playback ? "2 - Comprehensive" : "1 - Standard") << "\n";
    if (playback) out << "Retest the same starts on the same stereo. Keep the original until both checks pass.\n";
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

inline std::string Report(const Layout& layout, int operation, bool completed,
                  const std::optional<Recommendation>& scan, size_t* afterTracks = nullptr) {
    const auto a = Assess(layout, operation, completed, scan);
    std::ostringstream out;
    out << "\n=== Standalone CD Player Compatibility Assessment ===\n"
        << "Standalone CD player  |  Estimate from disc readings  |  Stereo playback untested\n"
        << "Audio integrity       " << a.audio << '\n'
        << "Pregap integrity      " << layout.Summary() << '\n'
        << "Track seeking risk    " << (a.risk == Risk::High ? "HIGH" : a.risk == Risk::Moderate ? "MODERATE" :
            a.risk == Risk::Low ? "LOW" : "NOT ASSESSED") << '\n';
    auto starts = layout.starts;
    if (scan) starts.Merge(scan->starts);
    const auto tracks = starts.Tracks();
    starts.PrintMissing(out);
    PrintTracks(out, tracks);
    if (afterTracks) *afterTracks=out.view().size();
    starts.Print(out, "  ");
    if (!tracks.empty()) {
        out << "OptiScan recovery does not repair the physical CD. Test these starts on a regular CD player.\n";
        size_t stopped=0;
        for (int n : tracks) {
            if (!layout.FromStop(n,starts)) continue;
            ++stopped;
            out << "Start Track " << n << " from stop.\n";
        }
        if (stopped<tracks.size())
            out << (stopped ? "For the other listed tracks, play" : "Play")
                << " through from the preceding audio track.\n";
        out << "Then select each listed track directly from another track.\n"
            << "Repeat clipped or late starts. Listen for missing notes, pauses, skips or dropouts.\n"
            << "If both modes skip, verify audio first. New timing cannot restore missing audio.\n";
        if (!a.replace && !layout.Unresolved() && a.copy!=Copy::Hold)
            out << "If both work, keep listening to this disc.\n";
    }
    if ((!scan || operation == 15 || operation == 16 || (operation == 34 && !scan->clean)) && layout.audio)
        out << "Check audio against AccurateRip (34) if available, or run Full Multi-Pass (12, option 3).\n";
    if (scan && scan->incompleteQ)
        out << "Incomplete Q coverage. Repeat the subchannel scan (17) before drawing timing conclusions.\n";
    if (layout.priorReadRisk)
        out << "[WARN] An earlier scan of this disc reported serious read problems.\n";
    if (a.copy == Copy::OriginalImage)
        out << "[WARN] Use the verified original image for a replacement.\n";
    else if (a.copy==Copy::Readback && a.replace)
        out << "[WARN] Recheck the write source before replacing the recorded disc.\n";
    else if (a.replace)
        out << "[WARN] Secure a backup now. Verify audio and timing before considering a replacement.\n";
    else if (layout.Unresolved())
        out << "[WARN] Confirm the unresolved track boundaries before deciding to replace the disc.\n";
    else if (layout.SensitiveTracks() >= 2)
        out << "[WARN] " << layout.SensitiveTracks() << " repaired or unverified boundaries. Test the affected starts first.\n";
    else if (layout.SensitiveTracks())
        out << "Consider a listening copy if a track repeatedly starts late or skips.\n";
    else if (a.testAudio)
        out << "Verify the audio before deciding whether to replace the disc.\n";
    else if (a.risk == Risk::Moderate)
        out << "Test track starts before deciding whether to make a listening copy.\n";
    else if (a.risk == Risk::Low && a.copy!=Copy::Readback && a.copy!=Copy::Reference)
        out << "Keep the original if it plays and seeks reliably.\n";
    if (tracks.empty() && starts.missing.empty() && (a.risk == Risk::High || a.risk == Risk::Moderate))
        out << "Test direct selection and continuous playback on a regular CD player.\n";
    PrintCopy(out, layout, a);
    return out.str();
}
inline void Print(const Layout& layout, int operation, bool completed,
                  const std::optional<Recommendation>& scan) {
    std::cout << Report(layout, operation, completed, scan) << std::flush;
}
} // namespace PlayerCompatibility
