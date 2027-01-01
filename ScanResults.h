// ============================================================================
// ScanResults.h - Disc quality scanning results
// ============================================================================
#pragma once

#include "ErrorTypes.h"
#include "AnalysisTypes.h"
#include "ScanQualityRating.h"
#include "ScanTelemetry.h"
#include "DiagnosticHistory.h"
#include "QualityScanPreparation.h"
#include "LiteOnJitter.h"
#include "Cl99Servo.h"
#include "QuickC2.h"
#include <windows.h>
#include <vector>
#include <string>
#include <utility>
#include <sstream>

// Completion is required to establish a clean cross-check. Valid positive
// observations remain evidence even if a later command prevents completion.
template<class Result>
inline bool HasPioneerCdCheckLoss(const Result& result) {
	return (result.pioneerCdCheckRun || result.pioneerCdCheckPartial) &&
		result.pioneerCdCheckC2Bytes > 0;
}

template<class Source, class Target>
inline void CopyPioneerCdCheckEvidence(const Source& source, Target& target) {
	target.pioneerCdCheckRun = source.pioneerCdCheckRun;
	target.pioneerCdCheckPartial = source.pioneerCdCheckPartial;
	target.pioneerCdCheckC1Frames = source.pioneerCdCheckC1Frames;
	target.pioneerCdCheckC2Bytes = source.pioneerCdCheckC2Bytes;
}

template<class Result>
inline const char* PioneerCdCheckStatus(const Result& result) {
	if (HasPioneerCdCheckLoss(result))
		return result.pioneerCdCheckRun ? "DATA LOSS DETECTED by Pioneer CD Check"
			: "DATA LOSS DETECTED by Pioneer CD Check (partial scan; coverage incomplete)";
	if (result.pioneerCdCheckRun) return "No uncorrectable data reported by completed Pioneer CD Check";
	if (result.pioneerCdCheckPartial) return "INCOMPLETE - no uncorrectable data in recorded windows; remaining coverage unknown";
	return "NOT MEASURED - Pioneer CD Check unavailable or incomplete";
}

// ── Shared peak / confidence block ──────────────────────────────────────────
// Every scan mode that rates a disc from a per-time-slice error series carries
// this block, so the rules stay identical between them. Raw peaks are still
// kept for graphs; sustained and average rates use the same descriptive bands.
// scanSpeedX supplies measurement context, not proof of a peak's cause.
struct ScanPeakContext {
	int scanSpeedX = 0;                     // Speed the scan actually ran at

	// False when no contiguous group of kDefaultMinRunSamples was recorded, so
	// "held for N consecutive slices" cannot be evaluated at all. Both series
	// come from the same samples, so one flag covers C1 and E22. Every tier
	// judged from a sustained level must come back Unrated when this is false.
	bool sustainedMeasurable = false;

	// C1 / BLER series
	int  sustainedC1PerSecond = 0;          // Level held >= kDefaultMinRunSamples
	int  p95C1PerSecond = 0;
	int  peakC1RunLength = 0;
	bool peakC1Transient = false;

	// Pioneer E22 diagnostic series
	int  sustainedPioneerE22PerSecond = 0;
	int  peakPioneerE22RunLength = 0;
	bool peakPioneerE22Transient = false;
	bool pioneerE22PeakTracksC1 = false;    // Peaks at the same slice as C1

	ScanQuality::Confidence PeakConfidence() const {
		return ScanQuality::ConfidenceForSpeed(scanSpeedX);
	}
	bool PeaksAdmissible() const {
		return ScanQuality::PeakEvidenceAdmissible(PeakConfidence());
	}
};

// ── Counter sample from hardware quality scan ────────────────────────────
struct QCheckSample {
	DWORD lba = 0;          // Approximate LBA at this time slice
	int c1 = 0;             // Raw C1 (BLER) count; duration is supplied separately
	int c2 = 0;             // Verified C2 error count for this second
	int cu = 0;             // CU (uncorrectable) count for this second
	int pioneerE22 = 0;     // Pioneer vendor E22 diagnostic count, not counted as C2
	DWORD measuredSectors = 0; // Exact disc coverage of these counters; zero = unknown
	std::uint64_t elapsedMs = 0; // Elapsed wall time within this pass
    DWORD requestedSectors = 0; // Host-driven reads only. Never counts as confirmed coverage.
    DWORD TargetWidth() const { return measuredSectors ? measuredSectors : requestedSectors; }
};

// ── Per-track aggregation of C2 / CU events for the report ──────────────────
struct QCheckTrackErrors {
	int trackNumber = 0;
	int c2Count = 0;        // Sum of C2 errors observed in samples within this track
    int lastTrack = 0;
    std::string Label() const {
        if (!lastTrack || lastTrack==trackNumber) return std::to_string(trackNumber);
        return std::to_string(trackNumber)+"-"+std::to_string(lastTrack)+" [shared window]";
    }
	int cuCount = 0;        // Sum of CU errors observed in samples within this track
};

namespace Diagnostics { class BalanceLocations; }
struct QCheckResult;

// Capture the track clock while the original TOC is still available. The same
// lines go to the console, CSV comments and each balance speed's saved report.
struct C2VerificationReport {
    std::string text;
    void Build(const QCheckResult& scan, const Diagnostics::BalanceLocations& locations);
    void Print(std::ostream& out, const std::string& prefix, int requestX=0) const {
        if (text.empty()) return;
        out << prefix << '\n' << prefix << "C2 VERIFICATION";
        if (requestX>0) out << " (" << requestX << "x requested)";
        const std::string rule(48,'-');
        out << '\n' << prefix << rule << '\n';
        std::istringstream lines(text);
        for (std::string line; std::getline(lines,line);)
            out << prefix << (line.empty() ? "" : "  ") << line << '\n';
        out << prefix << rule << '\n';
    }
};

// ── Hardware quality scan result ────────────────────────────────────────────
// Populated by the hardware-driven quality scan using Plextor Q-Check
// (0xE9/0xEB), Pioneer (0x3B/0x3C), or LiteOn/MediaTek (0xDF/0xF3)
// vendor commands.  Aggregate CIRC decoder statistics per time slice.
struct QCheckResult {
    std::optional<DiscAdvice::Recommendation> hardwareAdvice;
	DiscRot::AudioRanges audioRanges;
	std::string discIdentity;
    Diagnostics::QualityProbe probe;
    bool backendUnavailable = false;
    bool speedDispatched = false;
    bool speedAccepted = false;
    bool primaryResetFailed = false, recheckResetFailed = false, partialReportReady = false;
    ScanQuality::C1Statistics recheckC1;
	int requestedSpeed = 0;
	Diagnostics::HardwareSpeedEvidence speed, recheckSpeed;
	Diagnostics::ScanThroughput throughput, recheckThroughput;
	Diagnostics::QualityStartupSummary startup, recheckStartup;
	bool startupCacheCleared=false, recheckStartupCacheCleared=false;
	bool supported = false;                    // True if a scan method was available
	std::string scanMethod;                    // E.g. "Plextor Q-Check (0xE9/0xEB)"
	DWORD totalSectors = 0;                    // Requested scan range length
	DWORD totalSeconds = 0;                    // Requested audio length, rounded up; not measured duration

