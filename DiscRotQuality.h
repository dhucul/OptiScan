#pragma once
#include "ScanResults.h"
#include "DiscRotReadConsistency.h"
#include <algorithm>
#include <ostream>

namespace DiscRot {
inline constexpr const char* kCaveat =
    "Error patterns are heuristic observations, not a diagnosis of chemical disc rot, "
    "pitting or remaining life. Scratches, dirt and drive behaviour can produce similar results.";

inline void RecordQualityEvidence(const QCheckResult& scan, bool complete, DiscRotAnalysis& result) {
    result.qualityScanMethod = scan.scanMethod;
    result.qualityStartup=scan.startup;
    result.qualityStartupCacheCleared=scan.startupCacheCleared;
    result.qualitySamples = scan.samples;
    result.qualityCoverage = AudioScanCoverage(scan);
    result.qualityScanComplete = complete && result.qualityCoverage.Complete();
    result.qualityCountersRecorded = !scan.samples.empty();
    const bool pioneer = scan.scanMethod.find("Pioneer") != std::string::npos;
    result.qualityCuMeasured = !pioneer && scan.cuMeasured && result.qualityCountersRecorded;
    const bool countersActive = std::any_of(scan.samples.begin(), scan.samples.end(),
        [](const QCheckSample& sample) {
            return sample.c1 > 0 || sample.c2 > 0 || sample.cu > 0 || sample.pioneerE22 > 0;
        });
    // Raw counts and measured coverage survive a failed phase. Completion and
    // decoder activity gate rates/ratings, never whether observations are kept.
    result.c1 = ScanQuality::SummarizeC1(C1Intervals(scan.samples),
        result.qualityScanComplete && !scan.c1Unverified && countersActive);
    result.c1RequestedSectors = scan.totalSectors;
    // Retain observed failures even when a later poll fails or a later pass is clean.
    const bool hasC2 = result.qualityCountersRecorded && !pioneer;
    result.qualityC2Count = hasC2 ? scan.totalC2 : 0;
    result.qualityCUCount = hasC2 && result.qualityCuMeasured ? scan.totalCU : 0;
    result.pioneerQualityScanRun = pioneer && result.qualityCountersRecorded;
    result.pioneerE22Total = result.pioneerQualityScanRun ? scan.totalPioneerE22 : 0;
    result.pioneerE22Rating = "NOT RATED";
    result.pioneerE22AvgPerSecond = 0;
    result.pioneerE22Peak = result.pioneerQualityScanRun ? scan.maxPioneerE22PerSecond : 0;
    result.pioneerE22Observations = {};
    if (result.pioneerQualityScanRun) {
        result.pioneerE22Observations = ScanQuality::BuildObservedCounterGraph(
            QCheckCounterIntervals(scan.samples,&QCheckSample::pioneerE22),
            scan.graphStartLba,scan.graphSectors ? scan.graphSectors : scan.totalSectors,60,result.c1.RateAvailable());
        if (result.c1.RateAvailable()) {
            result.pioneerE22AvgPerSecond = scan.avgPioneerE22PerSecond;
            result.pioneerE22Rating = RatePioneerE22(result.pioneerE22Total,
                result.pioneerE22AvgPerSecond,scan.peaks);
        }
    }
}

inline bool QualityPhaseLimited(const DiscRotAnalysis& result) {
    return result.qualityRecheck.limited ||
        (result.qualityCoverage.requested && (!result.qualityScanComplete || !result.c1.RateAvailable()));
}

inline bool HasRecoveredReadFailure(const DiscRotAnalysis& result) {
    return result.recoveredReadFailures > 0 || result.consistencyRecoveredReadFailures > 0;
}

inline bool HasConfirmedFailure(const DiscRotAnalysis& result) {
    return result.targetFailures > 0 || result.totalReadFailures > 0 || result.verificationReadFailures > 0 || result.consistencyReadFailures > 0 ||
        result.qualityCUCount > 0 || result.qualityRecheck.cu > 0 || result.qualityProbe.cu > 0 ||
        HasPioneerCdCheckLoss(result);
}

// Completeness is independent of observed errors and of display strings.
// Derive it from current evidence so refinalizing cannot retain a stale state.
inline bool HasLimitedReadConfidence(const DiscRotAnalysis& result) {
    return result.qualityProbe.incomplete || QualityPhaseLimited(result) || result.c2Unavailable || result.followUpLimited || result.totalRereadTests == 0 || result.consistencyUnverifiedSamples > 0 ||
        (result.pioneerDrive && !result.pioneerCdCheckRun);
}

inline const char* InstabilityStatus(const DiscRotAnalysis& result) {
    if (result.readInstability) return "YES";
    if (!result.totalRereadTests || result.consistencyUnverifiedSamples) return "UNKNOWN";
    return "NO";
}

inline void RecordPhase1Evidence(const Phase1SectorResult& sector, DiscRotAnalysis& result) {
    if (!sector.readable) ++result.totalReadFailures;
    if (sector.recoveredReadFailure) ++result.recoveredReadFailures;
    if (sector.verificationReadFailure) ++result.verificationReadFailures;
    if (sector.observedC2) ++result.phase1C2Sectors;
}

inline std::string AssessPatternRisk(const DiscRotAnalysis& analysis) {
    int score = 0;
    if (analysis.edgeConcentration) score += 25;
    if (analysis.progressivePattern) score += 25;
    if (analysis.pinholePattern) score += 15;
    if (analysis.readInstability) score += 20;
    if (analysis.inconsistencyRate > 10.0) score += 15;
    if (analysis.maxC2InSingleSector >= 100) score += 20;
    else if (analysis.maxC2InSingleSector >= 50) score += 10;
    if (score >= 75) return "CRITICAL";
    if (score >= 50) return "HIGH";
    if (score >= 30) return "MODERATE";
    if (score >= 10) return "LOW";
    return "NONE";
}

inline int RiskRank(const std::string& risk) {
    if (risk == "CRITICAL") return 4;
    if (risk == "HIGH") return 3;
    if (risk == "MODERATE") return 2;
    if (risk == "LOW") return 1;
    return 0;
}

inline DiscAdvice::Recommendation Advice(const DiscRotAnalysis& r) {
    if (r.qualityCUCount || r.qualityRecheck.cu || r.qualityProbe.cu || HasPioneerCdCheckLoss(r))
        return DiscAdvice::Uncorrectable;
    if (r.recurringFailures) return DiscAdvice::ReadFailures;
    if (r.recurringAudio) return DiscAdvice::AudioDisagreement;
    if (r.recurringC2 || r.qualityRecheck.reproducible) return DiscAdvice::RepeatedC2;
    // Several first-pass commands can fail transiently. Only a repeat at the
    // same address (above) or independent pattern evidence corroborates them.
    // Finalize itself raises the displayed risk to HIGH for a failed read.
    if (r.totalReadFailures &&
        (r.rotRiskLevel == "CRITICAL" || RiskRank(AssessPatternRisk(r)) >= RiskRank("HIGH")))
        return DiscAdvice::Replace("High preservation risk with unreadable primary audio sectors.");
    if (HasConfirmedFailure(r) || HasRecoveredReadFailure(r) || r.inconsistentSectors || r.targetMismatches)
        return DiscAdvice::CheckAudio;
    if (r.qualityC2Count || r.qualityProbe.c2 || r.qualityRecheck.c2 || r.targetC2 ||
        r.phase1C2Sectors || r.maxC2InSingleSector) return DiscAdvice::CheckC2;
    if (RiskRank(r.rotRiskLevel) >= RiskRank("HIGH"))
        return DiscAdvice::Test("Elevated error patterns need independent verification.");
    if (r.rawQErrors) return DiscAdvice::CheckQ;
    if (HasLimitedReadConfidence(r))
        return DiscAdvice::Test("The disc rot scan could not independently verify all read results.");
    if (RiskRank(r.rotRiskLevel) > RiskRank("NONE"))
        return DiscAdvice::Test("The disc rot scan found a pattern that needs independent verification.");
    return DiscAdvice::Clean;
}

inline void Finalize(DiscRotAnalysis& result) {
    auto atLeast = [&](const char* risk) {
        if (RiskRank(result.rotRiskLevel) < RiskRank(risk)) result.rotRiskLevel = risk;
    };
    if (result.rotRiskLevel.empty()) result.rotRiskLevel = "NONE";
    const bool corrections = result.qualityC2Count > 0 || result.qualityProbe.c2 > 0;
    const bool pointers = result.targetC2 > 0 || result.phase1C2Sectors > 0 || result.maxC2InSingleSector > 0;
    result.advice = Advice(result);
    if (HasConfirmedFailure(result)) {
        atLeast("HIGH");
        result.readabilityStatus = "READ FAILURE OR UNCORRECTABLE ERRORS OBSERVED";
        result.recommendation = "Back up immediately using secure extraction and independent verification. "
            "Failed reads or uncorrectable errors were observed; the physical cause is unconfirmed.";
    }
    else if (corrections || pointers) {
        atLeast("MODERATE");
        result.readabilityStatus = corrections && pointers ? "C2 CORRECTIONS AND POINTERS REPORTED" :
            corrections ? "C2 CORRECTIONS REPORTED" : "C2 POINTERS REPORTED";
        result.recommendation = "Back up promptly and verify the extraction independently. "
            "Matching rereads do not erase the original warning. The cause remains unknown.";
    }
    else if (result.inconsistentSectors > 0 || result.targetMismatches > 0) {
        atLeast("LOW");
        result.readabilityStatus = "INCONSISTENT READS OBSERVED";
        result.recommendation = "Back up promptly using secure extraction and independent verification. "
            "Some rereads differed; the cause is unconfirmed.";
    }
    else if (HasRecoveredReadFailure(result)) {
        atLeast("LOW");
        result.readabilityStatus = "RECOVERED READ FAILURES OBSERVED";
        result.recommendation = "Some reads failed but succeeded on retry. Make a verified backup.";
    }
    else {
        result.readabilityStatus = HasLimitedReadConfidence(result) ? "INCOMPLETE - READ CONFIDENCE LIMITED" : "NO READ PROBLEMS OBSERVED";
        if (RiskRank(result.rotRiskLevel) >= 2)
            result.recommendation = "Elevated error patterns were observed. Back up promptly and verify independently; the cause is unconfirmed.";
        else if (result.rotRiskLevel == "LOW")
            result.recommendation = "Minor error patterns were observed. Make a verified backup and monitor changes.";
        else
            result.recommendation = "No degradation pattern was detected in measured data. This does not establish a healthy disc or predict remaining life.";
    }

    if (result.c2Unavailable)
        result.recommendation += " READ CD C2 unavailable. Audio-only coverage cannot exclude C2 activity.";
    if (result.followUpLimited)
        result.recommendation += " Cache eviction or distinct confirmation speeds could not be established.";
    if (result.totalRereadTests == 0 || result.consistencyUnverifiedSamples > 0)
        result.recommendation += " Independent rereads were not established for all samples; matching cached data cannot prove consistency.";
    if (result.pioneerDrive && !result.pioneerCdCheckRun)
        result.recommendation += result.pioneerCdCheckPartial
            ? " Pioneer CD Check coverage was incomplete; recorded evidence is retained. Verify any rip independently."
            : " Pioneer CU/E32 was not measured; verify any rip independently.";
}

inline void PrintReadEvidence(std::ostream& out, const DiscRotAnalysis& result, const char* prefix = "") {
    out << prefix << "Read assessment: " << result.readabilityStatus << '\n'
        << prefix << "Read confidence: " << (HasLimitedReadConfidence(result) ? "LIMITED" : "REQUIRED READ CHECKS AVAILABLE") << '\n'
        << prefix << "Phase 1 failed primary reads (after any retry): " << result.totalReadFailures << '\n'
        << prefix << "Phase 1 initial failures recovered on retry: " << result.recoveredReadFailures << '\n'
        << prefix << "Phase 1 failed C2 verification reads: " << result.verificationReadFailures << '\n'
        << prefix << "Phase 1 sectors with C2 pointers: "
        << (result.c2Unavailable ? "NOT MEASURED (audio-only mode)" : std::to_string(result.phase1C2Sectors)) << '\n'
        << prefix << "Reread samples with failed reads: " << result.consistencyReadFailures << '\n'
        << prefix << "Reread errors recovered on audio-only retry: " << result.consistencyRecoveredReadFailures << '\n'
        << prefix << "Reread samples without established cache eviction: " << result.consistencyUnverifiedSamples
        << " / " << result.totalRereadTests << '\n';
    auto printPhase = [&](const char* label, const DiscRotAnalysis::PhaseStats& stats) {
        out << prefix << label << " elapsed: " << stats.elapsedMs
            << " ms | audio sectors read for cache preparation: " << stats.cacheSectors << '\n';
    };
    if (result.totalRereadTests) {
        printPhase("Phase 1 primary", result.primary);
        printPhase("Phase 2 adaptive", result.adaptive);
        if (result.targeted) printPhase("Phase 3 confirmation", result.confirmation);
    }
    out << prefix << "Follow-up sectors including neighbors: " << result.targeted
        << " | persistent " << result.persistent << " | not reproduced " << result.transient
        << " | indeterminate " << result.indeterminate << '\n'
        << prefix << "Recurring issues by sector (may overlap): audio disagreement " << result.recurringAudio
        << " | read failures " << result.recurringFailures << " | C2 "
        << (result.c2Unavailable ? "NOT MEASURED" : std::to_string(result.recurringC2)) << '\n'
        << prefix << "Independent audio consensus: " << result.confirmedAudio << " / " << result.targeted
        << " | differing audio " << result.targetMismatches << " | read failures " << result.targetFailures << '\n'
        << prefix << "Follow-up sectors with C2 pointers: " << (result.c2Unavailable ? "NOT MEASURED" : std::to_string(result.targetC2)) << '\n'
        << prefix << "Follow-up requested/reported speeds: " << (result.followUpSpeeds.empty() ? "not needed" : result.followUpSpeeds) << '\n'
        << prefix << "Sampled raw Q CRC/address anomalies: " << result.rawQErrors << " / " << result.rawQChecked
        << " | unavailable " << result.rawQMissing << " | coincident audio/C2 issues " << result.correlatedQ << '\n'
        << prefix << "Q observations are diagnostic only and never increase the preservation risk.\n";
    result.qualityProbe.Print(out,prefix);
    if (result.qualityCoverage.requested)
        out << prefix << "Phase 0 coverage: " << result.qualityCoverage.Describe() << '\n';
    if (result.qualityCoverage.requested && !result.qualityCountersRecorded)
        out << prefix << "Phase 0 method: " << result.qualityScanMethod << " (no usable samples)\n";
    if (result.qualityCountersRecorded) {
        out << prefix << "Phase 0 method: " << result.qualityScanMethod
            << (result.qualityScanComplete ? " (complete)" : " (partial; positive error evidence retained)") << '\n';
        if (!result.c1.RateAvailable())
            out << prefix << "Phase 0 NOT RATED - coverage or counter reporting unverified.\n";
        if (result.qualityScanMethod.find("Pioneer") == std::string::npos) {
            out << prefix << "Phase 0 C2 corrections: " << result.qualityC2Count << '\n'
                << prefix << "Phase 0 uncorrectable errors (CU): ";
            if (result.qualityCuMeasured) out << result.qualityCUCount << '\n';
            else out << "NOT MEASURED\n";
        }
    }
    result.qualityRecheck.report.Print(out,prefix);
    out << prefix << kCaveat << '\n';
}
} // namespace DiscRot
