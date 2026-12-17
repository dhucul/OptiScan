#pragma once
#include "DiagnosticAssessment.h"
#include "HardwareSweep.h"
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
    double FailurePenalty() const {
        const int attempts = successfulReads + failedReads;
        return attempts > 0 ? 100.0 * failedReads / attempts : 0.0;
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

struct BalanceReadEvidence {
    long long hardwareCuTotal = 0;
    int pioneerUncorrectableBytes = 0;
    long long startupC2Total = 0;
    long long readCdC2Total = 0;
    long long unratedTargetC2Total = 0;
    int failedReads = 0; // Includes failed repeats and the timing re-test, regardless of speed readback.
    bool HasUncorrectable() const { return hardwareCuTotal>0 || pioneerUncorrectableBytes>0; }
};

// Rate/speed qualification controls comparisons, not whether positive error
// evidence survives. Pioneer E22 must never enter these LiteOn C2/CU fields.
inline void AccumulateBalanceHardwareEvidence(BalanceReadEvidence& evidence,
    const HardwareSweepPass& pass, bool secondStageIsC2) {
    if (!secondStageIsC2) return;
    evidence.startupC2Total += pass.startup.secondStage;
    if (pass.cuMeasured) evidence.hardwareCuTotal += pass.cuTotal + pass.startup.cu;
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

// This is the production balance policy, shared with regression tests. Unknown
// speed rows never enter a comparison or recommendation. Known-speed failures
// still constrain coverage even if they supplied too few timings to compare.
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
        if (r.actualSpeed <= 0 || r.validReads < minValidSamples ||
            !std::isfinite(r.readTimeMs) || r.readTimeMs <= 0.001 ||
            !std::isfinite(r.jitterCV) || !std::isfinite(r.stabilityRatio) ||
            !std::isfinite(r.readErrorSignal)) continue;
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
        return row.timing.Stable() ? row.timing.maximumKB<=BalanceSpeedLimitKB(16) : row.actualSpeed<=16;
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
			// unstable/failed-read penalties; it is a balance signal, not a claim of
			// measured C2 or copy corruption.
			double baseline = std::max(avgReadErrorSignalPerSpeed[baselineIdx], 1.0);
			double peakReadErrorRatio = 0.0;
			for (int s = baselineIdx + 1; s <= ceilIdx; s++) {
				if (speedFellBack[s]) continue;
				double ratio = avgReadErrorSignalPerSpeed[s] / baseline;
				if (ratio > peakReadErrorRatio) peakReadErrorRatio = ratio;
			}

			errorScore = ContinuousScore(peakReadErrorRatio, {
				{1.0, 100}, {3.0, 100}, {6.0, 80}, {15.0, 55}, {40.0, 25}, {80.0, 0}
				});
		}
		// Relative ratios can hide absolute failures when every speed fails at a
		// similar rate. Cap the error score by successful-read coverage.
		const int coverageCap = coverageCapForSpeed(speedKB(ceilIdx));
		return std::min(errorScore, coverageCap);
	};

    // A C2-only change can tighten the read-based cap, but crossing
    // the noise floor must never remove a stronger READ CD penalty.
    auto selectErrorScore=[&](int ceiling,bool primary,bool& useHardware) {
        const auto signal=hardwareSignal(ceiling,primary);
        useHardware=signal!=HardwareSignal::None;
        const int score=ComputeErrorScore(ceiling,useHardware,primary);
        if (signal==HardwareSignal::C2Only) {
            const int readScore=ComputeErrorScore(ceiling,false,primary);
            if (readScore<score) {
                useHardware=false;
                return readScore;
            }
        }
        return score;
    };
    const int errorScore=selectErrorScore(errorCeilingIdx,true,result.usingHwEcc);
    const int wider=selectErrorScore(NUM_SPEEDS-1,false,result.fullUsingHwEcc);
    result.widerLimitedByPrimary=wider>errorScore;
    const int errorScoreFull=(std::min)(wider,errorScore);
    for (int i=baselineIdx;i<=errorCeilingIdx;++i)
        if (!speedFellBack[i] && (!result.usingHwEcc || eligibleHardware(i,true)))
            result.primaryErrorRequests.push_back(input[rows[i]].requestedSpeed);

	// ECC-specific fallback: if HW errors spike at speed[s-1] but drop to
	// near-zero at speed[s], the drive likely couldn't sustain that speed
	// during the ECC scan and silently fell back to a lower speed.
	// This complements timing-based detection — the two sweeps use
	// different disc regions and the drive may behave differently.
	std::vector<bool> eccFellBack(NUM_SPEEDS, false);
	if (result.fullUsingHwEcc) {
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

	// Jitter score
	double baselineCV = std::max(jitterCoeffVar[baselineIdx], 0.01);
	constexpr double zeroJitterScoreRatio = 32.0;
	auto jitterAt = [&](int s) {
		return ContinuousScore(jitterCoeffVar[s]/baselineCV, {
			{1.0, 100}, {2.0, 100}, {4.0, 75}, {8.0, 50}, {16.0, 25}, {zeroJitterScoreRatio, 0}
		});
	};
	int jitterScore=100;
	for (int s=baselineIdx+1;s<NUM_SPEEDS;++s)
		jitterScore=std::min(jitterScore,jitterAt(s));

	// Read stability score: per-sector worst/best ratio increase with speed.
	// This directly measures wobble — a balanced disc reads the same sector
	// in the same time regardless of attempt, while wobble causes the servo
	// to hunt, producing large read-time spread for individual sectors.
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

	// Also check absolute stability at top speed — cap score based on
	// raw worst/best ratio regardless of baseline comparison.
	if (stabilityAvailable) {
		double maxStability = 0.0;
		for (int s = 0; s < NUM_SPEEDS; s++)
			if (stabilityMeasured[s]) maxStability = std::max(maxStability, avgStabilityRatio[s]);
		int absoluteStabilityCap = ContinuousScore(maxStability, {
			{1.0, 100}, {3.0, 75}, {5.0, 50}, {10.0, 25}, {20.0, 0}
			});
		stabilityScore = std::min(stabilityScore, absoluteStabilityCap);
	}

	const int ceilingIdx = NUM_SPEEDS - 1;

	// Speed scaling score: detect when the drive fails to go faster at higher
	// speed settings.  Wobble causes the servo to struggle, so the drive
	// plateaus or even regresses — read times stop decreasing or increase.
	// Compare adjacent speed pairs between baseline and ceiling only.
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

	// After collecting avgReadTimeMs[], detect if the drive throttled.
	// If the requested speed doubled but read time barely changed, the drive
	// refused to go faster — a strong wobble indicator.

	const double actualBaselineSpeed = speedKB(baselineIdx);

	int throttlePenalties = 0;
	for (int s = baselineIdx + 1; s <= ceilingIdx; s++) {
		if (avgReadTimeMs[s] < 0.001 || avgReadTimeMs[baselineIdx] < 0.001)
			continue;

		// Expected time ratio if speed scaling were perfect
		double expectedRatio = actualBaselineSpeed / speedKB(s);
		// Actual time ratio
		double actualRatio = avgReadTimeMs[s] / avgReadTimeMs[baselineIdx];

		// If actual is more than 1.5× the expected, drive is throttling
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

	// Final score: concordance-adjusted combination, weighted toward the
	// signals that actually track wobble.
	//
	// Rationale (B): the scored error axis (C1 plus LiteOn C2 or the READ CD
	// balance signal) climbs with speed on essentially
	// every disc through a given drive, so it's a weak wobble discriminator and
	// a strong false-positive source. Stability (per-sector servo hunting) and
	// scaling (drive failing to speed up / falling back) are the signals that
	// genuinely separate a warped disc from a flat one. So the verdict is driven
	// by the worst of {stability, scaling, jitter}; the error axis can pull the
	// score down only when it is severe, and is otherwise capped to an advisory
	// nudge. AccurateRip (external, in dBpoweramp) remains the real correctness
	// gate — this score only advises on physical disc condition.

	// Primary signals: the wobble-specific trio.
	int primaryScores[] = { stabilityScore, scalingScore, jitterScore };
	std::sort(std::begin(primaryScores), std::end(primaryScores));
	int worst = primaryScores[0];
	int secondWorst = primaryScores[1];

	// Blend worst and second-worst of the primary trio to soften a single
	// noisy metric.
	int blendedBase = (worst * 7 + secondWorst * 3) / 10;
	blendedBase = std::min(blendedBase, worst + 10);

	// Concordance penalty: only among the primary wobble signals. Each
	// additional degraded primary signal (<75) adds confidence the wobble is
	// real rather than measurement noise.
	int degradedCount = 0;
	for (int sc : primaryScores) {
		if (sc < 75) degradedCount++;
	}
	int concordancePenalty = (degradedCount >= 2) ? (degradedCount - 1) * 5 : 0;

	// Apply the error-axis cap, then the concordance penalty. The error axis
	// only matters when it's clearly bad: a mild error climb (errScore >= 60)
	// is treated as normal drive behavior and ignored for the verdict. Below
	// that it caps the score, preserving severity down to a floor of 35. A low
	// errScore means the disc errors at a speed in the scored range. The 35
	// floor keeps "error alone" from reaching the deepest POOR scores, which
	// still require a primary wobble signal (stability/scaling/jitter) to agree.
	// AccurateRip (external, in dBpoweramp) remains the real correctness gate.
	auto FinalizeScore = [&](int errScore) -> int {
		int blended = blendedBase;
		if (errScore < 60) {
			int errorCap = std::max(35, errScore);
			blended = std::min(blended, errorCap);
		}
		return std::max(0, blended - concordancePenalty);
	};

	// Primary score: error axis limited to audio-relevant speeds (<=16x). This
	// is the value returned to the caller and used for the rip recommendation.
	balanceScore = FinalizeScore(errorScore);
	// Secondary score: error axis includes the full speed sweep (24/32/40x).
	// Reported alongside the primary score as a mechanical-health view; it does
	// not change the audio rip recommendation.
	int balanceScoreFull = FinalizeScore(errorScoreFull);

	// Determine the highest speed that showed no wobble degradation.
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
		if (result.fullUsingHwEcc) {
			double baseC1 = std::max(hwC1PerSpeed[baselineIdx], 1.0);
			if (hwSamplesPerSpeed[s] == 0) break;
			if (hwC1PerSpeed[s] / baseC1 > 3.0) break;
		}

		safeSpeedIdx = s;
	}
	int safeSpeed = safeSpeedIdx >= 0
		? std::min(speeds[safeSpeedIdx], input[rows[safeSpeedIdx]].requestedSpeed) : 0;

    result.available = true;
    result.partial = rows.size() != input.size();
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
    // Positive uncorrectable observations survive partial/unrated passes.
    // Keep the mechanical score, but do not recommend an extraction speed.
    if (readEvidence.HasUncorrectable() || readEvidence.failedReads>0 || readEvidence.startupC2Total>0 ||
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
inline std::string BalanceExtractionGuidance(const BalanceAssessment& assessment) {
    if (assessment.readEvidence.HasUncorrectable())
        return "Uncorrectable data observed - use recovery and verify independently";
    if (assessment.readEvidence.failedReads>0)
        return "Caution - failed read attempts observed; use secure extraction and verify independently";
    if (assessment.readEvidence.unratedTargetC2Total>0)
        return "Caution - hardware C2 observed in an unrated pass; verify independently";
    if (assessment.readEvidence.readCdC2Total>0)
        return "Caution - READ CD C2 observed; verify with secure extraction";
    if (assessment.firstC2WarningSpeed>0)
        return "Caution - C2 warning at ~"+std::to_string(assessment.firstC2WarningSpeed)+"x";
    if(assessment.readEvidence.startupC2Total>0)
        return "Caution - startup C2 observed; independent confirmation needed";
    if (assessment.firstInsufficientReadSpeed>0)
        return "Caution - insufficient readable samples at ~"+std::to_string(assessment.firstInsufficientReadSpeed)+"x";
    if (assessment.recommendationLimitation)
        return "Caution - use secure extraction and verify independently";
    return assessment.score>=75 ? "No additional warning from mechanical score; verify the rip"
        : "Caution - use the suggested setting and verify the rip";
}

inline void PrintBalanceRipRecommendation(std::ostream& out,const BalanceAssessment& assessment) {
    const auto flags=out.flags();
    out<<std::dec;
    if (assessment.readEvidence.failedReads>0)
        out<<"  Failed read attempts: "<<assessment.readEvidence.failedReads
            <<" (includes repeats and the timing re-test; successful retries do not erase failures).\n";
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
        out<<"  Suggested rip setting: NOT ESTABLISHED - hardware C2 observed in an unrated pass.\n"
            <<"  Target C2 raw count in unrated passes: "<<assessment.readEvidence.unratedTargetC2Total<<".\n"
            <<"  A missing rate or speed does not erase these errors; verify with secure extraction.\n";
        out.flags(flags);return;
    }
    if(assessment.readEvidence.readCdC2Total>0) {
        out<<"  Suggested rip setting: NOT ESTABLISHED - READ CD C2 activity needs independent confirmation.\n"
            <<"  READ CD C2 observed across successful reads: "<<assessment.readEvidence.readCdC2Total
            <<" (includes repeats and the timing re-test).\n"
            <<"  Use secure extraction and independently verify the recovered audio.\n";
        out.flags(flags);return;
    }
    if(assessment.readEvidence.startupC2Total>0) {
        out<<"  Suggested rip setting: NOT ESTABLISHED - startup C2 activity needs independent confirmation.\n"
            <<"  Startup C2 raw count: "<<assessment.readEvidence.startupC2Total<<"; retained separately from target counts.\n";
        if(assessment.firstC2WarningSpeed>0)out<<"  Target C2 warning also observed at ~"<<assessment.firstC2WarningSpeed<<"x.\n";
        out.flags(flags);return;
    }
    if (assessment.readEvidence.failedReads>0) {
        out<<"  Suggested rip setting: NOT ESTABLISHED - failed read attempts need independent confirmation.\n"
            <<"  Use secure extraction and independently verify the recovered audio.\n";
        out.flags(flags);return;
    }
    if (assessment.recommendationAvailable)
        out<<"  For tools with manual speed selection. OptiScan Copy and Rip Tracks automatically use the drive minimum.\n";
    if (assessment.recommendationAvailable && assessment.testedRequest>assessment.suggestedSpeed)
        out<<"  Suggested rip setting: request at most "<<assessment.suggestedSpeed
            <<"x. Tested request "<<assessment.testedRequest<<"x ran at ~"
            <<assessment.suggestedActualSpeed<<"x. Verify the readback when ripping.\n";
    else if (assessment.recommendationAvailable)
        out<<"  Suggested rip setting: request "<<assessment.suggestedSpeed
            <<"x (drive-reported speed ~"<<assessment.suggestedActualSpeed<<"x).\n"
            <<"  Lower requested settings may run at the same drive speed.\n";
    else if (assessment.recommendationLimitation)
        out<<"  Suggested rip setting: NOT ESTABLISHED - "<<assessment.recommendationLimitation<<".\n";
    else if (assessment.firstInsufficientReadSpeed>0)
        out<<"  Suggested rip setting: NOT ESTABLISHED - no usable measured speed below the read-coverage limit.\n";
    else out<<"  Suggested rip setting: NOT ESTABLISHED - no lower measured speed passed the C2 warning limit.\n";
    if (assessment.firstInsufficientReadSpeed>0)
        out<<"  Insufficient readable samples at ~"<<assessment.firstInsufficientReadSpeed
            <<"x; this limits the recommendation even when that timing row was excluded.\n";
    if (assessment.firstC2WarningSpeed>0)
        out<<"  Hardware C2 warning at ~"<<assessment.firstC2WarningSpeed
            <<"x; this limits the recommendation independently of the mechanical score.\n";
    out.flags(flags);
}
} // namespace Diagnostics