	DWORD graphStartLba = 0;
	std::uint64_t graphSectors = 0;
	ScanQuality::C1Statistics c1;

	// Aggregate C1 statistics
	int totalC1 = 0;
	double avgC1PerSecond = 0.0;
	int maxC1PerSample = 0;
	int maxC1SampleIndex = -1;

	// Aggregate C2 statistics
	int totalC2 = 0;
	double avgC2PerSecond = 0.0;
	int maxC2PerSecond = 0;
	int maxC2SecondIndex = -1;

    // Only primary windows with C2 and a known extent can be requested again.
    // Keep verification coverage and rates separate from full audio coverage.
    DiscRot::AudioRanges recheckRanges;
    C2VerificationReport verification;
    DWORD recheckSectors = 0;
    size_t unlocatedC2Windows = 0;
    size_t silentRecheckRanges = 0;
    bool recheckSpeedStopped = false;
    bool TargetedRecheck() const { return recheckSectors && recheckSectors < totalSectors; }
	bool c2RecheckAttempted = false;
	bool c2RecheckCompleted = false;
	int c2RecheckTotalC1 = 0;
	int c2RecheckTotal = 0;
	int c2RecheckTotalCU = 0;
	double c2RecheckAvgC2PerSecond = 0.0;
	int c2RecheckMaxPerSecond = 0;
	int c2RecheckMaxSecondIndex = -1;
	std::vector<QCheckSample> c2RecheckSamples;
	std::vector<QCheckTrackErrors> c2RecheckErrorTracks;

	// Pioneer vendor E22 diagnostics.  These are intentionally separate
	// from C2 because Pioneer 0x3B/0x3C E22 does not match LiteOn/Plextor
	// C2 totals closely enough to drive the copy/no-copy decision.
	int totalPioneerE22 = 0;
	double avgPioneerE22PerSecond = 0.0;
	int maxPioneerE22PerSecond = 0;
	int maxPioneerE22SecondIndex = -1;

	// Aggregate CU statistics
	int totalCU = 0;
	int maxCUPerSecond = 0;

	// Whether the scan backend actually measures CU (uncorrectable) errors.
	// Plextor Q-Check and host-driven LiteOn report E32/CU. LiteOn F3 and the
	// Pioneer 0x3B/0x3C vendor scan does NOT — it only exposes C1 (BLER) and
	// the E22 second-stage counter, so its CU is always 0 by omission, not by
	// measurement. When false, the report must not present CU == 0 as a clean
	// bill of health (that would imply an uncorrectable check that never ran).
	bool cuMeasured = true;

	// Pioneer CD Check (0xE6) uncorrectable cross-check. The 0x3B/0x3C vendor
	// quality scan exposes no CU, so on Pioneer drives that implement the CD
	// Check protocol we run it over the same audio range to obtain a genuine
	// uncorrectable measurement. pioneerCdCheckRun is true only when the CD
	// Check completed with valid data (older Pioneer drives support it; the BDR-S13U
	// appears to have dropped it, in which case this stays false).
	bool pioneerCdCheckRun = false;
	bool pioneerCdCheckPartial = false; // valid observations from an incomplete cross-check
	int  pioneerCdCheckC1Frames = 0;   // worst-window C1 uncorrectable frame count
	int  pioneerCdCheckC2Bytes  = 0;   // worst-window C2 uncorrectable byte count (real data loss)
	// Per-second time-series data
	std::vector<QCheckSample> samples;

	// Tracks affected by C2 / CU errors, computed from samples + TOC after the
	// scan completes. Sorted by track number; entries with both counts == 0
	// are omitted.
	std::vector<QCheckTrackErrors> errorTracks;

	// Quality assessment
	std::string qualityRating;                 // EXCELLENT / GOOD / FAIR / POOR / BAD

	// Average C1 rate interpretation; total remains ungraded
	std::string averageC1Rating;                // EXCELLENT / GOOD / FAIR / POOR / NOT RATED

	// Sustained C1 observed-rate assessment. Driven by peaks.sustainedC1PerSecond,
	// separate from maxC1PerSample and the whole-scan average.
	std::string sustainedC1Rating;              // EXCELLENT / GOOD / FAIR / POOR / NOT RATED

	// Pioneer E22 diagnostic rating (diagnostic only — not a copy trigger)
	std::string pioneerE22Rating;              // Ideal / Good / Acceptable / Concerning / NOT RATED

	// Sustained-level statistics and scan-speed confidence shared with every
	// other scan mode.
	ScanPeakContext peaks;

	// Drive compatibility warning — zero C1 across entire disc suggests
	// the drive accepted the vendor scan command but does not actually
	// populate CIRC error statistics.  Not all drives that pass the
	// initial capability probe produce valid measurement data.
	bool c1Unverified = false;
};

// The primary cursor has already validated each interval against one
// selected audio extent. Never infer a sector count from a poll timestamp.
inline void PlanC2Recheck(QCheckResult& result) {
    result.recheckRanges.clear();
    result.recheckSectors=0;
    result.unlocatedC2Windows=0;
    for (const auto& sample : result.samples) {
        if (sample.c2<=0) continue;
        const auto width=sample.TargetWidth();
        const auto end=std::uint64_t{sample.lba}+width;
        if (!width || std::none_of(result.audioRanges.begin(),result.audioRanges.end(),
            [&](auto span) { return sample.lba>=span.first && end<=std::uint64_t{span.second}+1; })) {
            ++result.unlocatedC2Windows;
            continue;
        }
        const DWORD last=static_cast<DWORD>(end-1);
        auto& ranges=result.recheckRanges;
        if (!ranges.empty() && ranges.back().second+1==sample.lba)
            ranges.back().second=last;
        else
            ranges.emplace_back(sample.lba,last);
        result.recheckSectors+=width;
    }
}

// A second report for the same address adds no coverage. Preserve a
// higher error count once, even if the earlier report was zero.
inline int RetainHigherCounter(int& stored, int observed) {
    const int increase=(std::max)(stored,observed)-stored;
    stored+=increase;
    return increase;
}

