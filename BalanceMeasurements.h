#pragma once
#include "DiagnosticEvidence.h"
#include "DiscBalanceAssessment.h"
#include <chrono>

namespace Diagnostics {
struct BalancePoint {
    BalanceReadRepeats raw,timed;
    bool different=false;
    bool Unstable() const {return timed.successfulReads>=2 && timed.bestMs>0.001 && timed.worstMs>3*timed.bestMs;}
    unsigned Flags() const {
        unsigned flags=Sampled;
        if (raw.failedReads) flags|=Failure;
        if (raw.c2Total) flags|=C2;
        if (different) flags|=Different;
        if (Unstable()) flags|=Timing;
        return flags;
    }
    bool FullyTimed() const {return timed.successfulReads==3;}
};

struct BalanceMeasurements {
    struct RegionStats {int points=0, unstable=0, incomplete=0;};
    std::map<DWORD,PCM> references;
    std::array<RegionStats,3> zones{};
    std::map<DWORD,double> baseline;
    std::set<DWORD> suspects;
    int evictionFailures=0, approachFailures=0, comparisons=0, differences=0;
    int extraFailures=0, extraPositive=0;
    long long extraC2=0;
    bool confirmedSpeeds=false, extraProblems=false;
    std::map<DWORD,unsigned> confirmationFaults;
    void FinishConfirmation(History& h,bool qualified) {
        confirmedSpeeds=qualified;
        if (!qualified) return;
        for (const auto& [at,faults]:confirmationFaults) {
            auto& flags=h.sites[at];
            flags|=Confirmed;
            if (flags&faults) flags|=Persistent;
        }
    }
    std::ostringstream details;
    BalanceMeasurements() {
        details<<"\nPhase,RequestX,LBA,Region,Successful,QualifiedTimings,BestMs,WorstMs,C2,PCMDisagreement,TimingOutlier\n";
    }

    // An unsuccessful preparation cannot contribute timing or a matching
    // audio vote. Always retain failures, differing bytes and C2 evidence.
    template<class Drive,class Evict,class Stop,class Progress>
    BalancePoint Measure(Drive& drive,DWORD at,const Ranges& ranges,bool c2,Evict evict,Stop stopped,Progress progress) {
        BalancePoint point;
        const auto position=Approach(at,ranges);
        PCM bytes{},firstRaw{};
        Vote prepared;
        const auto reference=references.find(at);
        for (int repeat=0;repeat<3;++repeat) {
            if (stopped()) break;
            const bool cleared=evict(at);
            if (stopped()) break;
            const bool positioned=position && drive.ReadSectorAudioOnly(*position,bytes.data());
            if (!cleared) ++evictionFailures;
            if (!positioned) ++approachFailures;
            if (stopped()) break;
            int rawC2=0;
            const auto start=std::chrono::steady_clock::now();
            const bool ok=c2 ? drive.ReadSectorWithC2(at,bytes.data(),nullptr,rawC2)
                             : drive.ReadSectorAudioOnly(at,bytes.data());
            const double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
            point.raw.Record(ok,ms,rawC2);
            if (cleared && positioned) point.timed.Record(ok,ms,rawC2);
            if (ok) {
                if (point.raw.successfulReads==1) firstRaw=bytes;
                else if (bytes!=firstRaw) point.different=true;
                const bool differs=reference!=references.end() && bytes!=reference->second;
                point.different|=differs;
                if (cleared && positioned) {
                    if (reference==references.end()) prepared.Record(bytes,true);
                    else {
                        ++comparisons;
                        if (differs) ++differences;
                    }
                }
            }
            progress();
        }
        // One read cannot establish a cross-speed reference. A 2:1 split
        // retains one dissent, regardless of which value arrived first.
        if (prepared.reads>=2) {
            comparisons+=prepared.reads-1;
            differences+=prepared.reads-(std::max)(prepared.firstVotes,prepared.secondVotes);
            if (prepared.Consensus())
                references.emplace(at,prepared.firstVotes>=2 ? prepared.first : prepared.second);
        }
        return point;
    }

    void Record(const BalancePoint& p,DWORD at,const Ranges& ranges,int x,const char* phase,
        History& h,bool main,bool c2,bool retest=false) {
        anyDifference|=p.different;
        const unsigned region=Region(at,ranges);
        const auto faults=p.Flags()&~Sampled;
        if (main) {
            auto& zone=zones[region];
            ++zone.points;
            if (!p.FullyTimed()) ++zone.incomplete;
            if (faults) {++zone.unstable;suspects.insert(at);}
            h.sites[at]|=p.Flags();
            if (x==4 && p.FullyTimed()) baseline[at]=p.timed.bestMs;
        } else {
            extraFailures+=p.raw.failedReads;
            extraC2+=p.raw.c2Total;
            extraPositive+=p.raw.c2PositiveReads;
            extraProblems|=faults!=0 || !p.FullyTimed();
            if (retest) {
                if (faults) suspects.insert(at);
            } else confirmationFaults[at]|=faults;
            if (faults) h.sites[at]|=FollowUpIssue;
        }
        details<<phase<<','<<x<<','<<at<<','<<RegionName(region)<<','<<p.raw.successfulReads<<','
            <<p.timed.successfulReads<<',';
        if (p.timed.successfulReads) details<<p.timed.bestMs;
        details<<',';
        if (p.timed.successfulReads) details<<p.timed.worstMs;
        details<<',';
        if (c2 && p.raw.successfulReads) details<<p.raw.c2Total;
        details<<','<<p.different<<','<<p.Unstable()<<'\n';
    }

    std::set<DWORD> Extras(const Ranges& ranges) const {
        std::set<DWORD> grid;
        for (DWORD at:suspects) AddWindow(grid,at,1,ranges);
        const DWORD n=SectorCount(ranges);
        for (int i=0;i<8 && n;++i)
            grid.insert(AudioAt(ranges,DWORD(std::uint64_t(n-1)*(69+4*i)/100)));
        return grid;
    }
    void Summary(std::ostream& out,bool limited) const {
        out<<"\n--- Measurement confidence: "<<(limited ? "LIMITED" : "HIGH")<<" ---\n"
           <<"Cache eviction unconfirmed: "<<evictionFailures<<" attempts | Head positioning failed: "
           <<approachFailures<<"\nIndependent audio comparisons: ";
        if (comparisons) out<<comparisons-differences<<" / "<<comparisons<<" matched ("
            <<std::fixed<<std::setprecision(2)<<100.0*(comparisons-differences)/comparisons<<"%)";
        else out<<"unmeasured";
        out<<"\nRepeat or cross-speed audio disagreement observed: "<<(differences || anyDifference ? "YES" : "no")<<'\n';
        for (unsigned z=0;z<zones.size();++z) {
            const auto& row=zones[z];
            out<<"  "<<RegionName(z)<<" region: "<<row.unstable<<" flagged / "<<row.points
               <<" samples across speeds, "<<row.incomplete<<" incomplete\n";
        }
    }
    bool anyDifference=false;
};
}
