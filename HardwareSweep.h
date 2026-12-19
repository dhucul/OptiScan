#pragma once
#include "DiscRotReadConsistency.h"
#include "BalanceCache.h"
#include "QualityScanSession.h"
#include "ScanResults.h"
#include <optional>
#include <limits>
#include <iomanip>
#include <ostream>
#include <map>

namespace Diagnostics {
inline constexpr int kHardwareSweepSamples = 15;

// Align targets and the continuous ten-second lead-in to the same 75-sector
// grid as Q-Check/Disc Rot, anchored at the first audio LBA. Never cross a gap.
inline std::optional<std::pair<DWORD,DWORD>> HardwareSweepRange(
    const DiscRot::AudioRanges& ranges, DWORD preferredStart, std::optional<int> bufferKB=std::nullopt) {
    constexpr std::uint64_t sectors=kHardwareSweepSamples*kQualityIntervalSectors;
    std::optional<std::pair<DWORD,DWORD>> best;
    std::uint64_t origin=UINT64_MAX,bestDistance=UINT64_MAX;
    bool bestLocal=false;
    for(const auto& range:ranges) if(range.second>=range.first) origin=(std::min)(origin,std::uint64_t{range.first});
    if(origin==UINT64_MAX)return best;
    for(const auto& range:ranges) {
        if(range.second<range.first || std::uint64_t{range.second}-range.first+1<sectors+kQualityStartupSectors)continue;
        const auto minimum=std::uint64_t{range.first}+kQualityStartupSectors;
        const auto maximum=std::uint64_t{range.second}+1-sectors;
        const auto first=origin+((minimum-origin+74)/75)*75;
        const auto last=origin+((maximum-origin)/75)*75;
        if(first>last)continue;
        const auto wanted=std::clamp(std::uint64_t{preferredStart},first,last);
        const auto preferred=origin+((wanted-origin)/75)*75;
        // With a fixed-length window, usable space is constant in the
        // interior and greatest at an edge where one guard is clipped.
        for (const auto target:{preferred,first,last}) {
            const auto distance=target>preferredStart ? target-preferredStart : preferredStart-target;
            if(bestLocal && distance>=bestDistance) continue;
            const DWORD end=static_cast<DWORD>(target+sectors-1);
            bool local=true;
            if(bufferKB) {
                const auto plan=PlanBalanceCache(static_cast<DWORD>(target-kQualityStartupSectors),end,ranges,*bufferKB);
                if(!plan) continue;
                local=plan.local;
            }
            if(!best || (local && !bestLocal) || (local==bestLocal && distance<bestDistance)) {
                best={{static_cast<DWORD>(target),end}};
                bestDistance=distance;
                bestLocal=local;
            }
            if(local && target==preferred) break;
        }
    }
    return best;
}

// Allow at most one whole kB/s above the exact CD-DA rate. The PX-891SAF
// PLUS reports 7057 at 40x even though the nominal rate is exactly 7056.
// Add the allowance before rounding down so 32x still stops above 5645.
inline constexpr std::int64_t BalanceSpeedLimitKB(int limitX) {
    if (limitX<=0) return 0;
    const auto bytesPerSecond=std::int64_t{limitX} * AUDIO_SECTOR_SIZE * 75;
    return (bytesPerSecond + 1000) / 1000;
}

// Compare the full spread in kB/s. Rounded multipliers are for display.
inline bool IncludeBalanceSpeed(HardwareSpeedEvidence& range,const HardwareSpeedEvidence& next) {
    if (!range.Stable() || !next.Stable()) return false;
    const auto low=(std::min)(range.minimumKB,next.minimumKB);
    const auto high=(std::max)(range.maximumKB,next.maximumKB);
    if (!WithinSpeedTolerance(low,high)) return false;
    range.minimumKB=low;
    range.maximumKB=high;
    range.sumKB+=next.sumKB;
    range.readbacks+=next.readbacks;
    return true;
}
inline bool BalanceSpeedsMatch(HardwareSpeedEvidence a,const HardwareSpeedEvidence& b) {
    return IncludeBalanceSpeed(a,b);
}

// A failed match alone does not prove a second speed. In particular two
// overlapping intervals may have the same mean despite a wide joint span.
inline bool BalanceSpeedsDistinct(const HardwareSpeedEvidence& a,const HardwareSpeedEvidence& b) {
    return a.Stable() && b.Stable() &&
        (a.maximumKB<b.minimumKB || b.maximumKB<a.minimumKB) &&
        !BalanceSpeedsMatch(a,b);
}

struct HardwareSweepSample {
    DWORD lba = 0, sectors = 0;
    int c1 = 0, secondStage = 0, cu = 0;
    bool valid = true, done = false;
    bool resetFailed = false;
    DWORD requestedSectors = 0;
};

struct HardwareSweepPass {
    bool attempted = false, complete = false, cancelled = false, cleanupFailed = false;
    bool acquisitionFinished = false;
    QCheckCoverage coverage;
    bool cacheCleared = false, cuMeasured = true;
    HardwareSpeedEvidence speed;
    std::optional<HardwareSpeedEvidence> timingReadbacks;
    // Preserve in-session telemetry separately from pre-start readbacks.
    std::optional<HardwareSpeedEvidence> allReadbacks;
    bool repeatedSpeed = false;
    bool MatchesTiming(int timingSpeed) const {
        return timingSpeed>0 && (timingReadbacks ? BalanceSpeedsMatch(allReadbacks ? *allReadbacks : speed,*timingReadbacks) :
            ActualSpeed()==timingSpeed);
    }
    bool ComparableAt(int timingSpeed) const {
        return Qualified() && !repeatedSpeed && MatchesTiming(timingSpeed);
    }
    ScanThroughput throughput, targetThroughput;
    QualityStartupSummary startup;
    DWORD targetFirst=0,targetLast=0;
    std::vector<HardwareSweepSample> observations;
    C2RecheckEvidence recheck;
    std::vector<std::uint64_t> elapsedMs;
    std::vector<ScanQuality::C1Interval> intervals;
    ScanQuality::C1Statistics c1;
    long long secondStageTotal = 0, cuTotal = 0;
    std::string limitation = "not measured";
    bool Qualified() const { return complete && c1.RateAvailable(); }
    bool HasCounterActivity() const { return c1.total > 0 || secondStageTotal > 0 || cuTotal > 0 || startup.HasActivity(); }
    int ActualSpeed() const { return speed.ActualSpeed(); }
};

// Evict BEFORE entering scan mode: initialization resets counters accumulated
// during eviction. Speed evidence is captured after start and after each poll,
// never after stop or from the earlier timing sweep. Failed cleanup forbids
// subsequent drive commands; the caller closes the handle.
template<class Evict, class Start, class Poll, class Stop, class ReadSpeed, class Cancelled, class Now>
HardwareSweepPass MeasureHardwareSweep(DWORD first, DWORD last, Evict evict,
    Start start, Poll poll, Stop stop, ReadSpeed readSpeed, Cancelled cancelled, Now nowMs,
    std::function<void(const HardwareSweepPass&)> progressUpdate = {}, DWORD startupSectors=0, bool cuMeasured=true,
    int limitX=0, bool pioneer=false) {
    HardwareSweepPass result;
    result.targetFirst=first;result.targetLast=last;result.cuMeasured=cuMeasured;
    if(last<first || std::uint64_t{last}-first+1!=kHardwareSweepSamples*kQualityIntervalSectors ||
        startupSectors>first || startupSectors%75!=0) {
        result.limitation="invalid scan window or startup length";return result;
    }
    const DWORD scanFirst=first-startupSectors;
    const auto requested=std::uint64_t{last}-scanFirst+1;
    result.coverage=MeasureQCheckCoverage(result.observations,scanFirst,requested,&HardwareSweepSample::sectors);
    result.startup.Reset(scanFirst,startupSectors);
    const size_t plannedSamples=kHardwareSweepSamples+startupSectors/75;
    if (cancelled()) { result.cancelled = true; result.limitation = "cancelled"; return result; }
    result.cacheCleared = evict();
    if (cancelled()) { result.cancelled = true; result.limitation = "cancelled during cache eviction"; return result; }
    result.attempted = true;
    QualityScanSession session(stop);
    if (!start(scanFirst,last)) {
        result.cleanupFailed = !session.Finish();
        result.limitation = result.cleanupFailed ? "scan cleanup failed" : "scan could not start";
        return result;
    }
    bool failed=false;
    auto captureSpeed = [&] {
        WORD kb=0;
        const bool ok=readSpeed(kb);
        result.speed.Record(ok,kb);
        if (limitX && (result.speed.missing || result.speed.maximumKB>BalanceSpeedLimitKB(limitX))) {
            failed=true;
            result.limitation=result.speed.missing ? "hardware speed unavailable" : "hardware speed exceeds the selected mode limit";
        }
    };
    DWORD progress=DWORD(-1);
    QualitySampleSequence sequence(scanFirst,last);
    result.throughput.Begin(nowMs());
    auto lastProgress = nowMs();
    auto previousObservationMs=result.throughput.startMs;
    if (!cancelled()) captureSpeed();
    // Keep the counters from the poll that exposed the violation. Do not
    // issue another poll and always close the vendor session below.
    while (!failed && result.observations.size() < plannedSamples) {
        if (cancelled()) { result.cancelled=true; break; }
        HardwareSweepSample sample;
        if (!poll(sample)) {
            failed=true;
            if (!sample.resetFailed || !sample.valid) {
                result.limitation="hardware poll failed";
                break;
            }
            result.limitation="counter reset failed after a valid sample";
        }
        // A completed packet survives cancellation during the speed query.
        if (!failed && !cancelled()) captureSpeed();
        if (cancelled()) {
            result.cancelled=true;
            if (!sample.valid || (!sample.cu && !sample.secondStage)) break;
        }
        const auto now=nowMs();
        if (progress==DWORD(-1) || sample.lba>progress) { progress=sample.lba;lastProgress=now; }
        else if (now-lastProgress >= 30000) { failed=true;result.limitation="scan stalled";break; }
        const auto decision=sequence.Observe(sample.lba,sample.sectors,sample.c1,
            sample.secondStage,sample.cu,sample.valid);
        if (decision==QualitySampleDecision::Invalid) {
            failed=true;result.limitation="invalid sample range, order or counter";break;
        }
        if (decision==QualitySampleDecision::Ignore) {
            if (sample.valid && !result.observations.empty() && result.observations.back().lba==sample.lba) {
                auto& prior=result.observations.back();
                const int extra=RetainHigherCounter(prior.secondStage,sample.secondStage);
                const int extraCu=RetainHigherCounter(prior.cu,sample.cu);
                if (result.startup.Contains(sample.lba)) {
                    result.startup.secondStage+=extra;
                    result.startup.cu+=extraCu;
                } else {
                    result.secondStageTotal+=extra;
                    result.cuTotal+=extraCu;
                }
            }
            if(sample.done) {result.acquisitionFinished=true;break;}
            continue;
        }
        result.throughput.Observe(sample.sectors,now);
        result.observations.push_back(sample);
        result.elapsedMs.push_back(now-result.throughput.startMs);
        if(result.startup.Contains(sample.lba))
            result.startup.Record(sample.lba,sample.sectors,sample.c1,sample.secondStage,sample.cu);
        else {
            if(!result.targetThroughput.started) {
                result.targetThroughput.Begin(previousObservationMs);
                if(!result.startup.Complete())result.targetThroughput.coverageKnown=false;
            }
            result.targetThroughput.Observe(sample.sectors,now);
            result.intervals.push_back({sample.lba,sample.sectors,sample.c1});
            result.secondStageTotal += sample.secondStage;
            result.cuTotal += sample.cu;
        }
        previousObservationMs=now;
        if (result.cancelled) break;
        if (progressUpdate) progressUpdate(result);
        if (sample.done) {result.acquisitionFinished=true;break;}
    }
    const auto finishedMs=nowMs();
    result.throughput.Finish(finishedMs);
    result.targetThroughput.Finish(finishedMs);
    result.cleanupFailed = !session.Finish();
    result.cancelled = result.cancelled || cancelled();
    result.coverage=MeasureQCheckCoverage(result.observations,scanFirst,requested,&HardwareSweepSample::sectors);
    result.acquisitionFinished = !failed && !result.cancelled && !result.cleanupFailed &&
        (result.acquisitionFinished || result.observations.size()==plannedSamples);
    result.complete = result.acquisitionFinished && result.coverage.Complete() && result.startup.Complete() &&
        result.intervals.size() == kHardwareSweepSamples && result.observations.size()==plannedSamples;
    result.c1 = ScanQuality::SummarizeC1(result.intervals, false);
    // Zero-only counters can be genuine, but cannot establish decoder activity.
    // Keep raw zeros visible without awarding an EXCELLENT measurement band.
    // E22 can be present without a single C1 indication. It must
    // never qualify a Pioneer baseline or change the scoring backend.
    const bool counterActivity=pioneer ? (result.c1.total>0 || result.startup.c1>0)
                                       : result.HasCounterActivity();
    const bool trusted=result.complete && result.cacheCleared && result.speed.Stable() && counterActivity;
    result.c1 = ScanQuality::SummarizeC1(result.intervals, trusted);
    if (result.cleanupFailed) result.limitation="scan cleanup failed";
    else if (result.cancelled) result.limitation="cancelled";
    else if (!failed) {
        if (result.coverage.unknown) result.limitation="counter duration or coverage unverified";
        else if (!result.complete) result.limitation="incomplete sample coverage";
        else if (!result.cacheCleared) result.limitation="cache eviction could not be established";
        else if (!result.speed.Stable()) result.limitation="hardware-phase speed missing or changed";
        else if (!counterActivity) result.limitation=pioneer ?
            "Pioneer C1 activity unverified (E22 diagnostic only)" :
            "zero-only counters; decoder activity unverified";
        else if (!result.c1.RateAvailable()) result.limitation="counter duration or ordering unverified";
        else result.limitation.clear();
    }
    return result;
}

inline void PrintHardwareSweepEvidence(std::ostream& out, const HardwareSweepPass& pass,
    int requestedSpeed, int timingSpeed, const char* secondStage, const char* indent="    ") {
    const auto flags=out.flags(); const auto precision=out.precision();
    out<<indent<<"Requested: "<<requestedSpeed<<"x; hardware-phase speed: ";
    if (pass.speed.Stable()) out<<"~"<<pass.ActualSpeed()<<"x (drive-reported during this pass)\n";
    else out<<"UNVERIFIED\n";
    out<<indent<<"Cache eviction: "<<(pass.cacheCleared ? "completed before scan start" : "UNVERIFIED")<<'\n';
    if (pass.coverage.requested)
        out<<indent<<"Hardware coverage: "<<pass.coverage.Describe()<<'\n';
    if (!pass.Qualified()) out<<indent<<"NOT RATED - "<<pass.limitation<<'\n';
    else if (pass.repeatedSpeed)
        out<<indent<<"Excluded from speed comparison: hardware speed is not distinct from an earlier pass.\n";
    else if (!pass.MatchesTiming(timingSpeed))
        out<<indent<<"Excluded from speed comparison: hardware and timing phases ran at different/unverified speeds.\n";
    if(pass.startup.plannedSectors>0) {
        PrintQualityStartup(out,pass.startup,secondStage,pass.cuMeasured,false,indent);
        out<<indent<<"Target observations: LBAs "<<pass.targetFirst<<'-'<<pass.targetLast<<".\n";
    }
    PrintScanTelemetry(out,pass.speed,pass.startup.plannedSectors>0?pass.targetThroughput:pass.throughput,indent);
    if (!pass.intervals.empty() && pass.c1.timingKnown && !pass.HasCounterActivity()) {
        out<<indent<<"Total C1 observed: 0 across "<<std::fixed<<std::setprecision(2)
            <<pass.c1.MeasuredSeconds()<<" seconds of covered target audio.\n"
            <<indent<<"C1 band unavailable: these zero counts do not establish counter activity.\n";
    }
    else ScanQuality::PrintC1Summary(out,pass.c1,0,indent);
    out<<indent<<(std::string_view(secondStage)=="C2" ? "C2 corrections: " : "E22 observed total: ");
    if (pass.intervals.empty()) out<<"unavailable (no observations)";
    else out<<pass.secondStageTotal;
    if (pass.Qualified()) out<<"; average "<<std::fixed<<std::setprecision(2)
        <<pass.secondStageTotal/pass.c1.MeasuredSeconds()<<"/sec of measured audio\n";
    else out<<"; rate unavailable (unverified measurement)\n";
    if (pass.Qualified() && pass.secondStageTotal==0)
        out<<indent<<"No "<<HardwareCounterLabel(secondStage)<<" reported in this target. Other areas were not measured.\n";
    if (pass.cuTotal>0) out<<indent<<"CU observed total: "<<pass.cuTotal<<'\n';
    out.flags(flags);out.precision(precision);
}

inline std::string BalanceReadbackRange(WORD low,WORD high) {
    if (!low) return "--";
    return low==high ? std::to_string(low) : std::to_string(low)+"-"+std::to_string(high);
}

struct MeasuredSpeedGroup {
    int speed = 0; // Display label only.
    std::vector<size_t> rows;
    WORD minimumKB = 0, maximumKB = 0;
};

inline std::vector<MeasuredSpeedGroup> GroupMeasuredSpeeds(const std::vector<HardwareSpeedEvidence>& speeds) {
    std::vector<size_t> measured, unknown;
    for (size_t i=0;i<speeds.size();++i)
        (speeds[i].ActualSpeed()>0 ? measured : unknown).push_back(i);
    std::stable_sort(measured.begin(),measured.end(),[&](size_t a,size_t b) {
        return speeds[a].minimumKB<speeds[b].minimumKB;
    });
    // Matching is not transitive. Keep the entire group within tolerance,
    // then restore acquisition order inside each group.
    std::vector<MeasuredSpeedGroup> groups;
    for (size_t i:measured) {
        const auto& rate=speeds[i];
        if (groups.empty() || !WithinSpeedTolerance(groups.back().minimumKB,rate.maximumKB))
            groups.push_back({rate.ActualSpeed(),{},rate.minimumKB,rate.maximumKB});
        auto& group=groups.back();
        group.maximumKB=(std::max)(group.maximumKB,rate.maximumKB);
        group.rows.push_back(i);
    }
    for (auto& group:groups) std::sort(group.rows.begin(),group.rows.end());
    if (!unknown.empty()) groups.push_back({0,unknown});
    return groups;
}

inline void PrintMeasuredSpeedHeading(std::ostream& out, const MeasuredSpeedGroup& group,
    const char* description) {
    const auto flags=out.flags();
    out<<std::dec<<"\n  ";
    if (group.speed>0) {
        out<<"~"<<group.speed<<"x "<<description<<" - "
            <<(group.rows.size()>1 ? "repeated measurements" : "single measurement");
    }
    else out<<description<<" - actual speed UNVERIFIED";
    out<<" ("<<group.rows.size()<<" pass"<<(group.rows.size()==1 ? "" : "es")<<")\n";
    out.flags(flags);
}

struct HardwareSweepReportRow {
    const HardwareSweepPass& pass;
    int requestedSpeed;
    int timingSpeed;
    bool timingCompared = true;
    bool primaryCompared = true;
    bool variationFlag = false;
};

// The main report keeps each pass visible in one row. Detailed acquisition
// evidence and raw samples are retained in the saved report.
inline void PrintHardwareSweepSummary(std::ostream& out,
    const std::vector<HardwareSweepReportRow>& rows, const char* secondStage) {
    const auto flags=out.flags(); const auto precision=out.precision(); const auto fill=out.fill();
    out<<std::dec<<std::setfill(' ')<<std::right;
    if (std::string_view(secondStage)=="C2") out<<"  "<<kHardwareC2Legend<<'\n';
    out<<std::setw(8)<<"Request"<<std::setw(10)<<"Readback"
        <<std::setw(11)<<"C1 total"<<std::setw(9)<<"C1/sec"
        <<"  "<<std::left<<std::setw(11)<<"C1 band"<<std::right
        <<std::setw(7)<<secondStage<<std::setw(8)<<"CU"<<std::setw(10)<<"Audio(s)"<<'\n';
    std::map<std::string,std::vector<int>> notes;
    bool haveZeros=false,haveStartup=false,haveStartupCounts=false;
    for (const auto& row:rows) {
        const auto& pass=row.pass;
        const bool observed=!pass.intervals.empty();
        const auto readback=pass.ActualSpeed()>0 ? "~"+std::to_string(pass.ActualSpeed())+"x" : "--";
        out<<std::setw(8)<<(std::to_string(row.requestedSpeed)+"x")<<std::setw(10)<<readback;
        if (observed) out<<std::setw(11)<<pass.c1.total;
        else out<<std::setw(11)<<"--";
        if (pass.Qualified())
            out<<std::fixed<<std::setprecision(2)<<std::setw(9)<<pass.c1.average
                <<"  "<<std::left<<std::setw(11)<<ScanQuality::C1RatingName(pass.c1.Rating())<<std::right;
        else out<<std::setw(9)<<"--"<<"  "<<std::left<<std::setw(11)<<"--"<<std::right;
        if (observed) out<<std::setw(7)<<pass.secondStageTotal;
        else out<<std::setw(7)<<"--";
        if (observed && pass.cuMeasured) out<<std::setw(8)<<pass.cuTotal;
        else out<<std::setw(8)<<"--";
        if (observed && pass.c1.timingKnown)
            out<<std::fixed<<std::setprecision(2)<<std::setw(10)<<pass.c1.MeasuredSeconds();
        else out<<std::setw(10)<<"--";
        out<<'\n';
        if (!pass.Qualified()) {
            if (pass.coverage.requested && !pass.coverage.Complete())
                notes["Hardware coverage: "+pass.coverage.Describe()].push_back(row.requestedSpeed);
            const auto reason=pass.limitation=="zero-only counters; decoder activity unverified"
                ? "Zero counts observed; counter activity unverified (C1 band unavailable)."
                : "NOT RATED - "+pass.limitation;
            notes[reason].push_back(row.requestedSpeed);
        }
        else if (pass.repeatedSpeed)
            notes["Excluded from speed comparison: hardware speed is not distinct from an earlier pass."].push_back(row.requestedSpeed);
        else if (!row.timingCompared || !pass.MatchesTiming(row.timingSpeed))
            notes["Excluded from speed comparison: timing coverage or speed does not match."].push_back(row.requestedSpeed);
        if (row.variationFlag)
            notes["Measurement variation flagged; cause unconfirmed."].push_back(row.requestedSpeed);
        haveZeros=haveZeros || (observed && !pass.HasCounterActivity());
        if (pass.startup.plannedSectors>0) {
            haveStartup=true;
            haveStartupCounts=haveStartupCounts || pass.startup.samples>0;
            if (!pass.startup.Complete())
                notes["Startup coverage incomplete or unverified; see saved observations."].push_back(row.requestedSpeed);
        }
    }
    if (haveStartup) {
        out<<"\n--- Startup observations (separate from target totals) ---\n";
        out<<std::setw(8)<<"Request"<<std::setw(10)<<"Readback"<<std::setw(11)<<"C1 total"
            <<std::setw(9)<<secondStage<<std::setw(8)<<"CU"<<"  Coverage\n";
        for (const auto& row:rows) {
            const auto& pass=row.pass;
            if (pass.startup.plannedSectors==0) continue;
            const bool observed=pass.startup.samples>0;
            const auto readback=pass.ActualSpeed()>0 ? "~"+std::to_string(pass.ActualSpeed())+"x" : "--";
            out<<std::setw(8)<<(std::to_string(row.requestedSpeed)+"x")<<std::setw(10)<<readback;
            if (observed) out<<std::setw(11)<<pass.startup.c1<<std::setw(9)<<pass.startup.secondStage;
            else out<<std::setw(11)<<"--"<<std::setw(9)<<"--";
            if (observed && pass.cuMeasured) out<<std::setw(8)<<pass.startup.cu;
            else out<<std::setw(8)<<"--";
            out<<"  "<<(pass.startup.Complete() ? "Complete" : observed ? "Partial" : "Unavailable")<<'\n';
        }
        out<<'\n';
    }
    for (const auto& [reason,requests]:notes) {
        out<<"  Request"<<(requests.size()>1 ? "s " : " ");
        for (size_t i=0;i<requests.size();++i) out<<(i ? ", " : "")<<requests[i]<<'x';
        out<<":\n";
        ScanQuality::PrintWrapped(out,reason,"    ");
    }
    out<<"  -- = unavailable. Audio(s) in the target table is covered audio, not scan elapsed time.\n"
        <<"  Readbacks are rounded. Repeats use the full 5% speed range and counts are not pooled.\n";
    if (haveZeros)
        out<<"  Zero counts can describe a quiet region; they do not verify error detection.\n";
    if (haveStartup) {
        bool startupActivity=false;
        for (const auto& row:rows) startupActivity=startupActivity || row.pass.startup.HasActivity();
        if (haveStartupCounts && !startupActivity)
            out<<"  Startup: no errors reported in the recorded startup observations.\n";
        else if (!haveStartupCounts)
            out<<"  Startup: no observations recorded.\n";
    }
    out.flags(flags);out.precision(precision);out.fill(fill);
}

// Reporting only: group captures by their own hardware-phase readback, retain
// acquisition order within each group, and never pool away per-pass warnings.
inline void PrintHardwareSweepGroups(std::ostream& out,
    const std::vector<HardwareSweepReportRow>& rows, const char* secondStage) {
    const auto flags=out.flags();const auto precision=out.precision();
    out<<std::dec;
    std::vector<HardwareSpeedEvidence> speeds;
    std::vector<size_t> attempted,notRun;
    for (size_t i=0;i<rows.size();++i) {
        if (rows[i].pass.attempted) {attempted.push_back(i);speeds.push_back(rows[i].pass.speed);}
        else notRun.push_back(i);
    }
    for (const auto& group : GroupMeasuredSpeeds(speeds)) {
        PrintMeasuredSpeedHeading(out,group,"hardware observations");
        if (group.speed>0) out<<"    Hardware readbacks: "<<BalanceReadbackRange(group.minimumKB,group.maximumKB)<<" kB/s\n";
        if (group.speed>0 && group.rows.size()>1) {
            out<<"    These are repeat reads at the same approximate reported speed.\n"
                <<"    Differences within this group do not establish a speed effect.\n";
            bool excellent=false,good=false,positive=false,zero=false;
            out<<"    Target C1 by pass: ";
            for (size_t i=0;i<group.rows.size();++i) {
                const auto& pass=rows[attempted[group.rows[i]]].pass;
                if (i>0) out<<"; ";
                if (pass.Qualified()) {
                    const auto band=pass.c1.Rating();
                    excellent=excellent || band==ScanQuality::C1Rating::Excellent;
                    good=good || band==ScanQuality::C1Rating::Good;
                    out<<std::fixed<<std::setprecision(2)<<pass.c1.average<<"/sec ["
                        <<ScanQuality::C1RatingName(band)<<"]";
                }
                else out<<"NOT RATED";
            }
            out<<"\n    Target "<<(std::string_view(secondStage)=="C2" ? "C2 corrections" : "E22 raw totals")<<" by pass: ";
            for (size_t i=0;i<group.rows.size();++i) {
                const auto& pass=rows[attempted[group.rows[i]]].pass;
                if (i>0) out<<"; ";
                if (pass.intervals.empty()) out<<"unavailable";
                else {
                    out<<pass.secondStageTotal;
                    if (!pass.Qualified()) out<<" (unrated)";
                    positive=positive || pass.secondStageTotal>0;
                    zero=zero || pass.secondStageTotal==0;
                }
            }
            out<<'\n';
            if (positive && zero)
                out<<"    A zero count in one pass does not cancel the positive observation in another.\n";
            if (excellent && good) {
                out<<"    C1 label explanation: EXCELLENT is below "<<std::fixed<<std::setprecision(2)
                    <<ScanQuality::kC1ExcellentLimit<<"/sec; GOOD is "<<ScanQuality::kC1ExcellentLimit
                    <<" to below "<<ScanQuality::kC1ElevatedLimit<<"/sec.\n"
                    <<"    The EXCELLENT/GOOD change crosses that numeric boundary. It does not, by itself,\n"
                    <<"    show that the disc deteriorated or that a higher requested speed made it worse.\n";
            }
            out<<"    Counts, coverage, limitations and C1 bands below belong to each individual pass.\n";
        }
        for (size_t i=0;i<group.rows.size();++i) {
            const auto& row=rows[attempted[group.rows[i]]];
            out<<"\n    Pass "<<i+1<<":\n";
            if (!row.timingCompared)
                out<<"      Excluded from speed comparison: timing speed or coverage unverified.\n";
            PrintHardwareSweepEvidence(out,row.pass,row.requestedSpeed,row.timingSpeed,secondStage,"      ");
            if (row.timingCompared && row.pass.ComparableAt(row.timingSpeed)) {
                if (row.variationFlag) out<<"      Measurement variation flagged; cause unconfirmed.\n";
                else if (!row.primaryCompared) out<<"      Wider verified range only.\n";
            }
        }
    }
    if (!notRun.empty()) {
        out<<"\n  Hardware settings without a recorded pass:\n";
        for (size_t i : notRun)
            out<<"    Requested "<<rows[i].requestedSpeed<<"x: NOT MEASURED - "<<rows[i].pass.limitation<<'\n';
    }
    out.flags(flags);out.precision(precision);
}
} // namespace Diagnostics