inline void RetainRepeatedErrors(QCheckResult& result, DWORD at, int secondStage, int cu,
                                 bool pioneer, bool recheck) {
    auto& samples=recheck ? result.c2RecheckSamples : result.samples;
    if (samples.empty() || samples.back().lba!=at) return;
    auto& prior=samples.back();
    const int extra=RetainHigherCounter(pioneer ? prior.pioneerE22 : prior.c2,secondStage);
    const int extraCu=RetainHigherCounter(prior.cu,cu);
    auto& startup=recheck ? result.recheckStartup : result.startup;
    if (startup.Contains(at)) {
        startup.secondStage+=extra;
        startup.cu+=extraCu;
    }
    if (recheck) {
        result.c2RecheckTotal+=extra;
        result.c2RecheckTotalCU+=extraCu;
        if (prior.c2>result.c2RecheckMaxPerSecond) {
            result.c2RecheckMaxPerSecond=prior.c2;
            result.c2RecheckMaxSecondIndex=int(samples.size())-1;
        }
    } else {
        (pioneer ? result.totalPioneerE22 : result.totalC2)+=extra;
        result.totalCU+=extraCu;
    }
}

// Record the packet before checking speed or cancelling. A failed counter reset
// still delivers valid evidence, but the caller must stop polling that session.
inline bool RecordQualityPacket(QCheckResult& result, Diagnostics::QualityRangeCursor& cursor,
    DWORD at, DWORD sectors, int c1, int c2, int cu, bool recheck, bool resetFailed, DWORD requested=0) {
    if (cursor.sequence.Observe(at,sectors,c1,c2,cu,true) != Diagnostics::QualitySampleDecision::Accept)
        return false;
    QCheckSample sample;
    sample.lba=at;
    sample.measuredSectors=sectors;
    sample.requestedSectors=requested;
    sample.c1=c1;
    sample.c2=c2;
    sample.cu=cu;
    auto& timing = recheck ? result.recheckThroughput : result.throughput;
    timing.Observe(sectors,Diagnostics::ScanNowMs());
    sample.elapsedMs=timing.endMs-timing.startMs;
    (recheck ? result.recheckStartup : result.startup).Record(at,sectors,c1,c2,cu);
    if (recheck) {
        result.recheckResetFailed=resetFailed;
        result.c2RecheckSamples.push_back(sample);
        result.c2RecheckTotalC1+=c1;
        result.c2RecheckTotal+=c2;
        result.c2RecheckTotalCU+=cu;
        if (c2 > result.c2RecheckMaxPerSecond) {
            result.c2RecheckMaxPerSecond=c2;
            result.c2RecheckMaxSecondIndex=int(result.c2RecheckSamples.size())-1;
        }
    } else {
        result.primaryResetFailed=resetFailed;
        result.samples.push_back(sample);
        result.totalC1+=c1;
        result.totalC2+=c2;
        result.totalCU+=cu;
    }
    return true;
}

enum class QCheckC2Stability {
	NoActivity,
	Intermittent,
	Reproducible,
	DifferentWindows,
	LocationUnknown,
	Unrecoverable,
	RecheckIncomplete,
	RecheckCountersUnverified,
    OverlapUnverified,
    ConditionsUnverified,
	RecheckUnverified
};

// The scan backend can reach its terminal marker after skipping a reply.
// Count confirmed sectors independently of poll count and acquisition status.
struct QCheckCoverage {
	std::uint64_t requested = 0, covered = 0, gapStart = 0, gapEnd = 0;
	size_t gaps = 0, unknown = 0;
	bool Complete() const { return requested && covered == requested && !unknown && !gaps; }

	std::string Describe() const {
		std::ostringstream out;
		out << (Complete() ? "COMPLETE" : unknown ? "UNVERIFIED" : "INCOMPLETE")
			<< " (" << covered << "/" << requested << " sectors confirmed)";
		if (gaps) out << ", gaps " << gaps << ", first unverified LBA " << gapStart << "-" << gapEnd;
		if (unknown) out << ", samples of unknown duration " << unknown;
		return out.str();
	}
};

template<class Sample, class Iterator>
inline QCheckCoverage MeasureQCheckCoverage(Iterator begin, Iterator finish,
	std::uint32_t firstLba, std::uint64_t sectorCount, DWORD Sample::*width) {
	QCheckCoverage result;
	if (!sectorCount || sectorCount > 0x100000000ULL - firstLba) return result;
	result.requested = sectorCount;
	std::uint64_t next = firstLba;
	const auto end = next + sectorCount;
	auto gapBefore = [&](std::uint64_t at) {
		if (at > next && ++result.gaps == 1) {
			result.gapStart = next;
			result.gapEnd = at - 1;
		}
	};
	for (auto it=begin;it!=finish;++it) {
		const auto& s=*it;
		const auto sectors = s.*width;
		if (!sectors || s.lba < next || std::uint64_t{s.lba} + sectors > end) {
			++result.unknown;
			continue;
		}
		gapBefore(s.lba);
		next = std::uint64_t{s.lba} + sectors;
		result.covered += sectors;
	}
	gapBefore(end);
	return result;
}

template<class Sample>
inline QCheckCoverage MeasureQCheckCoverage(const std::vector<Sample>& samples,
	std::uint32_t firstLba, std::uint64_t sectorCount, DWORD Sample::*width) {
	return MeasureQCheckCoverage(samples.begin(),samples.end(),firstLba,sectorCount,width);
}

inline bool HasCompleteQCheckCoverage(const std::vector<QCheckSample>& samples,
	std::uint32_t firstLba, std::uint64_t sectorCount) {
	return MeasureQCheckCoverage(samples, firstLba, sectorCount, &QCheckSample::measuredSectors).Complete();
}

// Skip data gaps without changing the absolute LBA of an observation.
inline QCheckCoverage AudioScanCoverage(const QCheckResult& scan, bool recheck=false) {
	const auto& samples=recheck ? scan.c2RecheckSamples : scan.samples;
    const auto& ranges = recheck && !scan.recheckRanges.empty() ? scan.recheckRanges : scan.audioRanges;
    if (recheck && scan.recheckRanges.empty() && scan.unlocatedC2Windows) return {};
    if (ranges.empty())
		return MeasureQCheckCoverage(samples,scan.graphStartLba,
			scan.totalSectors ? scan.totalSectors : scan.graphSectors,&QCheckSample::measuredSectors);
	QCheckCoverage total;
	auto it=samples.begin();
	for (auto [first,last] : ranges) {
		const auto begin=it;
		while (it!=samples.end() && it->lba<=last) ++it;
		const auto part=MeasureQCheckCoverage(begin,it,first,
			std::uint64_t{last}-first+1,&QCheckSample::measuredSectors);
		if (!total.gaps && part.gaps) {
			total.gapStart=part.gapStart;
			total.gapEnd=part.gapEnd;
		}
		total.requested+=part.requested;
		total.covered+=part.covered;
		total.gaps+=part.gaps;
		total.unknown+=part.unknown;
	}
	total.unknown+=samples.end()-it;
	return total;
}

