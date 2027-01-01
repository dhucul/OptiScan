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
inline DiscAdvice::Recommendation Verdict(const SubchannelBurnResult& r) {
    if (r.referenceLoaded && r.StartDifference() && r.Recordable())
        return DiscAdvice::Replace("Repeated reads confirm different track timing from the reference SUB.",
            "Verify the SUB belongs to this recording before writing a replacement.").For(DiscAdvice::Evidence::BurnLayout);
    if (r.IncorrectPStates() > 0)
        return DiscAdvice::Test("The P-channel pause state disagrees with the expected track layout.",
            "Check the track transitions and repeat the subchannel burn check (18) on another drive.").For(DiscAdvice::Evidence::Subchannel);
    if (r.unresolved > r.missingReads || r.singleBit || r.multiBit || r.remainingTimingErrors)
        return DiscAdvice::CheckQ;
    if (r.SourceProblem())
        return DiscAdvice::Test("The reference SUB contains invalid or insufficient position data.",
            "Validate the original BIN/CUE/SUB set before judging this recording.").For(DiscAdvice::Evidence::ReferenceFile);
    if (r.StartDifference() || r.repeatedPDifferences) return DiscAdvice::CheckQ;
    if (r.indexOnlyDifferences)
        return DiscAdvice::Test("Index or countdown differences do not establish a shifted track start.",
            "Compare the indexes and pause timing against the original SUB.").For(DiscAdvice::Evidence::Control);
    if (r.missingReads || r.tracksMissingPositions || r.unstableP || r.timingExcludedQ)
        return DiscAdvice::Test("Timing coverage or P repeatability is insufficient.",
            "Repeat a full subchannel check on another drive.").For(DiscAdvice::Evidence::Coverage);
    if (r.confirmedQDifferences || r.unconfirmedQDifferences)
        return DiscAdvice::Test("Q content differs without a confirmed timing change.",
            "Check the source, track flags and metadata.").For(DiscAdvice::Evidence::Control);
    if (r.repeatedRWDifferences || r.unstableRW) {
        if (r.ValidatedQ() <= 0 || (r.referenceLoaded &&
            (r.validatedQMatches != r.ValidatedQ() || r.pMatches != r.compared)))
            return DiscAdvice::Test("The comparison did not establish stable P/Q coverage.",
                "Check the reference and repeat the full comparison.").For(DiscAdvice::Evidence::Coverage);
        return DiscAdvice::Test(r.unstableRW ? "R-W content was unstable on repeat." :
            "Repeated differences are confined to R-W content.",
            "Check the original SUB and any CD+G graphics before making another copy.")
            .For(DiscAdvice::Evidence::RWOnly);
    }
    if (r.complete && r.HasRawPW() && !r.affected && r.compared == r.exactMatches &&
        !r.SourceProblem() &&
        !r.timingExcludedQ) return DiscAdvice::Clean;
    return {};
}

inline DiscAdvice::Recommendation Advice(const SubchannelBurnResult& r) {
    auto advice=Verdict(r);
    if (r.SourceProblem() && advice.evidence!=DiscAdvice::Evidence::ReferenceFile)
        advice.detail="Also validate the reference SUB. It cannot establish a recording fault.";
    advice.recordable=r.Recordable();
    advice.incompleteQ=r.missingReads || r.tracksMissingPositions;
    advice.starts=r.starts;
    advice.timingWarning=!r.starts.items.empty() || r.IncorrectPStates()>0 || r.remainingTimingErrors>0;
    return advice;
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
