#pragma once
#include "DiagnosticEvidence.h"
#include "DiscBalanceAssessment.h"
#include "BalanceRotation.h"
#include <chrono>

namespace Diagnostics {
// A workflow test drives both sampling and settling from a simulated clock.
// Real drives always use monotonic elapsed time and the full settling delays.
struct BalanceClock {
#ifdef OPTISCAN_SIMULATED_BALANCE
    static std::chrono::steady_clock::time_point now();
    static void Wait(DWORD milliseconds);
#else
    static auto now() { return std::chrono::steady_clock::now(); }
    static void Wait(DWORD milliseconds) { Sleep(milliseconds); }
#endif
};
inline constexpr size_t kMinBalanceRetestPairs=5;
inline bool ExcessiveDrift(const std::optional<double>& ratio) {
    return ratio && (*ratio>1.3 || *ratio<0.7);
}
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
    BalanceLocalRates radial;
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
    template<class Drive>
    bool CaptureAt(Drive& drive,DWORD at,const Ranges& ranges,bool site=true) {
        const auto prior=evidence;
        const bool ok=Capture(drive);
        if (!evidence.missing && !OverLimit()) radial.Record(prior,latestKB,at,ranges,site);
        return ok;
    }
    bool Radial() const {return radial.Verified(evidence);}
    // A probe can move the pickup without exposing its final LBA. Keep
    // the raw poll and require a full positional match during the sweep.
    bool AwaitPosition(const Ranges& ranges) const {
        return accepted && !OverLimit() && !evidence.missing && !radial.local.readbacks &&
            evidence.readbacks>=2 && evidence.minimumKB*1.05>=
                evidence.maximumKB*BalanceLocalRates::Fraction(ranges,BalanceLocalRates::candidates-1);
    }
    int BandPeak() const {return Radial() ? radial.BandPeak(evidence) : evidence.maximumKB;}
    const HardwareSpeedEvidence& Rates() const {return Radial() ? radial.Outer() : evidence;}
    // While crossing the disc a CAV trace can be plausible before there
    // is enough coverage to qualify it. Only Actual() qualifies a row.
    bool CanContinue(const HardwareSpeedEvidence* expected=nullptr,bool expectLocal=false) const {
        if (!accepted || OverLimit() || evidence.missing) return false;
        if (!expected) return evidence.ActualSpeed()>0 || radial.Possible(evidence);
        if (!expectLocal) return BalanceSpeedsMatch(evidence,*expected);
        if (!radial.local.readbacks) return evidence.ActualSpeed()>0;
        return radial.Possible(evidence) &&
            WithinSpeedTolerance((std::min)(expected->minimumKB,radial.Outer().minimumKB),
                                 (std::max)(expected->maximumKB,radial.Outer().maximumKB));
    }
    bool CanStart(const HardwareSpeedEvidence& expected,bool expectLocal,const Ranges& ranges) const {
        if (!expectLocal) return Matches(expected,false);
        return Actual()>0 && BalanceLocalRates::Feasible(evidence,expected,
            BalanceLocalRates::Fraction(ranges,radial.selected));
    }
    bool Matches(const HardwareSpeedEvidence& expected,bool expectLocal) const {
        return Actual()>0 && Radial()==expectLocal && BalanceSpeedsMatch(Rates(),expected);
    }
    std::string LiveSpeed() const {
        if (OverLimit()) return "over limit";
        if (evidence.missing || latestKB<CD_SPEED_1X/2) return "speed unavailable";
        const int x=(latestKB+CD_SPEED_1X/2)/CD_SPEED_1X;
        return "~"+std::to_string(x)+"x"+(evidence.Stable() ? "" : radial.Possible(evidence) ? " (radial)" : " (unstable)");
    }
    bool OverLimit() const {return evidence.maximumKB>BalanceSpeedLimitKB(limitX);}
    int Actual() const {return accepted && !OverLimit() ? Rates().ActualSpeed() : 0;}
    template<class Drive,class Stop>
    bool Begin(Drive& drive,int setting,Stop stop) {
        requested=setting;
        evidence={};
        radial={};
        latestKB=0;
        accepted=!stop() && drive.RequestSpeed(setting);
        if (!accepted) return false;
        for (int i=0;i<2;++i) {
            BalanceClock::Wait(i==0 ? 200 : 80);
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
            if (Radial()) out<<" outer equivalent";
            if (actual!=requested) out<<" ("<<requested<<"x requested)";
            return out.str();
        }
        out<<requested<<"x requested, ";
        if (!accepted) out<<"speed command failed";
        else if (OverLimit()) out<<"peak "<<evidence.maximumKB<<" kB/s exceeds the scan limit of "<<limitX<<"x ("<<BalanceSpeedLimitKB(limitX)<<" kB/s)";
        else if (evidence.missing || evidence.readbacks<2 || evidence.Stable()) out<<"missing or invalid speed readback";
        else out<<"speed changed by more than 5%";
        return out.str();
    }
};

