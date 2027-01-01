#pragma once
#include "BurnFidelity.h"
#include "ScanResults.h"
#include <iosfwd>
#include <unordered_map>

// Exact P-W comparison uses only first reads. Validated Q comparison can
// also use a committed pair of raw rereads, never a CRC reconstruction.
namespace SubchannelBurnCheck {
using BurnFidelity::PW;
using BurnFidelity::Q;
inline DiscAdvice::Recommendation Advice(const SubchannelBurnResult& r) {
    if (r.referenceLoaded && r.confirmedLayoutDifferences &&
        (r.mediaProfile == 0x0009 || r.mediaProfile == 0x000a) &&
        !r.sourceCrcErrors && !r.sourceLayoutErrors && !r.sourceTracksMissingPositions)
        return DiscAdvice::Replace("Repeated reads confirm different track timing from the reference SUB.",
            "Verify the SUB belongs to this recording before writing a replacement.").For(DiscAdvice::Evidence::BurnLayout);
    if (r.IncorrectPStates() > 0)
        return DiscAdvice::Test("The P-channel pause state disagrees with the expected track layout.",
            "Check the track transitions and repeat the subchannel burn check (18) on another drive.");
    if (r.unresolved || r.singleBit || r.multiBit || r.tracksMissingPositions ||
        r.confirmedQDifferences || r.repeatedPDifferences)
        return DiscAdvice::CheckQ;
    if (r.repeatedRWDifferences) {
        // Only separate optional content when the P and Q comparisons support it.
        if (!r.complete || r.unstableP || r.timingExcludedQ || r.sourceCrcErrors ||
            r.sourceLayoutErrors || r.sourceTracksMissingPositions || r.ValidatedQ() <= 0 ||
            r.validatedQMatches != r.ValidatedQ() || r.pMatches != r.compared)
            return DiscAdvice::CheckQ;
        return DiscAdvice::Test("Repeated differences are confined to R-W content.",
            "Check the original SUB and any CD+G graphics before making another copy.")
            .For(DiscAdvice::Evidence::RWOnly);
    }
    if (r.complete && r.HasRawPW() && !r.affected && r.compared == r.exactMatches &&
        !r.sourceCrcErrors && !r.sourceLayoutErrors && !r.sourceTracksMissingPositions &&
        !r.timingExcludedQ) return DiscAdvice::Clean;
    return {};
}

struct Check {
    SubchannelBurnResult& result;
    std::ostream& log;
    bool preparedStream=false;
    enum class RepeatQ : BYTE { Unavailable, Different, Match };
    enum class SourceQ : BYTE { Valid, BadCrc, BadLayout, NoTiming };
    struct Content {
        bool pOk=false, activity=false, repeatedQ=false;
        BYTE changed=0, sourceDiff=0;
        RepeatQ immediateQ=RepeatQ::Unavailable; // Diagnostic only, never a recovery vote.
        int packs=0;
    };
    std::vector<PW> reference;
    std::vector<SourceQ> sourceQuality;
    std::vector<Content> initial;
    std::unordered_map<DWORD,std::vector<PW>> retries;
    Check(SubchannelBurnResult& result, std::ostream& log, bool prepared=false)
        : result(result), log(log), preparedStream(prepared) {}
    const char* ReferenceName() const { return preparedStream ? "prepared write stream" : "SUB"; }
    const char* ReferenceLabel() const { return preparedStream ? "prepared stream" : "source"; }
    std::optional<Q> Retry(ScsiDrive& drive, const CopyQRecovery::Target& t, unsigned pass);
    void Publish(DWORD at, bool pause, const Q& accepted, bool retried, bool inferred, bool timed);
    bool Prepare(const DiscInfo& layout, const std::wstring& path, DWORD total,
        const BurnFidelity::Image* prepared=nullptr);
    bool Selected(const TrackInfo& t, DWORD at) const;
    std::optional<Q> Read(ScsiDrive& drive, DWORD at, bool pause, PW& pw);
    void Repeat(ScsiDrive& drive, DWORD at, const PW& pw, bool boundary, bool clean,
        bool& repeated, std::optional<Q>& repeat);
    void CompareValidated(DWORD at, const Q& accepted, const Content& content);
    void WriteQEvidence(std::ostream& out, bool detailed) const;
    void WriteDisplacements(std::ostream& out) const;
    void WriteComparison(std::ostream& out) const;
    void WriteSummary(std::ostream& out) const;
    void WriteConsole(std::ostream& out) const;
    void Finish(std::ostream& out);
};
}