// A count belongs to the whole measured interval. An overlap localizes
// repeated activity to comparable windows, never to an individual sector.
inline QCheckC2Stability CompareQCheckC2Windows(const QCheckResult& result) {
	bool unknown = false;
	bool primarySeen = false, recheckSeen = false;
	auto next = [&](auto& it, const auto& end, bool& seen) {
		while (it != end) {
			if (it->c2 > 0) {
				seen = true;
				if (it->measuredSectors > 0) break;
				unknown = true;
			}
			++it;
		}
	};
	// Both passes are ordered by QualitySampleSequence. Check remaining
	// positives for unknown durations even after the other pass runs out.
	auto a = result.samples.begin();
	auto b = result.c2RecheckSamples.begin();
	for (;;) {
		next(a, result.samples.end(), primarySeen);
		next(b, result.c2RecheckSamples.end(), recheckSeen);
		if (a == result.samples.end() && b == result.c2RecheckSamples.end()) break;
		if (b == result.c2RecheckSamples.end() ||
			(a != result.samples.end() && std::uint64_t{a->lba} + a->measuredSectors <= b->lba))
			++a;
		else if (a == result.samples.end() || std::uint64_t{b->lba} + b->measuredSectors <= a->lba)
			++b;
		else
			return QCheckC2Stability::Reproducible;
	}
	return unknown || !primarySeen || !recheckSeen
		? QCheckC2Stability::LocationUnknown : QCheckC2Stability::DifferentWindows;
}

// The two diagnostic tools keep a separate record of targeted observations.
// Never include them in the primary scan rates or the balance speed trend.
struct C2RecheckEvidence {
    int c2=0, cu=0;
    bool reproducible=false;
    bool limited=false;
    int speedX=0;
    C2VerificationReport report;
    std::vector<QCheckSample> samples;
    void Capture(const QCheckResult& result, const Diagnostics::BalanceLocations& locations);
};

inline bool ComparableQCheckSpeeds(const QCheckResult& scan) {
    const auto& a=scan.speed;
    const auto& b=scan.recheckSpeed;
    return a.Stable() && b.Stable() && Diagnostics::WithinSpeedTolerance(
        (std::min)(a.minimumKB,b.minimumKB),(std::max)(a.maximumKB,b.maximumKB));
}

inline bool ComparableQCheckPasses(const QCheckResult& scan) {
    return scan.startupCacheCleared && scan.recheckStartupCacheCleared &&
        scan.c2RecheckCompleted && !scan.unlocatedC2Windows && !scan.primaryResetFailed &&
        ComparableQCheckSpeeds(scan) && AudioScanCoverage(scan).Complete() &&
        AudioScanCoverage(scan,true).Complete();
}

inline QCheckC2Stability ClassifyQCheckC2Stability(const QCheckResult& result) {
	// Positive evidence remains valid even if the verification pass was
	// interrupted or cache eviction was unverified. A zero-error recheck
	// establishes intermittency only with full coverage and fresh reads.
	if (result.c2RecheckTotalCU > 0)
		return QCheckC2Stability::Unrecoverable;
    if (result.c2RecheckTotal > 0) {
        const auto match=CompareQCheckC2Windows(result);
        return match==QCheckC2Stability::Reproducible && !ComparableQCheckPasses(result)
            ? QCheckC2Stability::OverlapUnverified : match;
    }
    if (result.c2RecheckCompleted && AudioScanCoverage(result,true).Complete() && result.totalC2 > 0) {
        if (!result.c2RecheckTotalC1 || result.silentRecheckRanges) return QCheckC2Stability::RecheckCountersUnverified;
        if (!result.startupCacheCleared || !result.recheckStartupCacheCleared)
            return QCheckC2Stability::RecheckUnverified;
        return ComparableQCheckPasses(result) ? QCheckC2Stability::Intermittent
            : QCheckC2Stability::ConditionsUnverified;
    }
	if (result.totalC2 > 0)
		return QCheckC2Stability::RecheckIncomplete;
	return QCheckC2Stability::NoActivity;
}

// ── Fill a ScanPeakContext from a per-slice series ──────────────────────────
// Single implementation shared by the quality scan, BLER/C2 scan, Disc Rot and
// Disc Balance so no scan mode can drift into its own peak handling.
inline void ComputeScanPeakContext(const std::vector<int>& c1Series,
	const std::vector<int>& e22Series, int scanSpeedX, ScanPeakContext& out,
	const std::vector<DWORD>& sampleLbas = {}) {
	out.scanSpeedX = scanSpeedX;

	const ScanQuality::SeriesStats c1 = ScanQuality::Analyze(c1Series, ScanQuality::kDefaultMinRunSamples, sampleLbas);
	out.sustainedMeasurable = c1.persistenceMeasurable;
	out.sustainedC1PerSecond = c1.sustainedPeak;
	out.p95C1PerSecond = c1.p95;
	out.peakC1RunLength = c1.peakRunLength;
	out.peakC1Transient = c1.peakIsTransient;

	if (e22Series.empty()) {
		// No E22 series this pass. Clear rather than leave the previous scan's
		// figures in place — this context is reused across passes.
		out.sustainedPioneerE22PerSecond = 0;
		out.peakPioneerE22RunLength = 0;
		out.peakPioneerE22Transient = false;
		out.pioneerE22PeakTracksC1 = false;
	}
	else {
		const ScanQuality::SeriesStats e22 = ScanQuality::Analyze(e22Series, ScanQuality::kDefaultMinRunSamples, sampleLbas);
		out.sustainedPioneerE22PerSecond = e22.sustainedPeak;
		out.peakPioneerE22RunLength = e22.peakRunLength;
		out.peakPioneerE22Transient = e22.peakIsTransient;
		out.pioneerE22PeakTracksC1 = ScanQuality::PeaksCorrelated(c1, e22);
	}
}

inline void ComputeScanPeakContext(const std::vector<QCheckSample>& samples,
	int scanSpeedX, ScanPeakContext& out) {
	std::vector<int> c1, e22;
	std::vector<DWORD> sampleLbas;
	c1.reserve(samples.size());
	e22.reserve(samples.size());
	bool anyE22 = false;
	for (const auto& s : samples) {
		c1.push_back(s.c1);
		sampleLbas.push_back(s.lba);
		e22.push_back(s.pioneerE22);
		if (s.pioneerE22 != 0) anyE22 = true;
	}
	if (!anyE22) e22.clear();
	ComputeScanPeakContext(c1, e22, scanSpeedX, out, sampleLbas);
}

inline std::vector<ScanQuality::C1Interval> QCheckCounterIntervals(
	const std::vector<QCheckSample>& samples, int QCheckSample::*counter) {
	std::vector<ScanQuality::C1Interval> intervals;
	intervals.reserve(samples.size());
	for (const auto& sample : samples)
		intervals.push_back({sample.lba, sample.measuredSectors, sample.*counter});
	return intervals;
}

