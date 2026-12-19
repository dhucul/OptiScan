#pragma once
#include "DiagnosticAssessment.h"
#include "BalanceLocation.h"
#include "HardwareSweep.h"
#include <array>
#include <numeric>
#include <ostream>
#include <limits>
#include <set>

namespace Diagnostics {
// Select the fastest read only for timing. Every successful repeat contributes
// its C2 evidence, including a slow read followed by a clean cache/retry read.
struct BalanceReadRepeats {
    int successfulReads = 0, failedReads = 0, c2PositiveReads = 0;
    long long c2Total = 0;
    double bestMs = (std::numeric_limits<double>::max)(), worstMs = 0;
    void Record(bool ok, double ms, int c2) {
        if (!ok) { ++failedReads; return; } // Retain failure, but never its C2 buffer or timing.
        ++successfulReads;
        if (c2 > 0) { c2Total += c2; ++c2PositiveReads; }
        bestMs = (std::min)(bestMs, ms);
        worstMs = (std::max)(worstMs, ms);
    }
    double AverageC2() const {
        return successfulReads > 0 ? static_cast<double>(c2Total) / successfulReads : 0.0;
    }
};

// Retain the mean ratio for reporting and the original outlier checks. For
// sustained variation, measure the fraction of the slower read spent waiting
// beyond the faster one. This bounds each address's contribution to [0,1].
struct BalanceStability {
    int count = 0;
    double sumRatio = 0, sumSquares = 0, largestSquare = 0;

    void Record(const BalanceReadRepeats& timed) {
        if (timed.successfulReads < 2 || timed.bestMs <= 0.001 || timed.worstMs < timed.bestMs) return;
        const double delay = 1.0 - timed.bestMs / timed.worstMs;
        sumRatio += timed.worstMs / timed.bestMs;
        sumSquares += delay * delay;
        largestSquare = (std::max)(largestSquare, delay * delay);
        ++count;
    }
    double MeanRatio() const { return count ? sumRatio / count : 0.0; }
    double SustainedDelay() const {
        // A single scheduling stall is not evidence of repeated slowdowns.
        return count > 1 ? std::sqrt((sumSquares - largestSquare) / (count - 1)) : 0.0;
    }
};

struct BalanceSpeedSample {
    int requestedSpeed = 0;
    int actualSpeed = 0;
    int validReads = 0;
    double readTimeMs = 0;
    double jitterCV = 0;
    double stabilityRatio = 0;
    bool stabilityMeasured = false;
    double readErrorSignal = 0;
    double c1Rate = 0;
    double secondStageRate = 0;
    int hardwareSamples = 0;
    int hardwareActualSpeed = 0;
    bool hardwareVerified = false;
    std::optional<bool> hardwareMatchesTiming;
    HardwareSpeedEvidence timing;
    int hardwareMaximumKB = 0;
    double sustainedDelay = 0;
    int timingBandPeakKB = 0;
    bool redundant = false;
    bool TimingInAudioRange() const {
        if (timingBandPeakKB) return timingBandPeakKB<=BalanceSpeedLimitKB(16);
        return timing.Stable() ? timing.maximumKB<=BalanceSpeedLimitKB(16) : actualSpeed<=16;
    }
    bool HardwareInAudioRange() const {
        return hardwareMaximumKB ? hardwareMaximumKB<=BalanceSpeedLimitKB(16) : hardwareActualSpeed<=16;
    }
    double SpeedKB() const {
        return timing.Stable() ? double(timing.sumKB)/timing.readbacks : actualSpeed*double(CD_SPEED_1X);
    }
    bool SameSpeed(const BalanceSpeedSample& other) const {
        if (timing.Stable() && other.timing.Stable()) return !BalanceSpeedsDistinct(timing,other.timing);
        return actualSpeed==other.actualSpeed;
    }
    bool MatchingHardware() const {
        return hardwareVerified && hardwareActualSpeed>0 && actualSpeed>0 &&
            hardwareMatchesTiming.value_or(hardwareActualSpeed==actualSpeed);
    }
    bool UsableHardware() const {
        return MatchingHardware() && hardwareSamples>0 &&
            std::isfinite(c1Rate) && std::isfinite(secondStageRate);
    }
};

struct BalanceReadPass {
    int failed = 0, attempted = 0;
    long long pointers = 0;
    double PointersPerRead() const {
        return attempted>failed ? double(pointers)/(attempted-failed) : 0.0;
    }
    void Add(const BalanceReadRepeats& raw) {
        failed += raw.failedReads;
        attempted += raw.failedReads + raw.successfulReads;
        pointers += raw.c2Total;
    }
    // Confirmation adds diagnostic reads around suspects. Their successes
    // must not dilute faults on the planned grid. Keep actual attempts for
    // reporting and pointer density, and use a fixed scale for failures.
    int failureBasis = 0;
    double FailureRate() const {
        const int basis=failureBasis ? failureBasis : attempted;
        return basis ? std::min(1.0,double(failed)/basis) : 0.0;
    }
};

inline constexpr std::array<int,6> kBalanceRequests{4,8,16,24,32,40};
inline constexpr int kOtherBalancePasses=static_cast<int>(kBalanceRequests.size())-1;
inline constexpr int kHighSpeedPasses=static_cast<int>(std::count_if(
    kBalanceRequests.begin(),kBalanceRequests.end(),[](int request){return request>16;}));

struct BalanceSpeedDrop {
    int request;
    DWORD at;
    WORD beforeKB,afterKB;
    // Give the same 5% allowance as throughput scaling. A change from
    // one valid local readback to the next is independent of the request.
    double Loss() const {return 1.0-1.05*afterKB/beforeKB;}
};

struct BalanceReadEvidence {
    long long hardwareCuTotal = 0;
    int pioneerUncorrectableBytes = 0;
    long long startupC2Total = 0;
    long long readCdC2Total = 0;
    long long unratedTargetC2Total = 0;
    int failedReads = 0; // Includes failed repeats and the timing re-test, regardless of speed readback.
    int probePointers = 0;
    int pointerSites = 0;
    BalanceReadPass worstPointers;
    const char* pointerPhase = "";
    int pointerRequest = 0;
    BalanceReadPass worstPass;
    const char* worstPhase = "";
    int worstRequest = 0;
    int targetFailures = 0;
    std::vector<BalanceSpeedDrop> speedDrops;
    int mismatchSites = 0; // Distinct audio LBAs across all phases and speeds.
    double otherFailureRates = 0; // Sum of all pass fractions except the maximum.
    // The outward sweep stops at the first disqualifying poll. Record
    // only a downward step between completed site polls in that sweep.
    // Startup, settling, unlocated polls and missing data have no vote.
    void RecordSpeedDrop(int request,DWORD previous,DWORD at,WORD before,WORD after) {
        if (request<=16 || at<=previous || !after || before<=after || before==CD_SPEED_MAX ||
            WithinSpeedTolerance(after,before)) return;
        speedDrops.push_back({request,at,before,after});
    }
    double SpeedLossRms() const {
        double squares=0;
        for (const auto& drop:speedDrops) squares+=drop.Loss()*drop.Loss();
        // Fixed denominator: losing a second speed must never dilute the first.
        return std::sqrt(squares/kHighSpeedPasses);
    }

