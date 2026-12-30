#pragma once
#include "BurnFidelity.h"
#include "ScanResults.h"
#include <iosfwd>
#include <unordered_map>

// Source comparison always uses the first read. Partial content can include
// clean originals and committed repairs that pass the final Q timeline.
namespace SubchannelBurnCheck {
using BurnFidelity::PW;
using BurnFidelity::Q;
struct Check {
    SubchannelBurnResult& result;
    std::ostream& log;
    enum class RepeatQ : BYTE { Unavailable, Different, Match };
    struct Content {
        bool pOk=false, activity=false;
        BYTE changed=0;
        RepeatQ immediateQ=RepeatQ::Unavailable; // Diagnostic only, never a recovery vote.
        int packs=0;
    };
    std::vector<PW> reference;
    std::vector<Content> initial;
    std::unordered_map<DWORD,std::vector<PW>> retries;
    Check(SubchannelBurnResult& result, std::ostream& log) : result(result), log(log) {}
    std::optional<Q> Retry(ScsiDrive& drive, const CopyQRecovery::Target& t, unsigned pass);
    void Publish(DWORD at, bool pause, const Q& accepted, bool retried, bool inferred);
    bool Prepare(const DiscInfo& layout, const std::wstring& path, DWORD total);
    bool Selected(const TrackInfo& t, DWORD at) const;
    std::optional<Q> Read(ScsiDrive& drive, DWORD at, bool pause, bool boundary,
        bool& repeated, std::optional<Q>& repeat);
    void WriteDisplacements(std::ostream& out) const;
    void WriteComparison(std::ostream& out) const;
    void WriteSummary(std::ostream& out) const;
    void WriteConsole(std::ostream& out) const;
    void Finish(std::ostream& out);
};
}
