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
    DWORD index01, edge; // expected program Q, independent of the TOC
    BYTE control = 0;
    bool exactEdge = true;
    bool knownStart = true;
    Track(int n, DWORD start, DWORD gap)
        : number(n), toc(start), cueEdge(gap), index01(start), edge(gap) {}
};

struct Image {
    DWORD sectors = 0;
    std::vector<Track> tracks;
    std::vector<PW> sub;
    std::vector<BYTE> cdText;
    unsigned repaired = 0;
    bool ready = false;
    bool partial = false; // independently checked boundaries only, never authorizes raw
    std::string reason;
    bool Load(const std::wstring& file, const std::function<bool()>& stopped);
    bool Analyze(const std::function<bool()>& stopped);
    bool ValidateRaw(const std::function<bool()>& stopped);
    void RecoverReferences(const std::function<bool()>& stopped);
    std::string Changes() const;
    PW Subcode(DWORD sector) const;
    ULONGLONG Bytes() const { return ULONGLONG(Program + sectors + LeadOut) * Stride; }
};

Q Extract(const PW& raw);
void Overlay(PW& raw, const Q& q);
bool Valid(const Q& q);
enum class Result { Unavailable, Written, Failed };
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
struct Point {
    int track, index, relative;
    bool sameMetadata = false; // exact raw match to the source, never a timing vote
};
using Lookup = std::function<std::optional<Point>(DWORD)>;
struct Outcome { Match gap, index; };
Outcome Compare(const Track& track, const Lookup& read);
bool SameTOC(const Image& image, const BYTE* data, size_t length);

// Audio is compared in stereo sample frames. A constant drive offset is
// reported, and the unobservable edge is never counted as a byte match.
struct Audio {
    Match match = Match::Unknown;
    int shift = 0;
    DWORD firstDifference = MAXDWORD;
};
inline Recording Verdict(Match toc, Match gaps, Match indexes, const Audio& audio, bool completeSource) {
    if (toc == Match::Different || gaps == Match::Different || indexes == Match::Different ||
        audio.match == Match::Different) return Recording::Differences;
    if (toc != Match::Same || gaps != Match::Same || indexes != Match::Same ||
        audio.match != Match::Same || audio.shift || !completeSource) return Recording::Inconclusive;
    return Recording::Verified;
}
using Read = std::function<bool(DWORD, DWORD, BYTE*)>;
bool Render(const Image& image, ULONGLONG offset, BYTE* destination, DWORD bytes, const Read& audio);
Audio CompareAudio(DWORD sectors, const Read& source, const Read& disc);
}