    // Preserve command counts for each phase before any timing exclusions.
    // Extra successful confirmation reads cannot dilute a failing sweep.
    void RecordPass(const char* phase, int request, BalanceReadPass pass) {
        if (pass.PointersPerRead()>worstPointers.PointersPerRead()) {
            worstPointers=pass;
            pointerPhase=phase;
            pointerRequest=request;
        }
        readCdC2Total+=pass.pointers;
        targetFailures += pass.failed;
        failedReads += pass.failed;
        // Each pass contributes once. If a new worst pass takes over,
        // the previous maximum still contributes to the cumulative loss.
        if (pass.FailureRate() > worstPass.FailureRate()) {
            otherFailureRates += worstPass.FailureRate();
            worstPass = pass;
            worstPhase = phase;
            worstRequest = request;
        } else {
            otherFailureRates += pass.FailureRate();
        }
    }
    void RecordConfirmation(int request,BalanceReadPass pass,int routineSites) {
        pass.failureBasis=3*routineSites+1; // three repeats and one warm-up
        RecordPass("confirmation",request,pass);
    }
    bool HasUncorrectable() const { return hardwareCuTotal>0 || pioneerUncorrectableBytes>0; }
};

// Rate/speed qualification controls comparisons, not whether positive error
// evidence survives. Pioneer E22 must never enter these LiteOn C2/CU fields.
inline void AccumulateBalanceHardwareEvidence(BalanceReadEvidence& evidence,
    const HardwareSweepPass& pass, bool secondStageIsC2) {
    if (!secondStageIsC2) return;
    evidence.startupC2Total += pass.startup.secondStage;
    if (pass.cuMeasured) evidence.hardwareCuTotal += pass.cuTotal + pass.startup.cu + pass.recheck.cu;
    if (!pass.Qualified()) evidence.unratedTargetC2Total += pass.secondStageTotal;
}

struct BalanceAssessment {
    BalanceReadEvidence readEvidence;
    bool available = false;
    bool partial = false;
    bool usingHwEcc = false, fullUsingHwEcc = false;
    bool primaryWithinAudioRange = false;
    // Ordered by measured speed so a different baseline also changes compatibility.
    std::vector<int> primaryErrorRequests;
    std::string PrimaryErrorPlan(bool hasReadCdC2) const {
        std::string plan = usingHwEcc ? "hardware" : hasReadCdC2 ? "READ CD" : "timing";
        for (int request : primaryErrorRequests) plan += "/" + std::to_string(request);
        return "primary errors " + plan + " ";
    }
    bool stabilityAvailable = false;
    bool haveFullScore = false;
    bool widerLimitedByPrimary = false;
    bool recommendationAvailable = false;
    const char* recommendationLimitation = nullptr;
    int score = 0, fullScore = 0;
    int errorScore = 0, fullErrorScore = 0;
    // Expose actual intermediate values so the report never re-scores rounded data.
    int worstTiming = 0, nextTiming = 0, timingBase = 0, agreementPenalty = 0;
    int adjustedTiming = 0;
    int primaryCap = 0, widerCap = 0;
    int primaryCoverageCap = 0, widerCoverageCap = 0;
    int primaryReadScore = 0, widerReadScore = 0;
    std::optional<int> primaryHardwareScore, widerHardwareScore;
    int targetKeep = 100, cumulativeKeep = 100, preparationKeep = 100, audioKeep = 100;
    int pointerCap = 100;
    int pointerSiteCap = 100, pointerRateCap = 100;
    long long minimumPositiveReads = 0;
    static constexpr int poorC1Cap = 49; // Top of the POOR range.
    double highestPoorC1 = 0;
    int poorC1Speed = 0;
    int AbsoluteLimit() const {
        return std::min(pointerCap,highestPoorC1>0 ? poorC1Cap : 100);
    }

    struct ReadSteps {
        int before, afterWorst, afterTargets, afterPreparation, finalScore;
    };
    ReadSteps ApplyReadDeductions(int cap) const {
        // A positive deduction must survive rounding even near zero.
        auto retain=[](int points,int percent) {
            if (points==0 || percent==100) return points;
            return std::min(points-1,(points*percent+50)/100);
        };
        const int before=std::max(0,std::min(adjustedTiming,cap)-agreementPenalty);
        const int worst=retain(before,targetKeep);
        const int targets=retain(worst,cumulativeKeep);
        const int setup=retain(targets,preparationKeep);
        return {before,worst,targets,setup,retain(setup,audioKeep)};
    }
    bool HasReadDeductions() const {
        return targetKeep<100 || cumulativeKeep<100 || preparationKeep<100 || audioKeep<100;
    }
    int jitterScore = 0, stabilityScore = 0, scalingScore = 0;
    int suggestedSpeed = 0, suggestedActualSpeed = 0, maximumMeasuredSpeed = 0, primaryMaximumSpeed = 0;
    int suggestedRow = -1, testedRequest = 0;
    int firstC2WarningSpeed = 0;
    int firstInsufficientReadSpeed = 0;
    std::vector<bool> compared, primaryCompared, speedFellBack, eccFellBack;
    std::vector<int> previousRow, timingPenalty;