struct BalancePoint {
    BalanceReadRepeats raw,timed;
    int unverifiedBlocks=0;
    bool summaryConflict=false;
    bool UnverifiedC2() const {return unverifiedBlocks || summaryConflict;}
    bool warmupRead=false;
    WORD endKB=0, unscoredDropFromKB=0;
    bool different=false, preparedDifferent=false;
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
    BalanceLocations locations;
    // Keep all affected addresses in the common console/report summary.
    // Multiple attempts at a site share a location, with phase and request.
    std::map<DWORD,std::ostringstream> siteIssues;
    struct RegionStats {int points=0, unstable=0, incomplete=0;};
    std::map<DWORD,PCM> references;
    // Keep the first successful payload across visits until a prepared
    // consensus replaces it. This can expose dissent but never casts a vote.
    std::map<DWORD,PCM> pendingAudio;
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
    long long recordedPointers=0;
    std::set<DWORD> pointerSites, mismatchSites, preparedMismatchSites;
    DWORD firstPointerLBA=0;
    std::string firstPointerPhase;
    bool confirmedSpeeds=false, extraProblems=false;
    std::map<DWORD,unsigned> confirmationFaults;
    std::map<std::pair<DWORD,int>,unsigned> primaryByRequest;
    std::set<DWORD> repeatedAtSetting;
    FingerprintResult identification;
    BalanceProbeEvidence probe;
    int summaryConflicts=0, blockOnlyReads=0, unverifiedBlocks=0, replacedPointers=0;
    int retries=0, fallbackReads=0, counterConflicts=0, commandFailures=0;
    std::ostringstream commands;
    bool TransportLimited() const {return retries || summaryConflicts || counterConflicts || blockOnlyReads || fallbackReads || probe.ReadWarning();}
    void SetIdentification(FingerprintResult result) {
        identification=result;
        if (result.ReadProblem()) {
            suspects.insert(result.at);
            if (result.status==FingerprintStatus::Different) mismatchSites.insert(result.at);
        }
    }
    int PreparationFailures() const {
        int failures=probe.mediumErrors+static_cast<int>(probe.faults.size());
        // An unsuccessful fingerprint read can also be reported by the
        // command trace. Charge the read itself only if no fault captured it.
        if (identification.status==FingerprintStatus::Failed &&
            std::none_of(probe.faults.begin(),probe.faults.end(),[&](const auto& f) {
                return f.phase==BalanceProbeEvidence::Phase::Fingerprint && f.at==identification.at;
            })) ++failures;
        return failures;
    }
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
        details<<"\nPhase,RequestX,LBA,Region,Successful,QualifiedTimings,BestMs,WorstMs,C2,PCMDisagreement,TimingOutlier,UntimedWarmup,FailedReads,RadiusMm,EndKBps,Track,TrackTime\n";
    }

    // An unsuccessful preparation cannot contribute timing or a matching
    // audio vote. Always retain failures, differing bytes and C2 evidence.
    template<class Clock=BalanceClock,class Drive,class Evict,class Stop,class Progress>
    BalancePoint Measure(Drive& drive,DWORD at,const Ranges& ranges,bool c2,Evict evict,Stop stopped,Progress progress,
                         const std::function<bool()>& afterWarmup={}) {
        BalancePoint point;
        const auto position=Approach(at,ranges);
        PCM bytes{};
        const int priorDifferences=differences;
        Vote prepared;
        const auto reference=references.find(at);
        // A drive can still be changing speed after reporting its new setting.
        // The first prepared read under load contributes error evidence only.
        for (int repeat=afterWarmup ? -1 : 0;repeat<3;++repeat) {
            const bool warmup=repeat<0;
            if (stopped()) break;
            // Preparation has no timed command trace. Keep the failing form
            // and sense even if an alternate form subsequently succeeds.
            probe.audioPhase=BalanceProbeEvidence::Phase::Eviction;
            const bool cleared=evict(at);
            probe.audioPhase=BalanceProbeEvidence::Phase::Positioning;
            const bool positioned=!stopped() && position && drive.ReadSectorAudioOnly(*position,bytes.data());
            probe.audioPhase=BalanceProbeEvidence::Phase::Sweep;
            if (!cleared) ++evictionFailures;
            if (!positioned) ++approachFailures;
            if (stopped()) break;
            int rawC2=0;
            C2ReadTrace trace;
            C2ReadOptions options;
            options.trace=&trace;
            const auto start=Clock::now();
            const bool ok=c2 ? drive.ReadSectorWithC2Ex(at,bytes.data(),nullptr,rawC2,nullptr,options)
                             : drive.ReadSectorAudioOnly(at,bytes.data(),&trace);
            const double ms=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
            const bool timed=!warmup && cleared && positioned && trace.attempts<=1;
            // The final successful command supplies PCM. Earlier successful
            // buffers contribute raw counters only, never another timing or vote.
            for (int i=0;i<trace.attempts;++i) {
                const auto& cmd=trace.commands[i];
                if (!cmd.ok) continue;
                if (c2 && i<trace.lastSuccess) {
                    point.raw.Record(true,ms,cmd.pointers);
                    replacedPointers+=cmd.pointers;
                }
                if (cmd.mmc.Mismatch()) {
                    point.summaryConflict=true;
                    if (++summaryConflicts==1)
                        commands<<"  First MMC C2 summary mismatch at "<<locations(at)<<": summary 0x"
                                <<std::hex<<cmd.mmc.reported<<", bitmap OR 0x"<<cmd.mmc.bitmapOr<<std::dec<<".\n";
                }
                if (cmd.blocks>0 && !cmd.pointers) {
                    ++blockOnlyReads;
                    unverifiedBlocks+=cmd.blocks;
                    point.unverifiedBlocks+=cmd.blocks;
                }
                if (cmd.pointers && cmd.blocks==0) ++counterConflicts;
            }
            point.raw.Record(ok,ms,rawC2);
            // Record() already counts the final command on outright failure.
            point.raw.failedReads+=(std::max)(0,trace.failures-(ok ? 0 : 1));
            if (trace.attempts>1) ++retries;
            if (trace.ChangedFormat()) ++fallbackReads;
            if (trace.failures || trace.attempts>1) {
                commandFailures+=trace.failures;
                commands<<"  "<<locations(at)<<" | "<<trace.failures<<" failed of "<<trace.attempts<<" MMC commands";
                for (int i=0;i<trace.attempts;++i) {
                    const auto& cmd=trace.commands[i];
                    commands<<(cmd.AudioOnly() ? " | audio-only" : cmd.ErrorBlock() ? " | ErrorBlock" : " | ErrorPointers")
                            <<" 0x"<<std::hex<<int(cmd.flags)<<(cmd.ok ? " OK" : " failed")
                            <<" sense "<<int(cmd.key)<<'/'<<int(cmd.asc)<<'/'<<int(cmd.ascq)<<std::dec;
                    if (cmd.ok && !cmd.AudioOnly()) {
                        commands<<" C2 pointers "<<cmd.pointers;
                        if (cmd.mmc.reported>=0) commands<<" summary 0x"<<std::hex<<cmd.mmc.reported
                            <<" bitmap OR 0x"<<cmd.mmc.bitmapOr<<std::dec;
                        if (cmd.blocks>=0) commands<<" blocks "<<cmd.blocks;
                    }
                    if (!cmd.ok && cmd.key==3) commands<<" (medium error)";
                    if (!cmd.ok && cmd.key==5) commands<<" (illegal request)";
                }
                commands<<'\n';
            }
            if (timed) point.timed.Record(ok,ms,rawC2);
            if (ok) {
                const bool differs=reference!=references.end()
                    ? bytes!=reference->second
                    : bytes!=pendingAudio.try_emplace(at,bytes).first->second;
                point.different|=differs;
                if (timed) {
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
        }
        // One read cannot establish a cross-speed reference. A 2:1 split
        // retains one dissent, regardless of which value arrived first.
        if (prepared.reads>=2) {
            comparisons+=prepared.reads-1;
            differences+=prepared.reads-(std::max)(prepared.firstVotes,prepared.secondVotes);
            if (prepared.Consensus()) {
                references.emplace(at,prepared.firstVotes>=2 ? prepared.first : prepared.second);
                pendingAudio.erase(at);
            }
        }
        point.preparedDifferent=differences!=priorDifferences;
        return point;
    }

    void Record(const BalancePoint& p,DWORD at,const Ranges& ranges,int x,const char* phase,
        History& h,bool main,bool c2,bool retest=false) {
        if (c2 && p.raw.c2Total>0) {
            if (!recordedPointers) {
                firstPointerLBA=at;
                firstPointerPhase=phase;
            }
            recordedPointers+=p.raw.c2Total;
            pointerSites.insert(at);
        }
        if (p.different) mismatchSites.insert(at);
        if (p.preparedDifferent) preparedMismatchSites.insert(at);
        const unsigned region=BalanceRegion(at,ranges);
        const auto faults=p.Flags()&~Sampled;
        if (faults || p.UnverifiedC2() || p.unscoredDropFromKB) {
            auto& issue=siteIssues[at];
            issue<<" | "<<phase<<" "<<x<<"x";
            if (p.unscoredDropFromKB)
                issue<<" speed dropped "<<p.unscoredDropFromKB<<" -> "<<p.endKB<<" kB/s";
            if (p.raw.failedReads) issue<<" failed "<<p.raw.failedReads;
            if (p.raw.c2Total) issue<<" C2 pointers "<<p.raw.c2Total;
            if (p.UnverifiedC2()) issue<<" C2 unverified";
            if (p.different) issue<<" audio differed";
            if (p.Unstable()) issue<<" slow repeat";
        }
        if (probe.mediumChanged) {
            // Preserve the interrupted sample for the incomplete report only.
            if (!p.raw.successfulReads && !p.raw.failedReads) return;
            commands<<"  Incomplete "<<phase<<" sample at "<<locations(at)<<" (media change).\n";
        } else if (main) {
            auto& zone=zones[region];
            ++zone.points;
            if (!p.FullyTimed()) ++zone.incomplete;
            // A block-only discrepancy needs another read, but it must not
            // become a confirmed pointer error if the discrepancy repeats.
            if (faults || p.UnverifiedC2()) {
                ++zone.unstable;
                suspects.insert(at);
                primaryByRequest[{at,x}]|=faults;
            }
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
            extraProblems|=faults!=0 || p.UnverifiedC2() || !p.FullyTimed();
            if (retest) {
                if (faults || p.UnverifiedC2()) suspects.insert(at);
            } else {
                // Confirmation is accepted only after matching the original
                // request's entire speed range in FinishConfirmation's caller.
                confirmationFaults[at]|=faults;
                const auto prior=primaryByRequest.find({at,x});
                if (prior!=primaryByRequest.end() && (prior->second & faults))
                    repeatedAtSetting.insert(at);
            }
            if (faults) {
                auto& flags=h.sites[at];
                flags|=FollowUpIssue;
                if (faults&Timing) flags|=FollowUpTiming;
                if (faults&Failure) flags|=FollowUpFailure;
                if (faults&C2) flags|=FollowUpC2;
                if (faults&Different) flags|=FollowUpDifferent;
            }
        }
        if (p.unverifiedBlocks)
            commands<<"  "<<phase<<" "<<x<<"x "<<locations(at)<<": "<<p.unverifiedBlocks
                    <<" unverified C2 blocks with empty bitmap.\n";
        details<<phase<<','<<x<<','<<at<<','<<RegionName(region)<<','<<p.raw.successfulReads<<','
            <<p.timed.successfulReads<<',';
        if (p.timed.successfulReads) details<<p.timed.bestMs;
        details<<',';
        if (p.timed.successfulReads) details<<p.timed.worstMs;
        details<<',';
        if (c2 && p.raw.successfulReads) details<<p.raw.c2Total;
        details<<','<<p.different<<','<<p.Unstable()<<','<<p.warmupRead<<','<<p.raw.failedReads
            <<','<<BalanceRadius(at)<<',';
        if (p.endKB) details<<p.endKB;
        locations.AppendCsv(details,at);
        details<<'\n';
    }

    void IncompleteWarnings(std::ostream& out) const {
        ReadWarnings(out);
        if (recordedPointers)
            out<<"  [WARN] READ CD C2 pointers before stop: "<<recordedPointers
               <<" (includes repeats, first in "<<firstPointerPhase<<" at "<<locations(firstPointerLBA)
               <<"). Verify the audio independently.\n";
    }
    void ReadWarnings(std::ostream& out) const {
        if (probe.invalidPosition)
            out<<"  [WARN] Invalid LiteOn probe position. Counter attribution unavailable.\n";
        if (probe.incompleteHead)
            out<<"  [WARN] LiteOn probe head reads incomplete. Counter coverage unverified.\n";
        for (const auto& f:probe.faults) {
            using Phase=BalanceProbeEvidence::Phase;
            const auto phase=f.phase==Phase::LiteOn ? "LiteOn head read" :
                f.phase==Phase::AudioForm ? "Audio format probe" :
                f.phase==Phase::Fingerprint ? "Fingerprint command" :
                f.phase==Phase::Eviction ? "Cache eviction" :
                f.phase==Phase::Positioning ? "Head positioning" :
                f.phase==Phase::C2 ? "C2 probe" : "Sweep read";
            out<<"  [WARN] "<<phase<<" at "<<locations(f.at)<<": ";
            if (f.shortTransfer) out<<"short transfer";
            else if (f.key==0xff) out<<"transport failure";
            else out<<(f.key==3 ? "medium error" : f.key==4 ? "hardware error" :
                f.key==6 ? "unit attention" : "read failure")<<", sense "<<std::hex
                <<int(f.key)<<'/'<<int(f.asc)<<'/'<<int(f.ascq)<<std::dec;
            out<<". Verify the audio independently.\n";
        }
        if (probe.liteOnC2 || probe.liteOnCu)
            out<<"  [WARN] LiteOn preliminary probe: C2 "<<probe.liteOnC2<<", CU "<<probe.liteOnCu
               <<" (excluded from target rates). Verify the audio independently.\n";
        if (probe.mediumErrors)
            out<<"  [WARN] C2 probe at "<<locations(probe.lba)<<": "<<probe.mediumErrors
               <<(probe.mediumErrors==1 ? " medium error" : " medium errors")<<", last sense 3/"<<std::hex<<int(probe.asc)<<'/'<<int(probe.ascq)<<std::dec<<".\n";
        if (probe.pointers || probe.blocks>0 || probe.mmc.Mismatch()) {
            out<<"  [WARN] C2 probe at "<<locations(probe.lba)<<": C2 pointers "<<probe.pointers;
            if (probe.mmc.Mismatch())
                out<<", summary 0x"<<std::hex<<probe.mmc.reported<<", bitmap OR 0x"<<probe.mmc.bitmapOr
                   <<std::dec<<" (unverified)";
            if (probe.blocks>=0) {
                out<<", block count "<<probe.blocks;
                if ((probe.pointers>0)!=(probe.blocks>0)) out<<" (counter disagreement, unverified)";
            }
            out<<". Excluded from timing samples.\n";
        }
        if (summaryConflicts)
            out<<"  [WARN] MMC C2 summary disagrees with bitmap on "<<summaryConflicts
               <<" reads. Layout unverified, pointer observations retained.\n";
        if (blockOnlyReads)
            out<<"  [WARN] Positive C2 block count with empty bitmap: "<<blockOnlyReads
               <<" reads, "<<unverifiedBlocks<<" blocks. Counter reliability unverified.\n";
        if (replacedPointers)
            out<<"  [WARN] C2 pointers in replaced buffers: "<<replacedPointers
               <<". Included in raw counts only.\n";
        if (identification.ReadProblem())
            out<<"  [WARN] Fingerprint "<<(identification.status==FingerprintStatus::Failed ?
                "read failed" : "audio differed")<<" at "<<locations(identification.at)
                <<". Retained for follow-up and independent verification.\n";
        if (!siteIssues.empty()) {
            out<<"  Affected samples by location and requested speed\n";
            for (const auto& [at,issues]:siteIssues)
                out<<"    "<<locations(at)<<issues.str()<<'\n';
        }
        if (commandFailures)
            out<<"  [WARN] Failed MMC read commands: "<<commandFailures<<".\n";
        if (retries)
            out<<"  MMC reads with retries: "<<retries<<" (excluded from timing), ErrorBlock retries: "
               <<fallbackReads<<".\n";
        if (counterConflicts)
            out<<"  [WARN] C2 pointers with zero block count: "<<counterConflicts
               <<" reads. Counter reliability unverified, pointer observations retained.\n";
    }
    void FollowUpSummary(std::ostream& out) const {
        if (firstFollowUpOutlier)
            out<<"  Follow-up timing variations: "<<followUpOutliers<<" (first at "<<locations(*firstFollowUpOutlier)<<")\n";
        if (extraFailures || extraPositive || followUpDifferences) {
            if (extraFailures) out<<"  [WARN] Failed follow-up reads: "<<extraFailures<<"\n";
            if (extraPositive) out<<"  [WARN] Follow-up reads with C2 errors: "<<extraPositive<<"\n";
            if (followUpDifferences) out<<"  [WARN] Follow-up samples with audio differences: "<<followUpDifferences<<"\n";
        } else if (firstFollowUpOutlier) out<<"  No read errors or audio differences observed during follow-up.\n";
        if (incompleteFollowUp) out<<"  Follow-up timing coverage incomplete.\n";
    }

    std::set<DWORD> Extras(const Ranges& ranges,const std::vector<DWORD>& routine) const {
        std::set<DWORD> grid(routine.begin(),routine.end());
        for (DWORD at:suspects) AddWindow(grid,at,1,ranges);
        return grid;
    }
    void Summary(std::ostream& out,bool limited) const {
        out<<"\n--- Sampling checks: "<<(limited ? "LIMITED" : "COMPLETE")<<" ---\n"
           <<"Untimed speed warm-up reads: "<<warmupReads<<" (error evidence retained)\n"
           <<"Cache eviction unconfirmed: "<<evictionFailures<<" attempts | Head positioning failed: "
           <<approachFailures<<"\nSkipped addresses (no safe preparation): "<<unavailable
           <<" | Preparations using other audio ranges: "<<alternativePreparations
           <<"\nPrepared audio comparisons: ";
        if (comparisons) out<<comparisons-differences<<" / "<<comparisons<<" matched ("
            <<std::fixed<<std::setprecision(2)<<100.0*(comparisons-differences)/comparisons<<"%)";
        else out<<"unmeasured";
        out<<"\nRepeat or cross-speed audio disagreement observed: "<<(differences || !mismatchSites.empty() ? "YES" : "no")<<'\n';
        for (unsigned z=0;z<zones.size();++z) {
            const auto& row=zones[z];
            out<<"  "<<RegionName(z)<<" region: "<<row.unstable<<" flagged / "<<row.points
               <<" samples across speeds, "<<row.incomplete<<" incomplete\n";
        }
    }
};
}
