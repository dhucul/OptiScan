#define NOMINMAX
#include "OpticalDrive.h"
#include <algorithm>
#include <cmath>

// ============================================================================
// BLER Analysis - Error Pattern Detection and Quality Rating
// ============================================================================

void OpticalDrive::AnalyzeBlerResults(BlerResult& result, const std::vector<DWORD>& errorLBAs, int scanSpeed) {
	// The acquisition path already normalized the measured intervals. Keep
	// supporting prepared, full-second captures supplied without a sweep.
	if (!result.blerScan) {
		const auto sectors=result.totalSectors ? result.totalSectors : 75.0*result.totalSeconds;
		result.avgC2PerSecond=sectors>0 ? 75.0*result.totalC2Errors/sectors : 0;
	}

	result.c1 = ScanQuality::SummarizeC1(result.c1Samples, result.hasC1Data);
	result.avgC1PerSecond = result.c1.average;
	result.peaks.scanSpeedX = scanSpeed;
	result.peaks.sustainedMeasurable = result.c1.fullSeconds.persistenceMeasurable;
	result.peaks.sustainedC1PerSecond = result.c1.fullSeconds.sustainedPeak;
	result.peaks.p95C1PerSecond = result.c1.fullSeconds.p95;
	result.sustainedC1Rating = RateSustainedC1(result.peaks);
	// C2 observations keep their separate decoder/sector interpretation.
	if (!result.blerScan) {
		for (const auto& sample : result.perSecondC2) {
			if (sample.second > result.maxC2PerSecond) {
				result.maxC2PerSecond = sample.second;
				result.worstSecondLBA = sample.first;
			}
		}
	}

	// Build error clusters using adaptive tolerance
	if (!errorLBAs.empty()) {
		std::vector<DWORD> sortedLBAs = errorLBAs;
		std::sort(sortedLBAs.begin(), sortedLBAs.end());

		DetectErrorClusters(sortedLBAs, result.errorClusters, scanSpeed);

		// Largest cluster size
		for (const auto& c : result.errorClusters) {
			if (c.size() > result.largestClusterSize)
				result.largestClusterSize = c.size();
		}

		// Edge concentration — use rate-based comparison
		double innerRate = result.zoneStats.InnerErrorRate();
		double middleRate = result.zoneStats.MiddleErrorRate();
		double outerRate = result.zoneStats.OuterErrorRate();
		result.hasEdgeConcentration =
			(outerRate > innerRate * 2.0 && outerRate > 1.0) ||
			(innerRate > outerRate * 2.0 && innerRate > 1.0);

		// Progressive pattern — require monotonic increase
		result.hasProgressivePattern =
			innerRate < middleRate &&
			middleRate < outerRate &&
			outerRate > 0.5;
	}

	// Device faults limit coverage. Only a medium failure can fail the disc.
	result.observedC2Band.clear();
	const auto* scan=result.blerScan ? &*result.blerScan : nullptr;
	if (scan ? scan->mediaFailures>0 : result.totalReadFailures>0) {
		result.qualityRating="BAD";
		return;
	}
	if (scan && result.totalC2Sectors && !scan->Limited() && !scan->recoveredReads)
		result.observedC2Band=result.PointerBand();
	if (scan && !result.CanAssessC2()) {
		result.qualityRating="NOT RATED";
		return;
	}
	// An excellent grade additionally requires measured C1.
	result.qualityRating = ScanQuality::CombineC1Quality(
		result.c1.Rating(), result.totalC2Sectors ? result.PointerBand() : "EXCELLENT");

}