inline std::vector<ScanQuality::C1Interval> C1Intervals(const std::vector<QCheckSample>& samples) {
	return QCheckCounterIntervals(samples, &QCheckSample::c1);
}

// Reports, exports and menu graphs use identical values, units and peak positions.
inline ScanQuality::TimedCounterGraph BuildQCheckCounterGraph(const QCheckResult& result,
	int QCheckSample::*counter, int width = 60, bool verificationPass = false) {
	return ScanQuality::BuildObservedCounterGraph(QCheckCounterIntervals(
		verificationPass ? result.c2RecheckSamples : result.samples, counter),
		result.graphStartLba, result.graphSectors, width, verificationPass
			? !result.silentRecheckRanges && (result.c2RecheckTotalC1 || result.c2RecheckTotal || result.c2RecheckTotalCU)
			: !result.c1Unverified);
}

inline void ComputeTimedC1(QCheckResult& result) {
	result.c1 = ScanQuality::SummarizeC1(C1Intervals(result.samples), !result.c1Unverified && !result.primaryResetFailed);
	result.avgC1PerSecond = result.c1.average;
	result.peaks.sustainedMeasurable = result.c1.fullSeconds.persistenceMeasurable;
	result.peaks.sustainedC1PerSecond = result.c1.fullSeconds.sustainedPeak;
	result.peaks.p95C1PerSecond = result.c1.fullSeconds.p95;
	const auto e22 = ScanQuality::SummarizeC1(
		QCheckCounterIntervals(result.samples, &QCheckSample::pioneerE22), !result.c1Unverified);
	result.peaks.sustainedPioneerE22PerSecond = e22.fullSeconds.sustainedPeak;
}

// ── Shared rating entry points ──────────────────────────────────────────────
// Both the quality scan and the disc-rot scan previously kept private copies of
// these thresholds, which drifted. They now share one implementation, and both
// judge the *sustained* level rather than the raw peak.
inline std::string RateSustainedC1(const ScanPeakContext& peaks) {
	// Only sustainedPeak and persistenceMeasurable feed the tier; the transient
	// test already happened when the context was computed.
	ScanQuality::SeriesStats c1;
	c1.sustainedPeak = peaks.sustainedC1PerSecond;
	c1.persistenceMeasurable = peaks.sustainedMeasurable;
	return ScanQuality::C1RatingName(ScanQuality::RateSustainedC1(c1));
}

inline std::string RatePioneerE22(long long total, double avgPerSecond,
	const ScanPeakContext& peaks) {
	// Note this takes persistence from the shared sample count, not from the
	// E22 vector: an all-zero E22 series is cleared by ComputeScanPeakContext
	// as an optimisation, and that means "no E22 activity over a full scan",
	// not "too few slices to tell".
	ScanQuality::SeriesStats e22;
	e22.sustainedPeak = peaks.sustainedPioneerE22PerSecond;
	e22.persistenceMeasurable = peaks.sustainedMeasurable;
	return ScanQuality::TierNameDiagnostic(
		ScanQuality::RatePioneerE22(total, avgPerSecond, e22,
			peaks.PeakConfidence(), peaks.pioneerE22PeakTracksC1));
}

inline const char* SustainedC1RatingDescription(const std::string& rating) {
	if (rating == "EXCELLENT") return "sustained C1 below 5/sec";
	if (rating == "GOOD") return "sustained C1 5-<50/sec";
	if (rating == "FAIR") return "sustained C1 50-<220/sec";
	if (rating == "POOR") return "sustained C1 at least 220/sec";
	return "unavailable, unverified or too few consecutive samples";
}

inline const char* PioneerE22RatingDescription(const std::string& rating) {
	if (rating == "Ideal")      return "no E22 reported";
	if (rating == "Good")       return "low background, normal for Pioneer scans";
	if (rating == "Acceptable") return "elevated diagnostic activity";
	if (rating == "Concerning") return "sustained heavy diagnostic activity";
	return "not measurable at the speed this drive honours";
}

// Experimental raw observations are tied to one media insertion.
struct LiteOnMeasurementResult {
    std::optional<MediaIdentity> identity;
    uint64_t session=0;
    int timeOffset=-1;
    DWORD covered=0;
    WORD measuredSpeedKB=0;
    bool mediumChanged=false, cleanupFailed=false;
    std::string reason;
    std::string rawToc; // Validated all-audio lead-out and track starts for cross-menu comparison.
    bool completed = false;
    bool supported = false;
    DWORD totalSectors = 0;
    DWORD totalSeconds = 0;
};

struct JitterResult : LiteOnMeasurementResult {
    JitterFormat format=JitterFormat::Unknown;
    Cl9pBetaCadence betaCadence=Cl9pBetaCadence::Off;
    bool BetaEnabled() const { return betaCadence==Cl9pBetaCadence::PerSecond; }
    struct {
        DWORD jitter=0, beta=0, audio=0, rawQ=0, formattedQ=0, position=0;
        DWORD Total() const { return jitter+beta+audio+rawQ+formattedQ+position; }
    } retries;
	// Aggregate jitter statistics
	long long totalJitter = 0;
	double    avgJitter = 0.0;
	int       maxJitter = 0;
	int       maxJitterSampleIndex = -1;

	// Aggregate beta statistics (signed; min/max + abs-mean)
	int    minBeta = 0;
	int    maxBeta = 0;
	double avgAbsBeta = 0.0;

	std::vector<JitterSample> samples;
    std::vector<Cl9pJitterBlock> cl9pBlocks;
    std::vector<Cl9pTrackCheck> trackChecks;
    std::vector<Cl99Servo::Rescan> optical;
    Cl99Servo::RotationCheck rotation;
    std::string opticalNote;
};

// Provisional raw FE/TE values. See docs/scsi-quality-scan-commands.md.
// Host LBA interval of a sustained 0x6C change. These counts are scoped
// to the requested interval, separate from the whole-track checks.
struct ServoRegion {
    DWORD first=0, end=0;
    unsigned paired=0, c2=0, changed=0, disputed=0, tail20=0;
};

struct FeTeResult : LiteOnMeasurementResult {
    std::vector<ServoRegion> regions;
    std::vector<Cl9pTrackCheck> trackChecks;
    // Sparse CD-second ranges, including the local jitter reference margins.
    JitterResult rescanJitter;
    // Snapshot success never sets completed or contributes to interval statistics.
    std::optional<Cl99Servo::Snapshot> servoSnapshot;
    std::optional<Cl99Servo::Sweep> servoSweep;
	long long totalFe = 0, totalTe = 0;
	double avgFe = 0.0, avgTe = 0.0;
	int maxFe = 0, maxTe = 0;
	int maxFeSampleIndex = -1, maxTeSampleIndex = -1;

