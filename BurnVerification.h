#pragma once
#include "AccurateRip.h"
#include "ScsiDrive.h"
#include "BurnFidelity.h"
#include "DiscAdvice.h"
#include <filesystem>
#include <map>
#include <sstream>

namespace BurnFidelity {
enum class Database { Skipped, Unavailable, NoRecords, Inconclusive, Verified, Mismatch };
inline Recording WithDatabase(Recording local, Database reference) {
    if (reference == Database::Mismatch &&
        (local == Recording::Verified || local == Recording::VerifiedWithOffset ||
         local == Recording::SaoLayoutMatch || local == Recording::Inconclusive))
        return Recording::ReferenceMismatch;
    return local;
}
// A mismatch can survive failed retries. Only a confirmed audio or layout
// difference justifies replacing the disc. Other discrepancies need review.
inline DiscAdvice::Recommendation ReadbackAdvice(Recording result, bool confirmedDifference,
    bool suspectSource, bool cancelled = false) {
    if (cancelled) return {};
    if (result == Recording::ReferenceMismatch) return DiscAdvice::CheckReference;
    if (result == Recording::Differences && confirmedDifference && !suspectSource)
        return DiscAdvice::BurnMismatch;
    if (result == Recording::Differences || result == Recording::Inconclusive)
        return DiscAdvice::CheckBurn;
    if (!suspectSource && (result == Recording::Verified || result == Recording::VerifiedWithOffset))
        return DiscAdvice::Clean;
    return {};
}

// A valid mismatch needs the same layout on a second read. Keep only the
// declared bytes so padding left by the drive cannot affect confirmation.
struct RecordedTOC {
    Match status = Match::Unknown;
    std::vector<BYTE> mismatch;
    static RecordedTOC Parse(const Image& image, const BYTE* data, size_t length, bool rawWritten);
    Match RecheckedWith(const RecordedTOC& next) const {
        return status == next.status && mismatch == next.mismatch ? status : Match::Unknown;
    }
};

const char* Describe(Database result);
const char* Describe(Recording result);
std::string Describe(const Audio& audio);
std::filesystem::path SaveBurnLog(const std::filesystem::path& root, const std::string& report);

struct TrackReadback {
    Match gap, index, timing, captured;
    bool bracketed = false; // metadata hides the exact end of the preceding track
    bool operator==(const TrackReadback&) const = default;
    // Previously observed differences remain definitive after a partial reread.
    void Update(const TrackReadback& next);
};
std::string UnconfirmedPregaps(const Image& image, const std::vector<TrackReadback>& checks,
    bool rawWritten = true);
Recording EvaluateReadback(const Image& image, WriteDiscInternal::WriteMethod method, Match toc,
    const TrackReadback& checks, const Audio& audio);
Recording IncompleteReadback(const Image& image, WriteDiscInternal::WriteMethod method, Match toc,
    const std::vector<TrackReadback>& checks, Match audio);
TrackReadback CheckTrackQ(const Image& image, size_t i, Match toc, const Lookup& read,
    bool rawWritten = true);
Recording ArchivalSaoResult(Match toc, Match gaps, Match indexes, Match cueTiming,
    Match capturedTiming, const Audio& audio);

// Retry reads have different request boundaries. They never become additional
// sectors in the AccurateRip stream or borrow PCM from the reference BIN.
class ReadbackRetries {
public:
    using Mode = ScsiDrive::PregapRead;
    using Query = std::function<std::vector<ScsiDrive::QPosition>(
        DWORD, DWORD, Mode, ScsiDrive::PregapReadStats&, bool)>;
    using Reread = std::function<bool(unsigned, DWORD, DWORD, BYTE*)>;

    explicit ReadbackRetries(std::ostream& details, bool generated = false)
        : log(details), driveGenerated(generated) {}
    std::optional<Point> Position(const Image& image, DWORD at, const Query& query);
    using Samples = std::map<DWORD, std::optional<Point>>;
    bool CanRecheck() const { return !unresolved.empty() && qCommands < MaxQCommands; }
    bool RecheckMissing(const Image& image, Samples& samples, const Query& query);
    bool Confirm(DWORD sectors, DWORD first, DWORD count, DWORD different, BYTE* block,
        const Reread& reread);
    unsigned audioBlocks = 0, qRecovered = 0;
private:
    std::ostream& log;
    const bool driveGenerated;
    static constexpr unsigned MaxQCommands = 48;
    unsigned qCommands = 0;
    // Keep a lone vote across the audio pass, even if it opposes the plan.
    Samples unresolved;
    std::optional<Point> Probe(const Image& image, DWORD at, const Query& query,
        bool afterAudio, std::optional<Point> vote);
};

// Reuse the complete sequential disc read for AccurateRip only when a matching
// TOC has references. The observer never receives the source file.
class BurnAccurateRip {
public:
    using Fetch = std::function<bool(DiscInfo&, std::vector<AccurateRipPressing>&)>;
    explicit BurnAccurateRip(std::ostringstream& details) : log(details) {}
    ObserveAudio Prepare(const Image& image, Match toc, Fetch lookup = AccurateRip::Lookup);
    Database Finish(const Audio& audio);
private:
    std::ostringstream& log;
    DiscInfo disc;
    Database status = Database::Skipped;
    void Capture(DWORD first, DWORD count, const BYTE* data);
};
}