    bool StableRow(size_t row,bool problematic) const {
        return compared[row] && !problematic && !speedFellBack[row] &&
            !eccFellBack[row] && !timingPenalty[row];
    }
    void WithholdRecommendation() {
        recommendationAvailable=false;
        suggestedSpeed=suggestedActualSpeed=testedRequest=0;
        suggestedRow=-1;
    }
};

// A timed row can lack a comparable hardware pass. Report the readbacks
// from the selected error source, separately from the timing range.
struct BalanceScoreCoverage {
    std::set<int> timing, primaryErrors, allErrors, missingHardware;
    bool rawWider=false;
    bool WiderVerified() const {
        if (rawWider) return !allErrors.empty();
        return allErrors.size()>=2 && !primaryErrors.empty() &&
            *allErrors.rbegin()>*primaryErrors.rbegin();
    }
};

inline BalanceScoreCoverage ScoreCoverage(const BalanceAssessment& assessment,
    const std::vector<BalanceSpeedSample>& rows,bool hasHardware,bool hasReadCdC2) {
    BalanceScoreCoverage coverage;
    for (size_t i=0;i<rows.size();++i) {
        if (!assessment.compared[i]) continue;
        const auto& row=rows[i];
        coverage.timing.insert(row.actualSpeed);
        const bool usable=row.UsableHardware();
        if (hasHardware && !usable) coverage.missingHardware.insert(row.actualSpeed);
        if (assessment.speedFellBack[i]) continue;
        const bool primaryHardware=usable && (!assessment.primaryWithinAudioRange || row.HardwareInAudioRange());
        if (assessment.primaryCompared[i] && (assessment.usingHwEcc ? primaryHardware : hasReadCdC2))
            coverage.primaryErrors.insert(assessment.usingHwEcc ? row.hardwareActualSpeed : row.actualSpeed);
        if (assessment.fullUsingHwEcc ? usable : hasReadCdC2) {
            coverage.allErrors.insert(assessment.fullUsingHwEcc ? row.hardwareActualSpeed : row.actualSpeed);
            if ((assessment.fullUsingHwEcc && !primaryHardware) ||
                (!assessment.primaryCompared[i] && (row.timing.Stable() || assessment.fullUsingHwEcc)))
                coverage.rawWider=true;
        }
    }
    return coverage;
}

// The same curve applies to a relative read signal and to pointer
// density against a reference of one pointer per successful command.
inline int BalanceReadSignalScore(double signal) {
    return ContinuousScore(signal,{{1.0,100},{3.0,100},{6.0,80},{15.0,55},{40.0,25},{80.0,0}});
}

// Unknown speed rows never enter a comparison or recommendation.
// Preserve absolute error evidence even for a row with no usable timing.
inline BalanceAssessment AssessBalance(const std::vector<BalanceSpeedSample>& input,
    int requestedSamples, int minValidSamples, bool hasHwC1, bool hasPioneerHwC1,
    const BalanceReadEvidence& readEvidence = {}) {
    BalanceAssessment result;
    result.readEvidence = readEvidence;
    result.compared.assign(input.size(), false);
    result.primaryCompared.assign(input.size(), false);
    result.speedFellBack.assign(input.size(), false);
    result.eccFellBack.assign(input.size(), false);
    result.previousRow.assign(input.size(), -1);
    result.timingPenalty.assign(input.size(), 0);
    if (requestedSamples <= 0 || minValidSamples <= 0) return result;
    // Keep coverage failures before filtering timings. A failed measured row
    // must stop recommendations at that speed even though it cannot be timed.
    for (const auto& r : input) {
        if (r.actualSpeed > 0 && r.validReads < minValidSamples &&
            (result.firstInsufficientReadSpeed == 0 || r.actualSpeed < result.firstInsufficientReadSpeed))
            result.firstInsufficientReadSpeed = r.actualSpeed;
    }
    // Absolute evidence applies across the scan even if its timing row was
    // rejected or a flat C1 trend could not qualify a relative comparison.
    if (hasHwC1) for (const auto& r:input) {
        if (r.hardwareVerified && r.hardwareActualSpeed>0 && r.hardwareSamples>0 &&
            ScanQuality::RateC1(r.c1Rate)==ScanQuality::C1Rating::Poor &&
            r.c1Rate>result.highestPoorC1) {
            result.highestPoorC1=r.c1Rate;
            result.poorC1Speed=r.hardwareActualSpeed;
        }
    }
    // Use the existing severity curve as a percentage of the points left.
    // A timing, coverage or C2 limit must not hide a failed read or mismatch.
    result.targetKeep=BalanceLossCap(readEvidence.worstPass.FailureRate());
    // Six planned settings leave five after the worst. Use the same scale
    // for every scan. Follow-up faults add weight, clean follow-ups add none.
    result.cumulativeKeep=BalanceLossCap(readEvidence.otherFailureRates/kOtherBalancePasses);
    // Setup faults have no complete count of successful commands. Charge one
    // grid location per fault, never a fabricated command failure percentage.
    const int otherFailures=readEvidence.failedReads-readEvidence.targetFailures;
    result.preparationKeep=BalanceLossCap(double(otherFailures)/requestedSamples);
    result.audioKeep=BalanceLossCap(double(readEvidence.mismatchSites)/requestedSamples);
    // Count affected addresses once, even when confirmation revisits them.
    // Also evaluate absolute pointer density in each pass, before speed,
    // timing or hardware filtering. Preserve the existing 35-point floor
    // for a returned read with errors. Actual failures can go below it.
    if (readEvidence.probePointers>0 || readEvidence.readCdC2Total>0) {
        const int sites=std::clamp(readEvidence.pointerSites,1,requestedSamples);
        result.pointerSiteCap=(std::max)(35,BalanceLossCap(double(sites)/requestedSamples));
        if (readEvidence.readCdC2Total>0 && !readEvidence.worstPointers.pointers) {
            // Aggregate-only evidence lacks a denominator. A single bitmap
            // holds 2,352 pointers at most. Bound the positive command count
            // without claiming that the commands hit different addresses.
            result.minimumPositiveReads=1+(readEvidence.readCdC2Total-1)/(8*C2_POINTER_BYTES);
            result.pointerRateCap=(std::max)(35,BalanceLossCap(double(result.minimumPositiveReads)/requestedSamples));
        } else {
            result.pointerRateCap=(std::max)(35,BalanceReadSignalScore(readEvidence.worstPointers.PointersPerRead()));
        }
        result.pointerCap=(std::min)(result.pointerSiteCap,result.pointerRateCap);
    }

    // Absolute, independently verified C2 warnings do not require a relative
    // C1 baseline or usable timing at the same request. They retain their own
    // hardware-phase speed. Pioneer E22 remains diagnostic-only.
    int c2Limit=0;
    if (!hasPioneerHwC1) {
        for (const auto& r : input) {
            if (!r.hardwareVerified || r.hardwareActualSpeed <= 0 || r.hardwareSamples <= 0 ||
                !std::isfinite(r.secondStageRate) || r.secondStageRate <= 0.5) continue;
            if (result.firstC2WarningSpeed == 0 || r.hardwareActualSpeed < result.firstC2WarningSpeed)
                result.firstC2WarningSpeed = r.hardwareActualSpeed;
            // A 32x warning must also block its matching 31x timing row.
            const int limit=r.MatchingHardware() ? (std::min)(r.hardwareActualSpeed,r.actualSpeed) : r.hardwareActualSpeed;
            if (!c2Limit || limit<c2Limit) c2Limit=limit;
        }
    }
    std::vector<size_t> rows;
    std::vector<size_t> distinct;
    for (size_t i=0; i<input.size(); ++i) {
        const auto& r = input[i];
        if (r.redundant || r.actualSpeed <= 0 || r.validReads < minValidSamples ||
            !std::isfinite(r.readTimeMs) || r.readTimeMs <= 0.001 ||
            !std::isfinite(r.jitterCV) || !std::isfinite(r.stabilityRatio) ||
            !std::isfinite(r.readErrorSignal) || !std::isfinite(r.sustainedDelay)) continue;
        rows.push_back(i);
        if (std::none_of(distinct.begin(),distinct.end(),[&](size_t prior){return r.SameSpeed(input[prior]);}))
            distinct.push_back(i);
    }
    if (distinct.size() < 2) return result;
    std::stable_sort(rows.begin(), rows.end(), [&](size_t left, size_t right) {
        return input[left].SpeedKB() < input[right].SpeedKB();
    });
    const int NUM_SPEEDS = static_cast<int>(rows.size());
    std::vector<int> speeds, validReadSamplesPerSpeed, hwSamplesPerSpeed;
    std::vector<double> avgReadTimeMs, jitterCoeffVar, avgStabilityRatio,
        avgReadErrorSignalPerSpeed, hwC1PerSpeed, hwSecondStagePerSpeed;
    std::vector<bool> stabilityMeasured;
    for (size_t i : rows) {
        const auto& r=input[i];
        result.compared[i]=true;
        speeds.push_back(r.actualSpeed);
        validReadSamplesPerSpeed.push_back(r.validReads);
        const bool hwUsable=r.UsableHardware();
        hwSamplesPerSpeed.push_back(hwUsable ? r.hardwareSamples : 0);
        avgReadTimeMs.push_back(r.readTimeMs);
        jitterCoeffVar.push_back(r.jitterCV);
        avgStabilityRatio.push_back(r.stabilityRatio);
        stabilityMeasured.push_back(r.stabilityMeasured);
        avgReadErrorSignalPerSpeed.push_back(r.readErrorSignal);
        hwC1PerSpeed.push_back(hwUsable ? r.c1Rate : 0.0);
        hwSecondStagePerSpeed.push_back(hwUsable ? r.secondStageRate : 0.0);
    }
    auto speedKB=[&](int i){return input[rows[i]].SpeedKB();};
    auto sameSpeed=[&](int a,int b){return input[rows[a]].SameSpeed(input[rows[b]]);};
    auto coverageCapForSpeed = [&](double maximumKB) {
        std::vector<int> coverage;
        for (const auto& r : input)
            if (r.actualSpeed > 0 && r.SpeedKB() <= maximumKB) coverage.push_back(r.validReads);
        return BalanceCoverageCap(coverage, requestedSamples, 0, static_cast<int>(coverage.size())-1);
    };
    int balanceScore = 0;
	const int baselineIdx = 0;
    // A rounded 16x label can represent speeds above the audio ceiling.
    // Use the entire measured range, with the same allowance as mode limits.
    auto inAudioRange=[&](int i) {
        const auto& row=input[rows[i]];
        return row.TimingInAudioRange();
    };
    int errorCeilingIdx=0;
    while (errorCeilingIdx+1<NUM_SPEEDS && inAudioRange(errorCeilingIdx+1)) ++errorCeilingIdx;
    // A high drive floor may require the lowest two distinct settings.
    if (sameSpeed(errorCeilingIdx,baselineIdx)) {
        while (errorCeilingIdx+1<NUM_SPEEDS && sameSpeed(errorCeilingIdx,baselineIdx)) ++errorCeilingIdx;
        while (errorCeilingIdx+1<NUM_SPEEDS && sameSpeed(errorCeilingIdx+1,errorCeilingIdx)) ++errorCeilingIdx;
    }
    result.primaryWithinAudioRange=inAudioRange(errorCeilingIdx);

	// Detect speed fallback: if a higher speed step has read times that
	// match or exceed a much lower speed, the drive silently fell back.
	// Mark those steps so they don't confuse error or scaling analysis.
	std::vector<bool> speedFellBack(NUM_SPEEDS, false);
	for (int s = 2; s < NUM_SPEEDS; s++) {
		if (avgReadTimeMs[s] > 0.001 && avgReadTimeMs[s - 2] > 0.001) {
			// If read time at speed[s] is >= speed[s-2], it fell back
			if (avgReadTimeMs[s] >= avgReadTimeMs[s - 2] * 0.95 &&
				avgReadTimeMs[s - 1] < avgReadTimeMs[s - 2] * 0.85) {
				speedFellBack[s] = true;
			}
		}
	}

    // Choose an error source independently for each range. Neither an
    // excluded row nor hardware outside the range can qualify its baseline.
    auto eligibleHardware=[&](int i,bool primary) {
        return hwSamplesPerSpeed[i] && !speedFellBack[i] &&
            (!primary || !result.primaryWithinAudioRange || input[rows[i]].HardwareInAudioRange());
    };
    constexpr double HW_C2_NOISE_FLOOR = 5.0;
    enum class HardwareSignal { None, C1, C2Only };
    auto hardwareSignal=[&](int ceiling,bool primary) {
        if (!hasHwC1 || !eligibleHardware(baselineIdx,primary)) return HardwareSignal::None;
        double minC1=hwC1PerSpeed[baselineIdx],maxC1=minC1;
        double minC2=hwSecondStagePerSpeed[baselineIdx],maxC2=minC2;
        bool distinctSpeed=false;
        for (int i=baselineIdx+1;i<=ceiling;++i) {
            if (!eligibleHardware(i,primary)) continue;
            distinctSpeed |= !sameSpeed(i,baselineIdx);
            minC1=(std::min)(minC1,hwC1PerSpeed[i]);
            maxC1=(std::max)(maxC1,hwC1PerSpeed[i]);
            minC2=(std::min)(minC2,hwSecondStagePerSpeed[i]);
            maxC2=(std::max)(maxC2,hwSecondStagePerSpeed[i]);
        }
        // Opposing changes in two different counters must not cancel out.
        if (!distinctSpeed) return HardwareSignal::None;
        if (maxC1-minC1>=0.5) return HardwareSignal::C1;
        if (!hasPioneerHwC1 && maxC2>=HW_C2_NOISE_FLOOR && maxC2-minC2>=0.5 &&
            maxC2>hwSecondStagePerSpeed[baselineIdx]) return HardwareSignal::C2Only;
        return HardwareSignal::None;
    };

	// Error sub-score, factored out so it can be evaluated over two speed
	// ranges: the audio-relevant ceiling (<=16x) for the primary score, and
	// the full sweep (incl. 24/32/40x) for the secondary "full-speed" score.
	// 'ceilIdx' is the highest speed index that contributes to the score.
	auto ComputeErrorScore = [&](int ceilIdx,bool useHardware,bool primary) -> int {
		if (ceilIdx <= baselineIdx)
			return coverageCapForSpeed(speedKB(ceilIdx));
		int errorScore = 0;

		if (useHardware) {
			int secondStageScore = 100;

			// LiteOn's second-stage counter is a C2 measurement and can contribute
			// to this advisory physical-balance score. Pioneer reports raw E22 in
			// the same response slot; Q-Check keeps E22 diagnostic-only, so Disc
			// Balance must not run it through C2 thresholds or let it change the
			// score, suggested speed, or copy guidance.
			if (!hasPioneerHwC1) {
				double hwC2Baseline = std::max(hwSecondStagePerSpeed[baselineIdx], 1.0);
				double peakHwC2Ratio = 0.0;
				double peakHwC2Abs = 0.0;
				for (int s = baselineIdx + 1; s <= ceilIdx; s++) {
					if (!eligibleHardware(s,primary)) continue;
					peakHwC2Abs = std::max(peakHwC2Abs, hwSecondStagePerSpeed[s]);
					double ratio = hwSecondStagePerSpeed[s] / hwC2Baseline;
					peakHwC2Ratio = std::max(peakHwC2Ratio, ratio);
				}

				if (peakHwC2Abs >= HW_C2_NOISE_FLOOR && peakHwC2Ratio > 1.0) {
					secondStageScore = ContinuousScore(peakHwC2Ratio, {
						{1.0, 100}, {4.0, 90}, {10.0, 70}, {25.0, 45}, {60.0, 15}, {120.0, 0}
						});
				}
			}

			// C2 activity may tighten the error cap but never erase a C1 penalty.
			double hwBaseline = std::max(hwC1PerSpeed[baselineIdx], 1.0);
			double peakHwRatio = 0.0;
			for (int s = baselineIdx + 1; s <= ceilIdx; s++) {
				if (!eligibleHardware(s,primary)) continue;
				double ratio = hwC1PerSpeed[s] / hwBaseline;
				if (ratio > peakHwRatio) peakHwRatio = ratio;
			}

			errorScore = ContinuousScore(peakHwRatio, {
				{1.0, 100}, {4.0, 100}, {8.0, 80}, {16.0, 55}, {32.0, 30}, {64.0, 0}
				});

			// C1 trend detection (only within the scored range). Also widened:
			// the first-half vs second-half climb has to be substantial before it
			// caps the score, since some climb is expected.
            std::vector<double> active;
            for (int i=baselineIdx;i<=ceilIdx;++i)
                if (eligibleHardware(i,primary)) active.push_back(hwC1PerSpeed[i]);
            if (active.size()>=4) {
                const int lowN=static_cast<int>(active.size()/2);
                const int highN=static_cast<int>(active.size())-lowN;
                const double lowSum=std::accumulate(active.begin(),active.begin()+lowN,0.0);
                const double highSum=std::accumulate(active.begin()+lowN,active.end(),0.0);
				double lowAvg = lowN > 0 ? lowSum / lowN : 0.0;
				double highAvg = highN > 0 ? highSum / highN : 0.0;
				double trendRatio = (lowAvg > 0.1 && highN > 0) ? highAvg / lowAvg : 0.0;

				if (lowN > 0 && highN > 0) {
					int trendCap = ContinuousScore(trendRatio, {
						{1.0, 100}, {3.0, 90}, {6.0, 65}, {12.0, 35}, {24.0, 0}
						});
					errorScore = std::min(errorScore, trendCap);
				}
			}
			errorScore = std::min(errorScore, secondStageScore);
		}
		else {
			// READ CD/timing path (no usable hardware ECC speed comparison).
			// This composite contains C2 pointer counts when supported plus explicit
			// unstable-read penalties; it is a balance signal, not a claim of
			// measured C2 or copy corruption.
			double baseline = std::max(avgReadErrorSignalPerSpeed[baselineIdx], 1.0);
			double peakReadErrorRatio = 0.0;
			for (int s = baselineIdx + 1; s <= ceilIdx; s++) {
				if (speedFellBack[s]) continue;
				double ratio = avgReadErrorSignalPerSpeed[s] / baseline;
				if (ratio > peakReadErrorRatio) peakReadErrorRatio = ratio;
			}

			errorScore = BalanceReadSignalScore(peakReadErrorRatio);
		}
		// Relative ratios can hide absolute failures when every speed fails at a
		// similar rate. Cap the error score by successful-read coverage.
		const int coverageCap = coverageCapForSpeed(speedKB(ceilIdx));
		return std::min(errorScore, coverageCap);
	};

    // A qualifying vendor trend can only tighten the read-based score.
    // Keep both scores so the report and recommendation can use the evidence
    // even when the other source sets the numeric limit.
    auto selectErrorScore=[&](int ceiling,bool primary,bool& useHardware,int& readScore,
                              std::optional<int>& hardwareScore) {
        readScore=ComputeErrorScore(ceiling,false,primary);
        if (hardwareSignal(ceiling,primary)==HardwareSignal::None) return readScore;
        hardwareScore=ComputeErrorScore(ceiling,true,primary);
        useHardware=*hardwareScore<=readScore;
        return std::min(readScore,*hardwareScore);
    };
    const int errorScore=selectErrorScore(errorCeilingIdx,true,result.usingHwEcc,
        result.primaryReadScore,result.primaryHardwareScore);
    const int wider=selectErrorScore(NUM_SPEEDS-1,false,result.fullUsingHwEcc,
        result.widerReadScore,result.widerHardwareScore);
    result.widerLimitedByPrimary=wider>errorScore;
    const int errorScoreFull=(std::min)(wider,errorScore);
    result.primaryCoverageCap=coverageCapForSpeed(speedKB(errorCeilingIdx));
    result.widerCoverageCap=coverageCapForSpeed(speedKB(NUM_SPEEDS-1));
    for (int i=baselineIdx;i<=errorCeilingIdx;++i)
        if (!speedFellBack[i] && (!result.usingHwEcc || eligibleHardware(i,true)))
            result.primaryErrorRequests.push_back(input[rows[i]].requestedSpeed);

	// ECC-specific fallback: if HW errors spike at speed[s-1] but drop to
	// near-zero at speed[s], the drive likely couldn't sustain that speed
	// during the ECC scan and silently fell back to a lower speed.
	// This complements timing-based detection — the two sweeps use
	// different disc regions and the drive may behave differently.
	std::vector<bool> eccFellBack(NUM_SPEEDS, false);
	if (result.widerHardwareScore.has_value()) {
		for (int s = 1; s < NUM_SPEEDS; s++) {
			if (speedFellBack[s-1] || speedFellBack[s] || !hwSamplesPerSpeed[s-1] || !hwSamplesPerSpeed[s])
				continue;
			double prevErrors = hwC1PerSpeed[s - 1]
				+ (hasPioneerHwC1 ? 0.0 : hwSecondStagePerSpeed[s - 1]);
			double curErrors = hwC1PerSpeed[s]
				+ (hasPioneerHwC1 ? 0.0 : hwSecondStagePerSpeed[s]);
			// Previous speed had significant errors but this speed dropped
			// to near-zero — strong sign the drive fell back for the scan
			if (prevErrors > 20.0 && curErrors < 1.0) {
				eccFellBack[s] = true;
			}
		}
	}

	// A fractional loss of 0.10 leaves a sub-score of 90. Keep the existing
	// severe-event caps, but also resolve changes between their thresholds.
	auto scoreAfterLoss = [](double loss) {
		return static_cast<int>(std::lround(100.0 * (1.0 - std::clamp(loss, 0.0, 1.0))));
	};
	// A large baseline CV can hide substantial increases below a doubling.
	double baselineCV = std::max(jitterCoeffVar[baselineIdx], 0.01);
	constexpr double zeroJitterScoreRatio = 32.0;
	auto jitterAt = [&](int s) {
		const int relative = ContinuousScore(jitterCoeffVar[s]/baselineCV, {
			{1.0, 100}, {2.0, 100}, {4.0, 75}, {8.0, 50}, {16.0, 25}, {zeroJitterScoreRatio, 0}
		});
		return std::min(relative, scoreAfterLoss(jitterCoeffVar[s] - baselineCV));
	};
	int jitterScore=100;
	for (int s=baselineIdx+1;s<NUM_SPEEDS;++s)
		jitterScore=std::min(jitterScore,jitterAt(s));

	// Read stability includes both speed-dependent and sustained variation.
	// Timing alone cannot distinguish disc, drive and host effects.
	int stabilityBaselineIdx = baselineIdx;
	while (stabilityBaselineIdx < NUM_SPEEDS && !stabilityMeasured[stabilityBaselineIdx])
		stabilityBaselineIdx++;
	const bool stabilityAvailable = stabilityBaselineIdx < NUM_SPEEDS;
	double baselineStability = stabilityAvailable
		? std::max(avgStabilityRatio[stabilityBaselineIdx], 1.001) : 1.001;
	double peakStabilityRatio = 0.0;
	for (int s = stabilityBaselineIdx + 1; stabilityAvailable && s < NUM_SPEEDS; s++) {
		if (!stabilityMeasured[s]) continue;
		double ratio = avgStabilityRatio[s] / baselineStability;
		if (ratio > peakStabilityRatio) peakStabilityRatio = ratio;
	}

	int stabilityScore = stabilityAvailable ? ContinuousScore(peakStabilityRatio, {
		{1.0, 100}, {1.5, 100}, {2.5, 75}, {4.0, 50}, {8.0, 25}, {16.0, 0}
		}) : 100;

	// Include the lowest speed too. Repeated delays at every setting can
	// otherwise cancel out when compared against the baseline.
	if (stabilityAvailable) {
		double maxStability = 0.0;
		for (int s = 0; s < NUM_SPEEDS; s++) {
			if (!stabilityMeasured[s]) continue;
			maxStability = std::max(maxStability, avgStabilityRatio[s]);
			stabilityScore = std::min(stabilityScore, scoreAfterLoss(input[rows[s]].sustainedDelay));
		}
		int absoluteStabilityCap = ContinuousScore(maxStability, {
			{1.0, 100}, {3.0, 75}, {5.0, 50}, {10.0, 25}, {20.0, 0}
			});
		stabilityScore = std::min(stabilityScore, absoluteStabilityCap);
	}

	const int ceilingIdx = NUM_SPEEDS - 1;

	// Adjacent plateaus and regressions describe timing, not their cause.
	int scalingScore = 100;
	int scalingPenalties = 0;
	std::vector<int> timingPenalty(NUM_SPEEDS, 0);
	for (int s = baselineIdx + 1; s <= ceilingIdx; s++) {
		int prev = (s == baselineIdx + 1) ? baselineIdx : s - 1;
		if (avgReadTimeMs[s] < 0.001 || avgReadTimeMs[prev] < 0.001) continue;

		double timeRatio = avgReadTimeMs[s] / avgReadTimeMs[prev];

		if (sameSpeed(s,prev) && timeRatio <= 1.15) continue;
		if (timeRatio >= 1.0) {
			// Regression: higher speed is actually slower (or equal)
			scalingPenalties += 2;
			timingPenalty[s] = 2;
		}
		else if (timeRatio > 0.95) {
			// Plateau: < 5% improvement despite a speed step increase
			scalingPenalties += 1;
			timingPenalty[s] = 1;
		}
	}

	// Compare observed timing gain with ideal inverse-speed scaling.
	const double actualBaselineSpeed = speedKB(baselineIdx);

	int throttlePenalties = 0;
	for (int s = baselineIdx + 1; s <= ceilingIdx; s++) {
		if (avgReadTimeMs[s] < 0.001 || avgReadTimeMs[baselineIdx] < 0.001)
			continue;

		// Expected time ratio if speed scaling were perfect
		double expectedRatio = actualBaselineSpeed / speedKB(s);
		// Actual time ratio
		double actualRatio = avgReadTimeMs[s] / avgReadTimeMs[baselineIdx];

		// Credit the fraction of expected throughput actually delivered, with
		// 5% headroom for small timing/readback differences. Only distinct
		// speeds establish a throughput comparison.
		if (!sameSpeed(s,baselineIdx))
			scalingScore = std::min(scalingScore, scoreAfterLoss(1.0 - 1.05 * expectedRatio / actualRatio));

		// Retain the cap for multiple large shortfalls.
		if (actualRatio > expectedRatio * 1.5)
			throttlePenalties++;
	}
	if (throttlePenalties >= 2 && scalingScore > 75) scalingScore = 75;
	if (throttlePenalties >= 3 && scalingScore > 50) scalingScore = 50;

	if (scalingPenalties == 0)      scalingScore = std::min(scalingScore, 100);
	else if (scalingPenalties == 1) scalingScore = std::min(scalingScore, 75);
	else if (scalingPenalties == 2) scalingScore = std::min(scalingScore, 50);
	else if (scalingPenalties <= 4) scalingScore = std::min(scalingScore, 25);
	else                            scalingScore = 0;

	// Both ranges share the same three timing measurements.
	int primaryScores[] = { stabilityScore, scalingScore, jitterScore };
	std::sort(std::begin(primaryScores), std::end(primaryScores));
	int worst = primaryScores[0];
	int secondWorst = primaryScores[1];

	// Blend worst and second-worst of the primary trio to soften a single
	// noisy metric.
	int blendedBase = (worst * 7 + secondWorst * 3) / 10;
	blendedBase = std::min(blendedBase, worst + 10);

	// This is a heuristic penalty. The timing measures share the same reads.
	int degradedCount = 0;
	for (int sc : primaryScores) {
		if (sc < 75) degradedCount++;
	}
	int concordancePenalty = (degradedCount >= 2) ? (degradedCount - 1) * 5 : 0;

    // The floor belongs only to the relative score. In particular, a 100%
    // failed pass must still be able to reduce both results to zero.
    result.worstTiming=worst;
    result.nextTiming=secondWorst;
    result.timingBase=blendedBase;
    // Preserve the observed slowdown even when that pass cannot enter
    // the timing comparison. Existing absolute error limits still apply.
    result.adjustedTiming=static_cast<int>(std::lround(blendedBase*(1-readEvidence.SpeedLossRms())));
    result.agreementPenalty=concordancePenalty;
    result.primaryCap=std::min(result.AbsoluteLimit(),std::max(35,errorScore));
    result.widerCap=std::min(result.AbsoluteLimit(),std::max(35,errorScoreFull));
    balanceScore=result.ApplyReadDeductions(result.primaryCap).finalScore;
    const int balanceScoreFull=result.ApplyReadDeductions(result.widerCap).finalScore;

	// Determine the highest request that passes the independent speed checks.
	// Walk up from baseline; stop at the first speed with a regression,
	// plateau, fallback, or significant error/stability increase.
	auto blocksRecommendation = [&](int speed) {
		return (c2Limit > 0 && speed >= c2Limit) ||
			(result.firstInsufficientReadSpeed > 0 && speed >= result.firstInsufficientReadSpeed);
	};
	int safeSpeedIdx = blocksRecommendation(speeds[baselineIdx]) ? -1 : baselineIdx;
	for (int s = baselineIdx + 1; safeSpeedIdx >= 0 && s < NUM_SPEEDS; s++) {
		if (blocksRecommendation(speeds[s])) break;
		if (!jitterAt(s)) break;
		if (speedFellBack[s] || eccFellBack[s]) break;

		// Check for timing regression or plateau
		int prev = (s == baselineIdx + 1) ? baselineIdx : s - 1;
		if (avgReadTimeMs[s] > 0.001 && avgReadTimeMs[prev] > 0.001) {
			double timeRatio = avgReadTimeMs[s] / avgReadTimeMs[prev];
			if (!sameSpeed(s,prev) ? timeRatio >= 0.95 : timeRatio > 1.15) break;

			// Also check against expected scaling from baseline
			if (avgReadTimeMs[baselineIdx] > 0.001) {
				double expectedRatio = actualBaselineSpeed / speedKB(s);
				double actualRatio = avgReadTimeMs[s] / avgReadTimeMs[baselineIdx];
				if (actualRatio > expectedRatio * 1.5) break;  // throttled
			}
		}

		// Check for stability degradation
		if (!stabilityMeasured[s] || !stabilityMeasured[baselineIdx]) break;
		if (avgStabilityRatio[s] > 2.0 * avgStabilityRatio[baselineIdx])
			break;

		// Check for ECC error spike (if available)
		if (result.widerHardwareScore.has_value()) {
			double baseC1 = std::max(hwC1PerSpeed[baselineIdx], 1.0);
			if (hwSamplesPerSpeed[s] == 0) break;
			if (hwC1PerSpeed[s] / baseC1 > 3.0) break;
		}

		safeSpeedIdx = s;
	}
	int safeSpeed = safeSpeedIdx >= 0
		? std::min(speeds[safeSpeedIdx], input[rows[safeSpeedIdx]].requestedSpeed) : 0;

    result.available = true;
    result.partial = rows.size()+std::count_if(input.begin(),input.end(),
        [](const auto& row){return row.redundant;}) != input.size();
    result.stabilityAvailable = stabilityAvailable;
    result.maximumMeasuredSpeed = speeds.back();
    result.primaryMaximumSpeed = speeds[errorCeilingIdx];
    result.haveFullScore = errorCeilingIdx+1<NUM_SPEEDS;
    result.score = balanceScore;
    result.fullScore = balanceScoreFull;
    result.errorScore = errorScore;
    result.fullErrorScore = errorScoreFull;
    result.jitterScore = jitterScore;
    result.stabilityScore = stabilityScore;
    result.scalingScore = scalingScore;
    result.suggestedSpeed = safeSpeed;
    result.suggestedActualSpeed = safeSpeedIdx>=0 ? speeds[safeSpeedIdx] : 0;
    result.recommendationAvailable = safeSpeed > 0;
    if (result.recommendationAvailable) {
        // Preserve the original input row through filtering and speed sorting.
        result.suggestedRow=static_cast<int>(rows[safeSpeedIdx]);
        result.testedRequest=input[result.suggestedRow].requestedSpeed;
    }
    // Safety checks remain independent of the score and the source that set it.
    if (result.highestPoorC1>0)
        result.recommendationLimitation="target C1 reached the POOR range";
    else if (readEvidence.mismatchSites>0)
        result.recommendationLimitation="audio bytes differed";
    else if (readEvidence.probePointers>0)
        result.recommendationLimitation="preliminary C2 evidence needs confirmation";
    if (result.recommendationLimitation || readEvidence.HasUncorrectable() ||
        readEvidence.failedReads>0 || readEvidence.startupC2Total>0 ||
        readEvidence.readCdC2Total>0 || readEvidence.unratedTargetC2Total>0) {
        result.WithholdRecommendation();
    }
    for (size_t i=0; i<rows.size(); ++i) {
        result.primaryCompared[rows[i]] = i <= static_cast<size_t>(errorCeilingIdx);
        // The final vendor pass can cross 16x even when its timing row does not.
        const int index=static_cast<int>(i);
        if (result.fullUsingHwEcc && eligibleHardware(index,false) && !eligibleHardware(index,true))
            result.haveFullScore=true;
        result.speedFellBack[rows[i]] = speedFellBack[i];
        result.eccFellBack[rows[i]] = eccFellBack[i];
        result.timingPenalty[rows[i]] = timingPenalty[i];
        if (i > 0) result.previousRow[rows[i]] = static_cast<int>(rows[i-1]);
    }
    return result;
}
inline void PrintBalanceReadDeductions(std::ostream& out,const BalanceAssessment& a,
                                       const char* label,int cap) {
    if (!a.available || !a.HasReadDeductions()) return;
    const auto steps=a.ApplyReadDeductions(cap);
    out<<"  "<<label<<" read deductions: "<<steps.before;
    if (a.targetKeep<100)
        out<<" -> "<<steps.afterWorst<<" (worst pass)";
    if (a.cumulativeKeep<100) {
        const int more=a.readEvidence.targetFailures-a.readEvidence.worstPass.failed;
        out<<" -> "<<steps.afterTargets<<" ("<<more<<(more==1 ? " more failed read)" : " more failed reads)");
    }
    if (a.preparationKeep<100)
        out<<" -> "<<steps.afterPreparation<<" (preparation/probe failures)";
    if (a.audioKeep<100)
        out<<" -> "<<steps.finalScore<<" (audio mismatch at "<<a.readEvidence.mismatchSites
           <<(a.readEvidence.mismatchSites==1 ? " LBA)" : " LBAs)");
    out<<"\n";
}
inline void PrintBalanceCalculation(std::ostream& out, const BalanceAssessment& a, bool showWider,
                                    const BalanceLocations& locations={}) {
    if (!a.available) return;
    out<<"\nScore calculation (points out of 100)\n"
       <<"  Timing = min("<<a.worstTiming+10<<", floor((7 x "<<a.worstTiming<<" + 3 x "
       <<a.nextTiming<<") / 10)) = "<<a.timingBase<<"\n";
    if (!a.readEvidence.speedDrops.empty()) {
        for (const auto& drop:a.readEvidence.speedDrops)
            out<<"  "<<drop.request<<"x at "<<locations(drop.at)<<": "<<drop.beforeKB<<" -> "<<drop.afterKB
               <<" kB/s, excess loss "<<100*drop.Loss()<<"% (5% allowance)\n";
        out<<"  High-speed loss = RMS over "<<kHighSpeedPasses<<" planned requests = "
           <<100*a.readEvidence.SpeedLossRms()<<"%\n"
           <<"  Adjusted timing = round("<<a.timingBase<<" x (1 - loss)) = "<<a.adjustedTiming<<"\n";
    }
    if (a.agreementPenalty)
        out<<"  Multiple timing scores below 75 cost "<<a.agreementPenalty<<" points.\n";
    if (a.targetKeep<100) {
        const auto& evidence=a.readEvidence;
        const auto& pass=evidence.worstPass;
        out<<"  Worst pass: "<<pass.failed<<"/"<<pass.attempted<<" reads failed ("
           <<evidence.worstPhase<<", request "<<evidence.worstRequest<<"x)";
        if (pass.failureBasis) out<<" | fixed basis "<<pass.failureBasis;
        out<<" | keep "<<a.targetKeep<<"%\n";
        if (a.cumulativeKeep<100)
            out<<"  Other sample failures: "<<evidence.targetFailures-pass.failed
               <<" | sum of other failure fractions "<<evidence.otherFailureRates
               <<" / "<<kOtherBalancePasses<<" | keep "<<a.cumulativeKeep<<"%\n";
    }
    if (a.preparationKeep<100)
        out<<"  Preparation and probe failures: "<<a.readEvidence.failedReads-a.readEvidence.targetFailures
           <<" | keep "<<a.preparationKeep<<"%\n";
    if (a.audioKeep<100)
        out<<"  Distinct audio mismatch LBAs: "<<a.readEvidence.mismatchSites<<" | keep "<<a.audioKeep<<"%\n";
    if (a.HasReadDeductions())
        out<<"  Apply each percentage to the remaining points, rounding to nearest with a minimum loss of one point until zero.\n";
    if (a.pointerCap<100) {
        const auto& evidence=a.readEvidence;
        if (evidence.pointerSites)
            out<<"  C2 addresses: "<<evidence.pointerSites<<" distinct | site limit "<<a.pointerSiteCap<<"\n";
        if (a.minimumPositiveReads)
            out<<"  Aggregate C2 implies at least "<<a.minimumPositiveReads<<" positive reads | limit "<<a.pointerRateCap<<"\n";
        if (evidence.worstPointers.pointers) {
            const auto& pass=evidence.worstPointers;
            out<<"  Peak C2 density: "<<pass.pointers<<" pointers / "<<pass.attempted-pass.failed
               <<" successful reads ("<<evidence.pointerPhase<<", request "<<evidence.pointerRequest
               <<"x) | rate limit "<<a.pointerRateCap<<"\n";
        }
        out<<"  C2 limit across both scores: "<<a.pointerCap<<"\n";
    }
    if (a.highestPoorC1>0) out<<"  POOR target C1 | limit "<<a.poorC1Cap<<"\n";
    auto sources=[&](const char* label,int read,const std::optional<int>& hardware) {
        if (hardware) out<<"  "<<label<<" read score "<<read<<"  |  hardware score "<<*hardware
                        <<"  |  lower score "<<std::min(read,*hardware)<<"\n";
    };
    sources("Primary",a.primaryReadScore,a.primaryHardwareScore);
    if (showWider) sources("Wider",a.widerReadScore,a.widerHardwareScore);
    auto range=[&](const char* label,int signal,int coverage,int cap,int score) {
        out<<"  "<<label<<" relative score "<<signal<<"  |  coverage limit "<<coverage
           <<"  |  applied limit "<<cap<<"\n"
           <<"  "<<label<<(a.HasReadDeductions() ? " before read deductions" : " score")
           <<" = max(0, min("<<a.adjustedTiming<<", "<<cap<<") - "
           <<a.agreementPenalty<<") = "<<a.ApplyReadDeductions(cap).before<<"\n";
        if (a.HasReadDeductions()) {
            PrintBalanceReadDeductions(out,a,label,cap);
            out<<"  "<<label<<" score = "<<score<<"\n";
        }
    };
    range("Primary",a.errorScore,a.primaryCoverageCap,a.primaryCap,a.score);
    if (showWider) range("Wider",a.fullErrorScore,a.widerCoverageCap,a.widerCap,a.fullScore);
    if (a.errorScore<35 || (showWider && a.fullErrorScore<35))
        out<<"  Relative errors and C2 have a 35-point floor. Read deductions can lower the final score further.\n";
}
inline std::string BalanceExtractionGuidance(const BalanceAssessment& assessment) {
    if (assessment.readEvidence.HasUncorrectable())
        return "Uncorrectable data observed - use recovery and verify independently";
    if (assessment.readEvidence.failedReads>0)
        return "Caution - failed read attempts observed; use secure extraction and verify independently";
    if (assessment.readEvidence.mismatchSites>0)
        return "Caution - audio bytes differed. Verify with secure extraction";
    if (assessment.highestPoorC1>0)
        return "Caution - POOR target C1. Verify with secure extraction";
    if (assessment.readEvidence.probePointers>0)
        return "Caution - preliminary C2 pointers observed. Verify with secure extraction";
    if (assessment.readEvidence.unratedTargetC2Total>0)
        return "Caution - hardware C2 corrections reported in an unrated pass; verify independently";
    if (assessment.readEvidence.readCdC2Total>0)
        return "Caution - READ CD C2 pointers reported; verify with secure extraction";
    if (assessment.firstC2WarningSpeed>0)
        return "Caution - C2 corrections at ~"+std::to_string(assessment.firstC2WarningSpeed)+"x";
    if(assessment.readEvidence.startupC2Total>0)
        return "Caution - startup C2 corrections reported. Verify independently";
    if (assessment.firstInsufficientReadSpeed>0)
        return "Caution - insufficient readable samples at ~"+std::to_string(assessment.firstInsufficientReadSpeed)+"x";
    if (assessment.recommendationLimitation)
        return "Caution - use secure extraction and verify independently";
    return assessment.score>=75 ? "No additional warning from mechanical score; verify the rip"
        : "Caution - use the suggested setting and verify the rip";
}

inline void PrintBalanceRipRecommendation(std::ostream& out,const BalanceAssessment& assessment,bool outerRate=false) {
    const auto flags=out.flags();
    out<<std::dec;
    if (assessment.readEvidence.failedReads>0)
        out<<"  Failed read attempts: "<<assessment.readEvidence.failedReads<<" (including retries and follow-up).\n";
    if (assessment.readEvidence.HasUncorrectable()) {
        out<<"  Suggested rip setting: NOT ESTABLISHED - uncorrectable data observed.\n"
            <<"  Use Secure/Paranoid recovery and independently verify the recovered audio.\n";
        if (assessment.readEvidence.hardwareCuTotal>0)
            out<<"  Hardware CU observed: "<<assessment.readEvidence.hardwareCuTotal<<".\n";
        if (assessment.readEvidence.pioneerUncorrectableBytes>0)
            out<<"  Pioneer CD Check uncorrectable bytes: "<<assessment.readEvidence.pioneerUncorrectableBytes
                <<" (worst observed window).\n";
        out.flags(flags);
        return;
    }
    if (assessment.readEvidence.unratedTargetC2Total>0) {
        out<<"  Suggested rip setting: NOT ESTABLISHED - hardware C2 corrections reported in an unrated pass.\n"
            <<"  Target C2 corrections in unrated passes: "<<assessment.readEvidence.unratedTargetC2Total<<".\n"
            <<"  A missing rate or speed does not erase these errors; verify with secure extraction.\n";
        out.flags(flags);return;
    }
    if(assessment.readEvidence.readCdC2Total>0) {
        out<<"  Suggested rip setting: NOT ESTABLISHED - READ CD C2 pointers need independent confirmation.\n"
            <<"  READ CD C2 pointers reported across successful reads: "<<assessment.readEvidence.readCdC2Total
            <<" (includes repeats and the timing re-test).\n"
            <<"  Use secure extraction and independently verify the recovered audio.\n";
        out.flags(flags);return;
    }
    if(assessment.readEvidence.startupC2Total>0) {
        out<<"  Suggested rip setting: NOT ESTABLISHED - startup C2 corrections need independent confirmation.\n"
            <<"  Startup C2 corrections: "<<assessment.readEvidence.startupC2Total<<"; retained separately from target counts.\n";
        if(assessment.firstC2WarningSpeed>0)out<<"  Target C2 corrections also reported at ~"<<assessment.firstC2WarningSpeed<<"x.\n";
        out.flags(flags);return;
    }
    if (assessment.readEvidence.failedReads>0) {
        out<<"  Suggested rip setting: NOT ESTABLISHED - failed read attempts need independent confirmation.\n"
            <<"  Use secure extraction and independently verify the recovered audio.\n";
        out.flags(flags);return;
    }
    if (assessment.recommendationAvailable && assessment.testedRequest>assessment.suggestedSpeed)
        out<<"  Suggested rip setting: request at most "<<assessment.suggestedSpeed
            <<"x. Tested request "<<assessment.testedRequest<<(outerRate ? "x had outer equivalent ~" : "x ran at ~")
            <<assessment.suggestedActualSpeed<<"x. Verify the readback when ripping.\n";
    else if (assessment.recommendationAvailable)
        out<<"  Suggested rip setting: request "<<assessment.suggestedSpeed
            <<(outerRate ? "x (outer equivalent ~" : "x (drive-reported speed ~")<<assessment.suggestedActualSpeed<<"x).\n";
    else if (assessment.recommendationLimitation)
        out<<"  Suggested rip setting: NOT ESTABLISHED - "<<assessment.recommendationLimitation<<".\n";
    else if (assessment.firstInsufficientReadSpeed>0)
        out<<"  Suggested rip setting: NOT ESTABLISHED - no usable measured speed below the read-coverage limit.\n";
    else out<<"  Suggested rip setting: NOT ESTABLISHED - no lower measured speed passed the C2 correction limit.\n";
    if (assessment.recommendationAvailable)
        out<<"  Manual setting only. OptiScan Copy and Rip Tracks automatically use the drive minimum.\n";
    if (assessment.firstInsufficientReadSpeed>0)
        out<<"  Insufficient readable samples at ~"<<assessment.firstInsufficientReadSpeed
            <<"x; this limits the recommendation even when that timing row was excluded.\n";
    if (assessment.firstC2WarningSpeed>0)
        out<<"  Hardware C2 corrections at ~"<<assessment.firstC2WarningSpeed
            <<"x; this limits the recommendation independently of the mechanical score.\n";
    out.flags(flags);
}
} // namespace Diagnostics