	std::vector<FeTeSample> samples;
};

// ── BLER (Block Error Rate) scan result ─────────────────────────────────────
// Captures the output of a detailed error-rate scan.  BLER measures raw error
// frequency before ECC correction.  Whole-scan averages are not a Red Book compliance test.
struct BlerTrack {
    int number = 0;
    DWORD first = 0, requested = 0, readable = 0, c1Sectors = 0;
    int c1 = 0, pointers = 0, flagged = 0, mediaFailures = 0, otherFailures = 0;
    bool warning = false;
    int unconfirmed = 0;
};

struct BlerResult {
    std::optional<DiscAdvice::Recommendation> hardwareAdvice;
    // Quick and detailed scans share the same negotiated pointer evidence.
    // Pioneer vendor samples stay on their independent counter path.
    std::optional<QuickC2::Evidence> quickC2;
    std::optional<QuickC2::Evidence> blerScan;
    std::vector<BlerTrack> tracks;
    std::string observedC2Band;
    bool aborted = false;
    bool mediumChanged = false;
	DWORD totalSectors = 0;
	int totalSeconds = 0;
	std::string measurementMethod;             // READ CD C2 or vendor quality backend

	// C2 error statistics
	int totalC2Errors = 0;
	int totalC2Sectors = 0;
	int maxC2InSingleSector = 0;
	int consecutiveErrorSectors = 0;
	int totalReadFailures = 0;
	int recoveredC2Errors = 0;             // Subset of pointers observed on sense 0x01 reads
	int recoveredC2Sectors = 0;            // Sectors with recovered C2 errors
	int maxC2PerSecond = 0;
	double avgC2PerSecond = 0.0;
	DWORD worstSectorLBA = 0;
	DWORD worstSecondLBA = 0;

	DWORD graphStartLba = 0;
	std::uint64_t graphSectors = 0;
	ScanQuality::C1Statistics c1;
	std::vector<ScanQuality::C1Interval> c1Samples;

	// C1 error statistics
	int totalC1Errors = 0;
	int totalC1Sectors = 0;
	int maxC1InSingleSector = 0;
	DWORD worstC1SectorLBA = 0;
	double avgC1PerSecond = 0.0;
	int maxC1PerSample = 0;
	DWORD worstC1SecondLBA = 0;

	// Cluster and pattern analysis
	int largestClusterSize = 0;
	bool hasEdgeConcentration = false;
	bool hasProgressivePattern = false;
	bool hasC1Data = false;
	bool c2Unverified = false;             // C2 cannot support a verified clean-disc conclusion
	bool c2PointerDataRecorded = false;    // The sector-reading method returned C2 pointer data, including zero
	std::string qualityRating;

	// Sustained-level statistics and scan-speed confidence, shared with the
	// Q-Check, Disc Rot and Balance paths.
	ScanPeakContext peaks;

	// Sustained C1 tier, computed the same way as QCheckResult's.
	std::string sustainedC1Rating;

	// Pioneer 0x3B/0x3C vendor-quality provenance. E22 is a diagnostic
	// second-stage counter, not a verified READ CD C2 pointer or E32/CU count.
	bool pioneerVendorQuality = false;
	int pioneerE22Total = 0;
	double pioneerE22AvgPerSecond = 0.0;
	int pioneerE22Peak = 0;
	ScanQuality::TimedCounterGraph pioneerE22Observations;
	std::string pioneerE22Rating;

	// Pioneer CD Check (0xE6) cross-check. This is the only Pioneer path here
	// that supplies a genuine uncorrectable-data measurement. The flag is true
	// only after the requested audio range completed with valid measurements.
	bool pioneerCdCheckRun = false;
	bool pioneerCdCheckPartial = false;
	int pioneerCdCheckC1Frames = 0;
	int pioneerCdCheckC2Bytes = 0;

	// Counts by interval start. Sector scans retain exact durations in the evidence.
	std::vector<std::pair<DWORD, int>> perSecondC2;
	std::vector<std::pair<DWORD, int>> perSecondReadFailures;
	std::vector<std::pair<DWORD, int>> perSecondC1;
	std::vector<std::pair<DWORD, int>> perSecondPioneerE22;

	// Error clusters and zone distribution
	std::vector<ErrorCluster> errorClusters;
	DiscZoneStats zoneStats;

	// Confirmed failure takes precedence over missing C1/C2 channels in every
	// downstream summary, including independent Pioneer CD Check evidence.
	bool HasConfirmedFailure() const {
        if (blerScan) return blerScan->mediaFailures>0;
        if (quickC2) return quickC2->mediaFailures>0;
		return totalReadFailures > 0 || qualityRating == "BAD" ||
			HasPioneerCdCheckLoss(*this);
	}

	bool HasC1Observations() const { return c1.samples > 0; }

    // Describes observed activity only. Apply measurement confidence and
    // failure precedence separately before publishing a quality rating.
    const char* PointerBand() const {
        if (!totalC2Sectors) return "NO C2 POINTERS REPORTED";
        if (avgC2PerSecond<1 && consecutiveErrorSectors<3 && maxC2InSingleSector<50) return "GOOD";
        if (avgC2PerSecond<10 && consecutiveErrorSectors<10 && maxC2InSingleSector<100) return "ACCEPTABLE";
        return avgC2PerSecond<50 ? "FAIR" : "POOR";
    }

	bool CanAssessC2() const { return !aborted && !mediumChanged && c2PointerDataRecorded && !c2Unverified; }

    DiscAdvice::Recommendation Advice() const {
        if (hardwareAdvice) return *hardwareAdvice;
        if (HasPioneerCdCheckLoss(*this)) return DiscAdvice::Uncorrectable;
        const auto* scan = SectorEvidence();
        if (scan && scan->mediaFailures > 1) {
            // Consecutive failures may be a single damaged area. Keep the
            // grade and all raw events, but ask for independent confirmation.
            std::optional<DWORD> previous;
            int runs=0;
            for (const auto& event:scan->events) {
                if (event.readable || !event.medium) continue;
                if (!previous || event.lba>*previous+1) ++runs;
                previous=event.lba;
            }
            if (runs>1)
                return DiscAdvice::Replace("The drive reported medium errors in separate audio regions.").For(DiscAdvice::Evidence::AudioRead);
            return DiscAdvice::Test("Multiple audio sectors failed within one scan.",
                "Securely back up and recheck the affected range on another drive.").For(DiscAdvice::Evidence::AudioRead);
        }
        if ((scan && (scan->mediaFailures || scan->differentAudio)) ||
            (totalReadFailures && (!scan || totalReadFailures > scan->otherFailures)))
            return DiscAdvice::CheckAudio;
        if (scan && scan->otherFailures) return DiscAdvice::CheckMeasurement;
        if (scan && (scan->recoveredReads || scan->retries)) return DiscAdvice::CheckRetries;
        if (totalC2Errors || (scan && (scan->unconfirmedPointers || scan->probe.pointers)))
            return DiscAdvice::CheckC2;
        if (scan && (!CanAssessC2() || scan->conflicts || scan->ProbeConflict() ||
            DriveC2Reporting() != QuickC2::Reporting::Confirmed))
            return DiscAdvice::CheckMeasurement;
        if (qualityRating == "POOR" || qualityRating == "BAD" || qualityRating == "FAIR")
            return DiscAdvice::CheckQuality;
        if (qualityRating == "UNVERIFIED" || qualityRating == "NOT RATED")
            return DiscAdvice::CheckMeasurement;
        if (scan && scan->completed && (qualityRating == "EXCELLENT" || qualityRating == "GOOD" ||
            qualityRating == "NO C2 POINTERS REPORTED")) return DiscAdvice::Clean;
        return {};
    }

