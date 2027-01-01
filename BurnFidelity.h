#pragma once
#include "PregapCrc.h"
#include "CDStructures.h"
#include "CopyQRecovery.h"
#include "Recording.h"
#include <functional>
#include <string>
#include <vector>

namespace BurnFidelity {
using Q = PregapCrc::Packet;
using PW = std::array<BYTE, SUBCHANNEL_SIZE>;
constexpr DWORD LeadIn = 5 * 60 * 75; // IMAPI WriteMedia starts at 95:00:00
constexpr DWORD Program = LeadIn + 150;
constexpr DWORD LeadOut = 90 * 75;
constexpr DWORD Stride = AUDIO_SECTOR_SIZE + SUBCHANNEL_SIZE;
constexpr int QWindowRadius = 6;
bool PlausibleStart(DWORD at, int elapsed, DWORD toc);
// A flat zero clock is meaningful only at a directly observed displaced
// gap. Callers must also confirm the transition and three elapsed positions.
constexpr bool FrozenCountdown(DWORD edge,DWORD toc,unsigned count,bool allZero,bool directLast) {
    return edge>=toc && count>=2 && allZero && directLast;
}
// For a running INDEX 00 clock, LBA + remaining frames is constant
// throughout the gap. Distant positions can veto but never supply local votes.
struct PregapCountdown {
    std::optional<int64_t> zeroAt;
    bool conflicting = false;
    void Observe(DWORD at, int remaining);
    bool Fits(DWORD at, int remaining, DWORD index01) const;
};
// Both packets have already passed the address and BCD checks.
bool PositionAgrees(const Q& center, const Q& neighbor, int delta);
// Only confirmed endpoints can use two intact votes on one side.
constexpr int RequiredPositionVotes(DWORD at, DWORD first, DWORD last, int direction) {
    if (at == first) return direction > 0 ? 2 : 0;
    if (at == last) return direction < 0 ? 2 : 0;
    return 1;
}
// A one-sided countdown needs independent program clocks. Every known
// position can veto the repair. Only intact captures can confirm it.
struct PregapEdgeClocks {
    const Q& center;
    DWORD edge, start;
    std::optional<DWORD> previousStart;
    bool previousAdjacent = false, directStart = false;
    unsigned elapsed = 0;
    bool Observe(DWORD at, const Q& q, bool intact);

