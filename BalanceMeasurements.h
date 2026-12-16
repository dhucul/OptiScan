#pragma once
#include "DiagnosticEvidence.h"
#include "DiscBalanceAssessment.h"
#include <chrono>

namespace Diagnostics {
inline std::optional<double> Drift(std::vector<double> ratios,const HardwareSpeedEvidence& baseline,
                                   const HardwareSpeedEvidence& actual) {
    if (!BalanceSpeedsMatch(baseline,actual) || ratios.size()<5) return {};
    std::sort(ratios.begin(),ratios.end());
    return (ratios[(ratios.size()-1)/2]+ratios[ratios.size()/2])/2;
}

// A successful command can still select a different speed. Keep every
// readback, including missing ones, so later values cannot hide a change.
struct BalanceSpeedCheck {
    explicit BalanceSpeedCheck(int limit) : limitX(limit) {}
    int limitX;
    int requested=0;
    bool accepted=false;
    HardwareSpeedEvidence evidence;
    bool OverLimit() const {return evidence.maximumKB>limitX*CD_SPEED_1X;}
    int Actual() const {return accepted && !OverLimit() ? evidence.ActualSpeed() : 0;}
    template<class Drive,class Stop>
    bool Begin(Drive& drive,int setting,Stop stop) {
        requested=setting;
        evidence={};
        accepted=!stop() && drive.RequestSpeed(setting);
        if (!accepted) return false;
        for (int i=0;i<2;++i) {
            Sleep(i==0 ? 200 : 80);
            if (stop()) return false;
            CaptureScanSpeed(drive,evidence);
            if (OverLimit()) return false;
        }
        return !stop() && Actual()>0;
    }
    std::string Description() const {
        std::ostringstream out;
        out<<requested<<"x requested, ";
        if (!accepted) return out.str()+"speed command failed";
        out<<"command accepted, ";
        if (OverLimit()) out<<"peak "<<evidence.maximumKB<<" kB/s exceeds the selected mode limit of "<<limitX<<"x";
        else if (Actual()) out<<"~"<<Actual()<<"x reported"<<(Actual()==requested ? " (matched)" : " (clamped)");
        else if (evidence.missing || evidence.readbacks<2 || evidence.Stable()) out<<"missing or invalid speed readback";
        else out<<"speed changed by more than 5%";
        if (evidence.readbacks) out<<" ["<<evidence.minimumKB<<"-"<<evidence.maximumKB<<" kB/s, "
            <<evidence.readbacks<<" readings]";
        return out.str();
    }
};

struct BalancePoint {
    BalanceReadRepeats raw,timed;
    bool stoppedAfterPair=false;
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
    bool FullyTimed() const {return timed.successfulReads==(stoppedAfterPair ? 2 : 3);}
};

struct BalanceMeasurements {
    struct RegionStats {int points=0, unstable=0, incomplete=0;};
    std::map<DWORD,PCM> references;
    std::array<RegionStats,3> zones{};
    std::set<DWORD> suspects;
    int evictionFailures=0, approachFailures=0, comparisons=0, differences=0;
    int unavailable=0, alternativePreparations=0;
    bool PreparationLimited() const {return unavailable || evictionFailures || approachFailures;}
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
    template<class Clock=std::chrono::steady_clock,class Drive,class Evict,class Stop,class Progress>
    BalancePoint Measure(Drive& drive,DWORD at,const Ranges& ranges,bool c2,Evict evict,Stop stopped,Progress progress,
                         bool gentle=false) {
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
            const auto start=Clock::now();
            const bool ok=c2 ? drive.ReadSectorWithC2(at,bytes.data(),nullptr,rawC2)
                             : drive.ReadSectorAudioOnly(at,bytes.data());
            const double ms=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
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
            if (gentle && repeat==1 && point.timed.successfulReads==2 && !point.different &&
                !point.raw.c2Total && point.timed.bestMs>0.001 && !point.Unstable()) {
                point.stoppedAfterPair=true;
                break;
            }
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
            if(p.raw.successfulReads || p.raw.failedReads) h.sites[at]|=p.Flags();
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
           <<approachFailures<<"\nSkipped addresses (no safe preparation): "<<unavailable
           <<" | Preparations using other audio ranges: "<<alternativePreparations
           <<"\nIndependent audio comparisons: ";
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