    const QuickC2::Evidence* SectorEvidence() const {
        if (blerScan) return &*blerScan;
        return quickC2 ? &*quickC2 : nullptr;
    }

    // A drive can pass the independent comparison even when the sweep has
    // missing sectors or warning responses that preclude a disc grade.
    QuickC2::Reporting DriveC2Reporting() const {
        const auto* scan=SectorEvidence();
        return scan ? scan->ReportingForScan(totalC2Errors!=0) : QuickC2::Reporting::Unknown;
    }

	const char* C1MeasurementLabel() const {
		if (!HasC1Observations()) return "NOT MEASURED - NO C1 READINGS RECORDED";
		if (!hasC1Data || !c1.verified) return "RECORDED - MEASUREMENT UNVERIFIED";
		if (!c1.RateAvailable()) return "RECORDED - RATE UNAVAILABLE";
		return "MEASURED";
	}

	const char* C2MeasurementLabel() const {
		if (!c2PointerDataRecorded) return "NOT MEASURED - NO C2 READINGS RECORDED";
        if (SectorEvidence() && totalReadFailures) return "REPORTED - INCOMPLETE COVERAGE";
        if (c2Unverified && DriveC2Reporting()==QuickC2::Reporting::Confirmed)
            return "REPORTED - READ WARNINGS";
		if (c2Unverified) return "REPORTED - DETECTION NOT INDEPENDENTLY VERIFIED";
		return "MEASURED";
	}

	// Top worst sectors by C2 error count: (LBA, C2 count)
	std::vector<std::pair<DWORD, int>> topWorstC2Sectors;
};

// ── Disc rot analysis results ───────────────────────────────────────────────
// Output of the disc rot detection scan.  Combines zone statistics, error
// cluster data, and heuristic indicators for various rot patterns.
struct DiscRotAnalysis {
    Diagnostics::History history;
    struct PhaseStats {
        std::uint64_t elapsedMs=0, cacheSectors=0;
    };
    PhaseStats primary, adaptive, confirmation;
    bool c2Unavailable=false, followUpLimited=false;
    int targeted=0, persistent=0, transient=0, indeterminate=0;
    int recurringAudio=0, recurringFailures=0, recurringC2=0;
    int confirmedAudio=0, targetMismatches=0, targetFailures=0, targetC2=0;
    int rawQChecked=0, rawQErrors=0, rawQMissing=0, correlatedQ=0;
    std::string sectorMap, followUpSpeeds;
	std::string discIdentity;
    Diagnostics::QualityProbe qualityProbe;
    bool qualitySpeedAccepted = false;
	int qualityRequestedSpeed = 0;
	Diagnostics::HardwareSpeedEvidence qualitySpeed;
	Diagnostics::ScanThroughput qualityThroughput;
	Diagnostics::QualityStartupSummary qualityStartup;
	bool qualityStartupCacheCleared=false;
	std::vector<QCheckSample> qualitySamples;
    C2RecheckEvidence qualityRecheck;
	int totalReadFailures = 0;                  // Phase 1 primary reads still failed after retry
	int recoveredReadFailures = 0;             // Initial Phase 1 failure, then successful retry
	int verificationReadFailures = 0;          // C2-positive sector's verification read failed
	int phase1C2Sectors = 0;                    // Positive C2 observations, retained across retries
	int consistencyReadFailures = 0;           // Failed sampled reads, not byte mismatches
	int consistencyRecoveredReadFailures = 0;  // Audio-only retry after a medium or hardware error
	int consistencyUnverifiedSamples = 0;      // Cache eviction could not be established
	int qualityC2Count = 0;                    // Non-Pioneer Phase 0 observations
	int qualityCUCount = 0;
	bool qualityCountersRecorded = false;
	bool qualityCuMeasured = false;
	bool qualityScanComplete = false;
	QCheckCoverage qualityCoverage;
	std::string qualityScanMethod;
	std::string readabilityStatus;
	DiscZoneStats zones;                        // Error distribution by radial zone
	std::vector<ErrorCluster> clusters;          // Contiguous error regions
	int inconsistentSectors = 0;                // Samples with differing data or failed reads
	int totalRereadTests = 0;                   // Number of re-read comparison tests run
	double inconsistencyRate = 0.0;             // inconsistentSectors / totalRereadTests
	int maxC2InSingleSector = 0;                // Worst C2 count in a single sector
	int pioneerE22Total = 0;                    // Pioneer vendor diagnostic E22, not counted as C2
	double pioneerE22AvgPerSecond = 0.0;        // Average Pioneer E22 diagnostic count in Phase 0
	int pioneerE22Peak = 0;                     // Peak Pioneer E22 diagnostic count in Phase 0
	ScanQuality::TimedCounterGraph pioneerE22Observations;
	std::string pioneerE22Rating;               // Ideal / Good / Acceptable / Concerning / NOT RATED
	bool pioneerDrive = false;                   // Enables explicit CU-unmeasured reporting
	bool pioneerQualityScanRun = false;          // Phase 0 recorded Pioneer samples, possibly partial

	// Sustained-level statistics and scan-speed confidence for Phase 0. Risk
	// escalation driven by absolute peak thresholds is gated on this; zone
	// *ratios* stay admissible at any speed because they are speed-robust.
	ScanPeakContext peaks;

	// Pioneer CD Check (0xE6) uncorrectable cross-check. On Pioneer drives the
	// vendor scan (Phase 0) and the per-sector READ CD C2 area (Phase 1) are both
	// blind to uncorrectable (E32/CU) data, so this measures it directly. Data
	// loss is the strongest rot signal, so a non-zero C2-uncorrectable count
	// escalates the rot-risk verdict. pioneerCdCheckRun is true only when the CD
	// Check completed with valid data (older Pioneer drives support it; the BDR-S13U
	// appears to have dropped it, in which case this stays false).
	bool pioneerCdCheckRun = false;
	bool pioneerCdCheckPartial = false;
	int  pioneerCdCheckC1Frames = 0;            // worst-window C1 uncorrectable frame count
	int  pioneerCdCheckC2Bytes  = 0;            // worst-window C2 uncorrectable byte count (real data loss)

