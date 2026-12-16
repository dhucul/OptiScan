#pragma once
#include "BurnFidelity.h"
#include "ScanResults.h"
#include <iosfwd>
#include <unordered_map>

// Source comparison always uses the first read. Content evidence is only
// published after the sector has passed the final Q timeline check.
namespace SubchannelBurnCheck {
using BurnFidelity::PW;
using BurnFidelity::Q;
struct Check {
    SubchannelBurnResult& result;
    std::ostream& log;
    struct Content {
        bool pOk=false, activity=false;
        BYTE changed=0;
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
    void Finish(bool complete, std::ostream& out);
};
}