    template<class Visit>
    bool Check(bool leading, DWORD last, Visit visit) {
        if (previousStart) {
            if (*previousStart >= edge) return false;
            for (DWORD step = 1; step <= QWindowRadius && step <= edge - *previousStart; ++step)
                if (!visit(edge - step)) return false;
            if (leading && !previousAdjacent) return false;
        }
        if (!leading && !visit(edge)) return false;
        if (start > last) return false;
        for (DWORD step = 0; step <= QWindowRadius && step <= last - start; ++step)
            if (!visit(start + step)) return false;
        return elapsed >= 2 && (leading || directStart);
    }
};

struct ProgramSpan {
    int number;
    DWORD edge, start, end; // Q INDEX 00, INDEX 01, exclusive program end
    const PregapCountdown* countdown;
};
using ObservePosition = std::function<bool(const Q&, bool intact)>;
using VisitPosition = std::function<bool(DWORD, const ObservePosition&)>;
// One instance per physical track and validation pass. Cache only the
// full clock/index check. Each candidate needs its own intact neighbors.
struct SubindexEvidence {
    bool Agrees(const Q& center, DWORD at, const ProgramSpan& track, const VisitPosition& visit);
private:
    std::optional<bool> consistent;
};
bool ProgramEdgeAgrees(const Q& center, DWORD at, const ProgramSpan& track,
    const ProgramSpan* adjacent, const VisitPosition& visit);

struct Track {
    int number;
    DWORD toc, cueEdge; // absolute LBAs from the single CUE
    std::optional<DWORD> playbackEdge; // validated duration at the TOC start
    bool unconfirmedClock = false;
    DWORD index01, edge; // expected program Q, independent of the TOC
    // Directly observed position packets can start later than an inferred
    // boundary when an ISRC or catalog record occupies the transition.
    DWORD firstPosition = 0, lastPosition = 0;
    BYTE control = 0;
    bool exactEdge = true;
    bool knownStart = true;
    Track(int n, DWORD start, DWORD gap)
        : number(n), toc(start), cueEdge(gap), index01(start), edge(gap) {}
};

struct Image {
    BurnMode mode = BurnMode::Playback;
    DWORD sectors = 0;
    std::vector<Track> tracks;
    std::vector<PW> sub;
    std::vector<BYTE> cdText;
    bool comprehensive = false; // Menu 3 opt-in, never triggers a second write.
    std::string subchannelReview;
    unsigned repaired = 0;
    bool missingAudio = false; // Known unrecovered sectors in a matching source manifest
    bool ready = false; // validated raw stream
    // A user-approved copy of the saved bytes is never a validated source.
    bool CanWriteRaw() const { return mode == BurnMode::RawAsSaved ? approved : ready; }
    bool ConfirmAsSaved(const std::function<bool(const std::string&)>& confirm);
    bool playbackPlanned = false; // also usable when raw metadata placement fails
    bool partial = false; // independently checked boundaries only, never authorizes raw
    std::string reason;
    bool Load(const std::wstring& file, const std::function<bool()>& stopped,
        std::vector<bool> repairedSlots = {}, std::vector<bool> inferredSlots = {},
        std::vector<QTrackIndexes> confirmedGaps = {},
        std::vector<CopyQRecovery::ProgramEdge> programEdges = {}, std::vector<bool> vetoedSlots = {},
        std::vector<PW>* captured = nullptr);
    bool Analyze(const std::function<bool()>& stopped);
    Track Expected(const Track& source, bool rawWritten = true) const;
    std::string Changes() const;
    PW Subcode(DWORD sector) const;
    ULONGLONG Bytes() const { return ULONGLONG(Program + sectors + LeadOut) * Stride; }
private:
    bool loadedAsSaved = false, approved = false;
    std::vector<bool> priorRepairs, priorInferences, priorVetoes;
    std::vector<QTrackIndexes> confirmedPregaps; // manifest boundaries in SUB coordinates
    std::vector<CopyQRecovery::ProgramEdge> priorProgramEdges;
    bool LayoutFits() const;
    bool PrepareAsSaved(const std::function<bool()>& stopped);
    bool ValidateRaw(const std::function<bool()>& stopped);
    void PlanPlayback();
    bool Normalize(const std::function<bool()>& stopped);
    void RecoverReferences(const std::function<bool()>& stopped);
};

Q Extract(const PW& raw);
void Overlay(PW& raw, const Q& q);
bool Valid(const Q& q);
// A nonempty reason means the source failed validation. Recorder capability
// can independently force fallback after a successful source check.
using ConfirmFallback = std::function<bool(const std::string&)>;
bool AllowSAO(const Image& image, bool rawUnavailable, const ConfirmFallback& confirm);
enum class Result { Unavailable, Written, FinalizationUnconfirmed, Failed };

constexpr Result AfterMediaRelease(Result submitted, bool released) {
    if (released) return submitted;
    return submitted == Result::Written ? Result::FinalizationUnconfirmed : Result::Failed;
}
// A disconnected recorder prevents verification or fallback, but it cannot
// change a completed WriteMedia + ReleaseMedia into a failed submission.
constexpr Result AfterRecorderReopen(Result submitted, bool reopened, bool interrupted) {
    if (submitted == Result::Written || submitted == Result::FinalizationUnconfirmed) return submitted;
    return reopened && !interrupted ? submitted : Result::Failed;
}
struct Capability {
    bool recorder = false, media = false, raw96 = false, confirmed = false;
    bool CanPrepare(bool simulation, bool imageReady) const {
        return !simulation && imageReady && recorder && media && raw96 && confirmed;
    }
};
// A failed WriteMedia can leave a partly recorded disc. Never switch modes then.
template<class Write>
Result Submit(bool prepared, bool cancelled, Write write) {
    if (cancelled) return Result::Failed;
    if (!prepared) return Result::Unavailable;
    return write() ? Result::Written : Result::Failed;
}

enum class Match { Same, Different, Unknown };
// An empty lookup means no usable observation. Preserve contrary evidence
// even at addresses where a missing position would otherwise be tolerable.
// One CRC-checked retry is evidence, but cannot establish a position alone.
enum class QEvidence { Position, UnconfirmedPosition, MatchingMetadata, GeneratedMetadata, MetadataMismatch, Conflict };
struct Point {
    int track, index, relative;
    QEvidence evidence = QEvidence::Position;
    BYTE control = 0;
    // Metadata votes must agree on every packet byte, including control and CRC.
    Q packet{};
    static Point Marker(QEvidence kind, const Q& packet = {}) { return {0, 0, -1, kind, 0, packet}; }
    bool IsMetadata() const {
        return evidence == QEvidence::MatchingMetadata || evidence == QEvidence::GeneratedMetadata;
    }
    bool IsPosition() const { return evidence == QEvidence::Position; }
    bool operator==(const Point&) const = default;
};
using Lookup = std::function<std::optional<Point>(DWORD)>;
struct Outcome { Match gap, index; };
Outcome Compare(const Track& track, const Lookup& read, int previousTrack = -1);
Match CheckTiming(const Track& track, DWORD end, const Lookup& read);
Match CheckCapturedTiming(const Image& image, const Track& track, const Lookup& read);
bool SameTOC(const Image& image, const BYTE* data, size_t length, bool rawWritten = true);

// Audio is compared in stereo sample frames. A constant drive offset is
// reported, and the unobservable edge is never counted as a byte match.
struct Audio {
    Match match = Match::Unknown;
    int shift = 0;
    DWORD firstDifference = MAXDWORD;
    bool alignmentUncertain = false;
    bool confirmedDifference = false; // Matching rereads still differed from the BIN.
};
inline Recording Verdict(Match toc, Match gaps, Match indexes, const Audio& audio,
    bool completeSource, Match timing = Match::Same) {
    if (toc == Match::Different || gaps == Match::Different || indexes == Match::Different ||
        timing == Match::Different || audio.match == Match::Different) return Recording::Differences;
    if (toc != Match::Same || gaps != Match::Same || indexes != Match::Same ||
        timing != Match::Same || audio.match != Match::Same || !completeSource)
        return Recording::Inconclusive;
    return audio.shift ? Recording::VerifiedWithOffset : Recording::Verified;
}
// A raw as-saved write can compare intact Q evidence without certifying the capture.
inline bool UsesCapturedQ(BurnMode mode, bool rawWritten) {
    return mode == BurnMode::Archival || (mode == BurnMode::RawAsSaved && rawWritten);
}
inline Recording ReadbackResult(const Image& image, bool rawWritten, Match toc, Match gaps,
    Match indexes, Match referenceTiming, const Audio& audio) {
    const bool archival = image.mode == BurnMode::Archival;
    if (image.mode == BurnMode::RawAsSaved)
        return Verdict(toc, gaps, indexes, audio, false, referenceTiming);
    bool complete = image.reason.empty();
    if (archival) complete = complete && rawWritten && image.ready && !image.missingAudio;
    else if (image.playbackPlanned) {
        complete = true;
        for (const auto& track : image.tracks)
            if (track.unconfirmedClock) complete = false;
    }
    return Verdict(toc, gaps, indexes, audio, complete, referenceTiming);
}
using Read = std::function<bool(DWORD, DWORD, BYTE*)>;
bool Render(const Image& image, ULONGLONG offset, BYTE* destination, DWORD bytes, const Read& audio);
// Sequential disc reads only (first LBA, sector count, PCM), never probes
// or the reference BIN. Used by the optional independent AccurateRip check.
using ObserveAudio = std::function<void(DWORD, DWORD, const BYTE*)>;
constexpr unsigned MaxAudioRetryBlocks = 8;
// On success, replace the block only with corroborated disc PCM.
using RetryAudio = std::function<bool(DWORD, DWORD, DWORD, BYTE*)>;
Audio CompareAudio(DWORD sectors, const Read& source, const Read& disc,
    const ObserveAudio& observe = {}, const RetryAudio& retry = {});
}
