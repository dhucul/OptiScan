#pragma once
#include "PregapCrc.h"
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
    unsigned repaired = 0;
    bool ready = false; // raw stream is safe to submit
    bool playbackPlanned = false; // also usable when raw metadata placement fails
    bool partial = false; // independently checked boundaries only, never authorizes raw
    std::string reason;
    bool Load(const std::wstring& file, const std::function<bool()>& stopped);
    bool Analyze(const std::function<bool()>& stopped);
    Track Expected(const Track& source) const;
    std::string Changes() const;
    PW Subcode(DWORD sector) const;
    ULONGLONG Bytes() const { return ULONGLONG(Program + sectors + LeadOut) * Stride; }
private:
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
enum class Result { Unavailable, Written, Failed };
// A disconnected recorder prevents verification or fallback, but it cannot
// change a completed WriteMedia + ReleaseMedia into a failed submission.
constexpr Result AfterRecorderReopen(Result submitted, bool reopened, bool interrupted) {
    if (submitted == Result::Written) return submitted;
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
// The timing reference is the planned layout for playback and the validated SUB for
// archival. Regenerated SAO cannot prove preservation of captured subcode.
inline Recording ReadbackResult(const Image& image, bool rawWritten, Match toc, Match gaps,
    Match indexes, Match referenceTiming, const Audio& audio) {
    const bool archival = image.mode == BurnMode::Archival;
    bool complete = image.reason.empty();
    if (archival) complete = complete && rawWritten && image.ready;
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
