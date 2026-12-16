#pragma once
#include "DiagnosticEvidence.h"
#include "ScanResults.h"

namespace DiscRot {
inline std::vector<DWORD> Targets(const DiscRotAnalysis& r,const AudioRanges& ranges) {
    using namespace Diagnostics;
    std::set<DWORD> grid;
    for (auto [at,flags]:r.history.sites)
        if (flags&(Failure|SampleFailure|Recovered|Different|C2)) AddWindow(grid,at,2,ranges);
    // The counters belong to an interval. Verify its audio, without assigning
    // the vendor's aggregate count to an individual sector.
    for (const auto& row:r.qualitySamples) {
        if (row.c2<=0 && row.cu<=0) continue;
        const auto n=(std::max)(1UL,row.measuredSectors);
        for (DWORD i=0;i<n && std::uint64_t(row.lba)+i<=ranges.back().second;++i)
            AddWindow(grid,row.lba+i,2,ranges);
    }
    return {grid.begin(),grid.end()};
}

struct TargetReads {
    Diagnostics::Vote audio;
    int failures=0, positive=0;
    std::array<int,3> counts{};
    void Record(int pass,bool ok,const Diagnostics::PCM& bytes,int c2,bool independent) {
        counts[pass]=ok ? c2 : -1;
        if (!ok) {++failures;audio.independent &= independent;return;}
        if (c2>0) ++positive;
        audio.Record(bytes,independent);
    }
    const char* Classify(unsigned& flags,bool speeds,DiscRotAnalysis& r) const {
        using namespace Diagnostics;
        ++r.targeted;
        const bool prior=flags&(Failure|SampleFailure|Recovered|C2|Different);
        if (audio.Consensus()) ++r.confirmedAudio;
        if (failures) ++r.targetFailures;
        if (positive) ++r.targetC2;
        if (audio.Differs() || (flags&Different)) ++r.targetMismatches;
        // Keep follow-up evidence separate from the adaptive sample grid.
        if (failures || positive || audio.Differs()) flags|=FollowUpIssue;
        if (!audio.independent || !speeds) r.followUpLimited=true;
        if (audio.independent && speeds) {
            flags|=Confirmed;
            const bool repeatedFailure=failures>=2 || (failures && (flags&(Failure|SampleFailure|Recovered)));
            const bool repeatedC2=positive>=2 || (positive && (flags&C2));
            const bool repeatedAudio=(flags&Different) && audio.Differs();
            if (repeatedFailure) ++r.recurringFailures;
            if (repeatedC2) ++r.recurringC2;
            if (repeatedAudio) ++r.recurringAudio;
            if (repeatedFailure || repeatedC2 || repeatedAudio) {
                flags|=Persistent;
                ++r.persistent;
                return repeatedAudio ? "persistent audio disagreement" : "persistent";
            }
            if (!failures && !positive && !audio.Differs() && audio.reads==3) {
                if (prior) {++r.transient;return "not reproduced";}
                return "no repeat fault";
            }
        }
        ++r.indeterminate;
        return "indeterminate";
    }
};

template<class Drive>
void CheckQ(Drive& drive,DWORD at,DiscRotAnalysis& r) {
    using namespace Diagnostics;
    PCM discard{};
    BurnFidelity::PW pw{};
    if (!drive.ReadSector(at,discard.data(),pw.data()) ||
        std::none_of(pw.begin(),pw.end(),[](BYTE b){return b!=0;})) {
        ++r.rawQMissing;
        return;
    }
    ++r.rawQChecked;
    auto& flags=r.history.sites[at];
    flags|=QChecked;
    if (!RawQValid(pw,at)) {flags|=QError;++r.rawQErrors;}
}

template<class Drive,class Disc,class Read,class Evict,class Stop,class Progress>
bool FollowUp(Drive& drive,const Disc& disc,DiscRotAnalysis& r,const AudioRanges& ranges,
    const std::vector<DWORD>& targets,const std::array<int,3>& requests,
    Read read,Evict evict,Stop stopped,Progress update) {
    using namespace Diagnostics;
    std::ostringstream map;
    map<<"\n# Sector map. Each triplet records C2 counts or audio-only success (ok), with ! for failed reads.\n"
       <<"LBA,Track,Zone,Primary,ThreeReads,Audio,Q,Status\n";
    // Bound memory even for severe damage. Keep full PCM until the vote.
    constexpr size_t batch=256;
    size_t done=0;
    std::array<HardwareSpeedEvidence,3> allSpeeds{};
    for (size_t start=0;start<targets.size();start+=batch) {
        const size_t n=(std::min)(batch,targets.size()-start);
        std::vector<TargetReads> observations(n);
        std::set<int> measured;
        bool allReported=true;
        for (int pass=0;pass<3;++pass) {
            if (stopped()) return false;
            drive.SetSpeed(requests[pass]);
            HardwareSpeedEvidence actual;
            auto poll=[&] {
                WORD kb=0,writeKB=0;
                bool ok=drive.GetActualSpeed(kb,writeKB);
                actual.Record(ok,kb);
                allSpeeds[pass].Record(ok,kb);
            };
            for (size_t j=0;j<n;++j) {
                const auto at=targets[start+j];
                if (stopped()) return false;
                const bool independent=evict(at);
                if (stopped()) return false;
                PCM bytes{};
                int c2=0;
                const bool ok=read(at,bytes.data(),c2);
                if (stopped()) return false;
                observations[j].Record(pass,ok,bytes,c2,independent);
                if (j%32==0) poll();
                if (stopped()) return false;
                if (pass==0 && !(r.history.sites[at]&(Sampled|QChecked))) CheckQ(drive,at,r);
                update(++done);
            }
            if (stopped()) return false;
            poll();
            if (actual.ActualSpeed()>0) measured.insert(actual.ActualSpeed());
            else allReported=false;
        }
        for (size_t j=0;j<n;++j) {
            const auto at=targets[start+j];
            auto& flags=r.history.sites[at];
            const auto& o=observations[j];
            const auto prior=flags;
            const auto state=o.Classify(flags,allReported && measured.size()>=2,r);
            map<<at<<','<<TrackAt(disc,at)<<','<<RegionName(Region(at,ranges))<<','
               <<(prior&C2 ? "C2 " : "")<<(prior&Failure ? "failure " : "")<<(prior&SampleFailure ? "sample failure " : "")
               <<(prior&Recovered ? "recovered " : "")<<(prior&Different ? "different" : "")<<',';
            for (int count:o.counts) map<<(count<0 ? "!" : r.c2Unavailable ? "ok" : std::to_string(count))<<' ';
            map<<','<<(o.audio.Consensus() ? "consensus" : "unconfirmed")
               <<(o.audio.Differs() ? " with disagreement" : "")<<','
               <<(!(flags&QChecked) ? "unavailable" : flags&QError ? "anomaly" : "pass")<<','<<state<<'\n';
        }
    }
    if (!targets.empty()) {
        std::ostringstream speeds;
        for (int i=0;i<3;++i)
            speeds<<(requests[i] ? std::to_string(requests[i])+"x" : "max")<<"/"
                  <<(allSpeeds[i].ActualSpeed() ? std::to_string(allSpeeds[i].ActualSpeed())+"x" : "unconfirmed")<<" ";
        r.followUpSpeeds=speeds.str();
        if (!r.followUpLimited && r.followUpSpeeds.find("unconfirmed")==std::string::npos)
            r.history.confirmation=r.followUpSpeeds;
    }
    for (auto [at,flags]:r.history.sites) if (flags&QError) {
        if (flags&(Different|C2|Failure|SampleFailure|Recovered|FollowUpIssue)) ++r.correlatedQ;
        if (!std::binary_search(targets.begin(),targets.end(),at))
            map<<at<<','<<TrackAt(disc,at)<<','<<RegionName(Region(at,ranges))<<",,,,anomaly,Q only\n";
    }
    r.sectorMap=map.str();
    return !stopped();
}
}
