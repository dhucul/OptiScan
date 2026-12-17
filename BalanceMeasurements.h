#pragma once
#include "DiagnosticEvidence.h"
#include "DiscBalanceAssessment.h"
#include <chrono>

namespace Diagnostics {
inline constexpr size_t kMinBalanceRetestPairs=5;
inline std::optional<double> Drift(std::vector<double> ratios,const HardwareSpeedEvidence& baseline,
                                   const HardwareSpeedEvidence& actual) {
    if (!BalanceSpeedsMatch(baseline,actual) || ratios.size()<kMinBalanceRetestPairs) return {};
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
    WORD latestKB=0;
    // Progress follows the last poll. Scoring and limits still use the entire pass.
    template<class Drive>
    bool Capture(Drive& drive) {
        WORD write=0;
        latestKB=0;
        const bool ok=drive.GetActualSpeed(latestKB,write);
        evidence.Record(ok,latestKB);
        return ok;
    }
    std::string LiveSpeed() const {
        if (OverLimit()) return "over limit";
        if (evidence.missing || latestKB<CD_SPEED_1X/2) return "speed unavailable";
        const int x=(latestKB+CD_SPEED_1X/2)/CD_SPEED_1X;
        return "~"+std::to_string(x)+"x"+(evidence.Stable() ? "" : " (unstable)");
    }
    bool OverLimit() const {return evidence.maximumKB>BalanceSpeedLimitKB(limitX);}
    int Actual() const {return accepted && !OverLimit() ? evidence.ActualSpeed() : 0;}
    template<class Drive,class Stop>
    bool Begin(Drive& drive,int setting,Stop stop) {
        requested=setting;
        evidence={};
        latestKB=0;
        accepted=!stop() && drive.RequestSpeed(setting);
        if (!accepted) return false;
        for (int i=0;i<2;++i) {
            Sleep(i==0 ? 200 : 80);
            if (stop()) return false;
            Capture(drive);
            if (OverLimit()) return false;
        }
        return !stop() && Actual()>0;
    }
    std::string Description() const {
        std::ostringstream out;
        const int actual=Actual();
        if (actual) {
            out<<"~"<<actual<<"x";
            if (actual!=requested) out<<" ("<<requested<<"x requested)";
            return out.str();
        }
        out<<requested<<"x requested, ";
        if (!accepted) out<<"speed command failed";
        else if (OverLimit()) out<<"peak "<<evidence.maximumKB<<" kB/s exceeds the selected mode limit of "<<limitX<<"x ("<<BalanceSpeedLimitKB(limitX)<<" kB/s)";
        else if (evidence.missing || evidence.readbacks<2 || evidence.Stable()) out<<"missing or invalid speed readback";
        else out<<"speed changed by more than 5%";
        return out.str();
    }
};

struct BalancePoint {
    BalanceReadRepeats raw,timed;
    bool stoppedAfterPair=false;
    bool warmupRead=false;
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
    std::optional<DWORD> firstFollowUpOutlier;
    int followUpOutliers=0, warmupReads=0, followUpDifferences=0;
    bool incompleteFollowUp=false;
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
        details<<"\nPhase,RequestX,LBA,Region,Successful,QualifiedTimings,BestMs,WorstMs,C2,PCMDisagreement,TimingOutlier,UntimedWarmup,FailedReads\n";
    }

    // An unsuccessful preparation cannot contribute timing or a matching
    // audio vote. Always retain failures, differing bytes and C2 evidence.
    template<class Clock=std::chrono::steady_clock,class Drive,class Evict,class Stop,class Progress>
    BalancePoint Measure(Drive& drive,DWORD at,const Ranges& ranges,bool c2,Evict evict,Stop stopped,Progress progress,
                         bool gentle=false,const std::function<bool()>& afterWarmup={}) {
        BalancePoint point;
        const auto position=Approach(at,ranges);
        PCM bytes{},firstRaw{};
        Vote prepared;
        const auto reference=references.find(at);
        // A drive can still be changing speed after reporting its new setting.
        // The first prepared read under load contributes error evidence only.
        for (int repeat=afterWarmup ? -1 : 0;repeat<3;++repeat) {
            const bool warmup=repeat<0;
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
            if (!warmup && cleared && positioned) point.timed.Record(ok,ms,rawC2);
            if (ok) {
                if (point.raw.successfulReads==1) firstRaw=bytes;
                else if (bytes!=firstRaw) point.different=true;
                const bool differs=reference!=references.end() && bytes!=reference->second;
                point.different|=differs;
                if (!warmup && cleared && positioned) {
                    if (reference==references.end()) prepared.Record(bytes,true);
                    else {
                        ++comparisons;
                        if (differs) ++differences;
                    }
                }
            }
            if (warmup) {
                point.warmupRead=true;
                ++warmupReads;
                if (stopped() || !afterWarmup()) break;
                continue;
            }
            progress();
            if (gentle && repeat==1 && point.timed.successfulReads==2 && !point.different &&
                !point.raw.failedReads && !point.raw.c2Total && point.timed.bestMs>0.001 && !point.Unstable()) {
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
            if (p.Unstable()) {
                if (!firstFollowUpOutlier) firstFollowUpOutlier=at;
                ++followUpOutliers;
            }
            incompleteFollowUp|=!p.FullyTimed();
            followUpDifferences+=p.different;
            extraFailures+=p.raw.failedReads;
            extraC2+=p.raw.c2Total;
            extraPositive+=p.raw.c2PositiveReads;
            extraProblems|=faults!=0 || !p.FullyTimed();
            if (retest) {
                if (faults) suspects.insert(at);
            } else confirmationFaults[at]|=faults;
            if (faults) {
                auto& flags=h.sites[at];
                flags|=FollowUpIssue;
                if (faults&Timing) flags|=FollowUpTiming;
                if (faults&Failure) flags|=FollowUpFailure;
                if (faults&C2) flags|=FollowUpC2;
                if (faults&Different) flags|=FollowUpDifferent;
            }
        }
        details<<phase<<','<<x<<','<<at<<','<<RegionName(region)<<','<<p.raw.successfulReads<<','
            <<p.timed.successfulReads<<',';
        if (p.timed.successfulReads) details<<p.timed.bestMs;
        details<<',';
        if (p.timed.successfulReads) details<<p.timed.worstMs;
        details<<',';
        if (c2 && p.raw.successfulReads) details<<p.raw.c2Total;
        details<<','<<p.different<<','<<p.Unstable()<<','<<p.warmupRead<<','<<p.raw.failedReads<<'\n';
    }

    void FollowUpSummary(std::ostream& out) const {
        if (firstFollowUpOutlier)
            out<<"  Follow-up timing variations: "<<followUpOutliers<<" (first at LBA "<<*firstFollowUpOutlier<<")\n";
        if (extraFailures || extraPositive || followUpDifferences) {
            if (extraFailures) out<<"  [WARN] Failed follow-up reads: "<<extraFailures<<"\n";
            if (extraPositive) out<<"  [WARN] Follow-up reads with C2 errors: "<<extraPositive<<"\n";
            if (followUpDifferences) out<<"  [WARN] Follow-up samples with audio differences: "<<followUpDifferences<<"\n";
        } else if (firstFollowUpOutlier) out<<"  No read errors or audio differences observed during follow-up.\n";
        if (incompleteFollowUp) out<<"  Follow-up timing coverage incomplete.\n";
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
           <<"Untimed speed warm-up reads: "<<warmupReads<<" (error evidence retained)\n"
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