	ScanQuality::C1Statistics c1;
	DWORD c1RequestedSectors = 0;

	// Heuristic disc-rot pattern flags
	bool edgeConcentration = false;             // Errors concentrated at inner/outer edges
	bool progressivePattern = false;            // Error rate increases toward the outer edge
	bool pinholePattern = false;                // Many small scattered clusters; physical cause unconfirmed
	bool readInstability = false;               // High re-read inconsistency rate

	std::string rotRiskLevel;                   // "NONE", "LOW", "MODERATE", "HIGH", "CRITICAL"
	std::string recommendation;                 // Human-readable advice
    DiscAdvice::Recommendation advice;
};

// ── Comprehensive scan result ───────────────────────────────────────────────
// Aggregates results from every individual scan type into a single report
// with an overall 0–100 score and letter grade.
struct ComprehensiveScanResult {
	BlerResult bler;                                   // Block error rate data
	DiscRotAnalysis rot;                               // Disc rot detection data
	AudioAnalysisResult audio;                         // Audio anomaly data
	std::vector<SpeedComparisonResult> speedComparison;
	SpeedComparisonSummary speedSummary;
	std::vector<MultiPassResult> multiPass;            // Multi-pass consistency data
    MultiPassSummary verification;
	std::vector<SeekTimeResult> seekTimes;             // Drive seek latency data

	int overallScore = 0;           // Composite quality score (0–100)
	std::string overallRating;      // Letter grade: A, B, C, D, F, or INCOMPLETE
	std::string summary;            // Human-readable summary paragraph
};

// ── Subchannel burn status result ───────────────────────────────────────────
// First-read evidence stays separate from Q recovery.
struct SubchannelBurnResult {
    DiscAdvice::Starts starts;
	// A finished scan can still have unresolved Q or unconfirmed P/R-W.
	enum class Execution { NotStarted, Completed, Cancelled, Aborted, Failed };
	Execution execution = Execution::NotStarted;
	bool complete = false; // Requested coverage obtained, Q resolved, P/R-W reads stable
	bool fullScan = false;
	bool referenceLoaded = false;
	bool verified = false; // Exact full-disc first-read match only
	int planned = 0, audioSectors = 0;
	int recoveryPasses = 0; // Finished passes only, excluding a stopped pass
	int affected = 0, recovered = 0, singleBit = 0, multiBit = 0, unresolved = 0;
	int remainingCrcErrors = 0;
	int metadata = 0, timingErrors = 0, remainingTimingErrors = 0;
	int unstableRW = 0, unstableP = 0;
	int validatedPW = 0, tracksMissingPositions = 0;
	int compared = 0, exactMatches = 0, pMatches = 0, qMatches = 0, rwMatches = 0;
	int sourceCrcErrors = 0; // Entire loaded SUB, including sectors outside quick windows
	int sourceLayoutErrors = 0; // CRC-valid Q inconsistent with the source's own clocks
	int sourceTracksMissingPositions = 0;
	int timingExcludedQ = 0; // Raw packets lacking a track clock on either side
	int confirmedLayoutDifferences = 0; // Subset of confirmed Q differences
	int indexOnlyDifferences = 0; // Secondary indexes or INDEX 00 countdown, no demonstrated start shift
	int missingReads = 0; // No Q packet to inspect, even after retries
	bool Recordable() const { return mediaProfile == 0x0009 || mediaProfile == 0x000a; }
	bool SourceProblem() const { return sourceCrcErrors || sourceLayoutErrors || sourceTracksMissingPositions; }
	bool StartDifference() const { return !SourceProblem() && confirmedLayoutDifferences > indexOnlyDifferences; }
	// Only real packets at the requested LBA that passed the final timeline.
	// The four outcomes partition ValidatedQ() when a reference was loaded.
	int validatedQMatches = 0, invalidSourceQDifferences = 0;
	int confirmedQDifferences = 0, unconfirmedQDifferences = 0;
	int restoredQMatches = 0; // First Q differed, accepted rereads match the SUB
	int repeatedPDifferences = 0, repeatedRWDifferences = 0;
	int RawQ() const { return validatedPW - singleBit - multiBit; }
	int ValidatedQ() const { return RawQ() - timingExcludedQ; }
	// Mutually exclusive Q mismatch counts for the compared first reads.
	int sourceOnlyBadCrc = 0, readOnlyBadCrc = 0, bothBadCrc = 0, bothValidCrc = 0;
	int identicalBadCrc = 0; // Included in qMatches, never a clean integrity result
	struct QDisplacement {
		DWORD first, last;
		int frames; // Reported address minus requested address
		int sourceMatches; // Exact Q matches at the reported address, diagnostic only
	};
	std::vector<QDisplacement> displacements;
	int displacedQ = 0, recoveredDisplacedQ = 0; // Accepted reread pairs at displaced LBAs
	std::string fidelity;
	bool formattedQVerified = false; // Timing fallback does not measure optional R-W content
	int totalSampled = 0;           // Total sectors sampled
	int readFailures = 0;           // Sectors where ReadSector failed entirely
	int validQCrc = 0;              // Sectors with valid Q-channel CRC-16
	int invalidQCrc = 0;            // Nonempty raw returns with invalid Q CRC
	int emptySubchannel = 0;        // Sectors where all 96 subchannel bytes are zero
	int rwDataPresent = 0;          // Sectors with repeated, identical nonzero R-W
	int cdgPacketsFound = 0;        // Structurally valid CD+G packs in matching reads
	int validMsfTiming = 0;         // Initially valid position and clock
	int pChannelCorrect = 0;        // Sectors with expected P-channel state (pause/play)
	// Publish classifies each Q-validated sector once. An unstable P repeat
	// is neither a confirmed match nor a confirmed pause/play mismatch.
	int IncorrectPStates() const { return validatedPW - pChannelCorrect - unstableP; }
	// Accepted raw rereads can establish content even when no first read
	// was usable for comparison. Formatted Q alone cannot do so.
	bool HasRawPW() const { return validQCrc || invalidQCrc || validatedPW; }
	double qCrcValidPercent = 0.0;  // Percentage of CRC-tested sectors with valid Q CRC
	bool subchannelBurned = false;  // Repeated nonzero R-W activity observed
	std::string verdict;            // Human-readable summary of the result
	WORD mediaProfile = 0;          // SCSI media profile code (0x0008=CD-ROM, 0x0009=CD-R, etc.)
	std::string mediaTypeName;      // Human-readable media type ("CD-ROM", "CD-R", "CD-RW")
};
