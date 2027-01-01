#define NOMINMAX
#include "OpticalDrive.h"
#include "BuildInfo.h"
#include "BlerReport.h"
#include "ArtifactTransaction.h"
#include "InterruptHandler.h"
#include <filesystem>
#include <fstream>

namespace {
bool WriteDetailed(std::ostream& log,const BlerResult& result) {
    const auto& scan=*result.blerScan;
    log<<"# BLER Scan (Detailed)\n";
    log<<BuildInfo::Current().csv;
    BlerReport::Summary(log,result,"# ");
    log<<"# ClusterIndex,StartLBA,EndLBA,SectorCount,ErrorCount\n";
    size_t index=0;
    for (const auto& c : result.errorClusters)
        log<<"# "<<index++<<','<<c.startLBA<<','<<c.endLBA<<','<<c.size()<<','<<c.errorCount<<'\n';
    log<<"# C1Interval,LBA,CoveredSectors,RawCount,ErrorsPerSecond\n"<<std::fixed<<std::setprecision(5);
    for (const auto& w : result.c1Samples) {
        if (g_interrupt.IsInterrupted() || !log) return false;
        log<<"# C1Interval,"<<w.lba<<','<<w.sectors<<','<<w.errors<<','<<75.0*w.errors/w.sectors<<'\n';
    }
    log<<"# Partial intervals cover fewer than 75 sectors. Rates use measured duration.\n";
    return QuickC2::WriteRows(log,result,scan);
}

// Pioneer hardware counts and previously prepared captures have no sector trace.
bool WriteCounters(std::ostream& log,const BlerResult& result) {
	// --- Summary section (commented for CSV parsers, readable for humans) ---
	log << "# ==============================\n";
	log << "# BLER Quality Scan Log\n";
	log << "# ==============================\n";
	log << BuildInfo::Current().csv;
	log << "#\n";
	log << "# Quality Rating:        ";
	if (result.HasConfirmedFailure())
		log << "BAD";
	else if (!result.CanAssessC2() && !result.c1.RateAvailable()) {
		log << "INCOMPLETE (";
		if (!result.HasC1Observations()) log << "C1 not measured";
		else if (!result.hasC1Data || !result.c1.verified) log << "C1 recorded but unverified";
		else log << "C1 recorded; rate unavailable";
		log << (result.c2PointerDataRecorded ? "; C2 unverified)" : "; C2 not measured)");
	}
	else {
		log << result.qualityRating;
		if (!result.CanAssessC2())
			log << (result.c2PointerDataRecorded
				? " (C1 quality only; C2 is not verified)"
				: " (C1 quality only; C2 was not measured)");
	}
	log << "\n";
	log << "# Measurement Method:    "
		<< (result.measurementMethod.empty() ? "unspecified" : result.measurementMethod) << "\n";
	log << "# C2 Measurement:        "
		<< result.C2MeasurementLabel() << "\n";
	if (!result.CanAssessC2()) PrintUnverifiedC2Summary(log, result, "# ", false);
	if (result.hardwareAdvice) result.hardwareAdvice->Print(log, "# ");
	log << "# Total Sectors:         " << result.totalSectors << "\n";
	log << "# Disc Length:           "
		<< (result.totalSeconds / 60) << ":"
		<< std::setfill('0') << std::setw(2) << (result.totalSeconds % 60)
		<< std::setfill(' ') << " (mm:ss)\n";
	log << "#\n";
	log << "# --- Error Statistics ---\n";
	PrintMethodC1Summary(log, result, "# ");
	if (result.c2Unverified && result.c2PointerDataRecorded) {
		log << "# Total C2 Errors:       " << result.totalC2Errors << " (reported; detection unverified)\n";
		log << "# Sectors with C2:       " << result.totalC2Sectors << " (reported)\n";
		log << "# Avg C2/sec:            " << result.avgC2PerSecond << " (reported)\n";
		log << "# Max C2/sec:            " << result.maxC2PerSecond << " (reported)\n";
		log << "# Max C2 in One Sector:  " << result.maxC2InSingleSector << " (reported)\n";
		log << "# Longest Error Run:     " << result.consecutiveErrorSectors << " (reported)\n";
	}
	else if (!result.c2PointerDataRecorded) {
		log << "# Total C2 Errors:       N/A (not measured)\n";
		log << "# Sectors with C2:       N/A (not measured)\n";
		log << "# Avg C2/sec:            N/A (not measured)\n";
		log << "# Max C2/sec:            N/A (not measured)\n";
		log << "# Max C2 in One Sector:  N/A (not measured)\n";
		log << "# Longest Error Run:     N/A (not measured)\n";
	}
	else {
		log << "# Total C2 Errors:       " << result.totalC2Errors << " bits\n";
		log << "# Sectors with C2:       " << result.totalC2Sectors;
		if (result.totalSectors > 0)
			log << " (" << std::fixed << std::setprecision(3)
			<< (result.totalC2Sectors * 100.0 / result.totalSectors) << "%)";
		log << "\n";
		log << "# Avg C2/sec:            " << std::fixed << std::setprecision(2)
			<< result.avgC2PerSecond << "\n";
		log << "# Max C2/sec:            " << result.maxC2PerSecond << "\n";
		log << "# Max C2 in One Sector:  " << result.maxC2InSingleSector;
		if (result.maxC2InSingleSector > 0) log << " (LBA " << result.worstSectorLBA << ")";
		log << "\n";
		log << "# Longest Error Run:     " << result.consecutiveErrorSectors << " sectors\n";
	}
	log << "# Read Failures:         " << result.totalReadFailures << "\n";
	if (result.pioneerVendorQuality) {
		log << "# Pioneer E22 Total:     " << result.pioneerE22Total << " (diagnostic; not C2)\n";
		ScanQuality::PrintCounterSummary(log, "Pioneer E22", result.pioneerE22Observations, "# ");
		log << "# Pioneer E22 Rating:    " << result.pioneerE22Rating << "\n";
		if (result.pioneerCdCheckRun || result.pioneerCdCheckPartial) {
			log << "# Uncorrectable CD Check: "
				<< PioneerCdCheckStatus(result)
				<< " (C1 uncorr=" << result.pioneerCdCheckC1Frames
				<< " frames, C2 uncorr=" << result.pioneerCdCheckC2Bytes
				<< " bytes, worst window)\n";
		}
		else {
			log << "# Uncorrectable CD Check: NOT MEASURED\n";
		}
	}
	log << "#\n";
	log << "# --- Observed Read Result (not Red Book compliance) ---\n";
	if (result.c2Unverified && result.c2PointerDataRecorded)
		log << "# C2 Result:             Reported readings only; C2 detection unverified\n";
	else if (!result.c2PointerDataRecorded)
		log << "# C2 Result:             N/A - no verified C2 measurement\n";
	else
		log << "# C2 Result:             "
			<< ((result.totalC2Errors == 0 && result.totalReadFailures == 0) ? "NO C2 ACTIVITY OBSERVED" : "C2 ACTIVITY OR READ FAILURE") << "\n";
	log << "#\n";

	// --- Zone stats ---
	log << "# --- Zone Error Rates ---\n";
	if (!result.CanAssessC2()) {
		log << "# C2 zone assessment unavailable: error detection is unverified or not measured by this method.\n#\n";
	}
	else {
	log << "# Inner  (0-33%):        " << std::fixed << std::setprecision(2)
		<< result.zoneStats.InnerErrorRate() << "% ("
		<< result.zoneStats.innerErrors << "/" << result.zoneStats.innerSectors << ")\n";
	log << "# Middle (33-66%):       " << std::fixed << std::setprecision(2)
		<< result.zoneStats.MiddleErrorRate() << "% ("
		<< result.zoneStats.middleErrors << "/" << result.zoneStats.middleSectors << ")\n";
	log << "# Outer  (66-100%):      " << std::fixed << std::setprecision(2)
		<< result.zoneStats.OuterErrorRate() << "% ("
		<< result.zoneStats.outerErrors << "/" << result.zoneStats.outerSectors << ")\n";
	log << "#\n";
	}

	// --- Error clusters ---
	if (!result.errorClusters.empty()) {
		log << "# --- Error Clusters (" << result.errorClusters.size() << " total) ---\n";
		log << "# Largest Cluster: " << result.largestClusterSize << " sectors\n";
		log << "# Edge Concentration: " << (result.hasEdgeConcentration ? "YES" : "NO") << "\n";
		log << "# Progressive Pattern: " << (result.hasProgressivePattern ? "YES" : "NO") << "\n";
		log << "#\n";
		log << "# ClusterIndex,StartLBA,EndLBA,SectorCount,ErrorCount\n";
		for (size_t i = 0; i < result.errorClusters.size(); i++) {
			const auto& c = result.errorClusters[i];
			log << "# " << i << "," << c.startLBA << "," << c.endLBA
				<< "," << c.size() << "," << c.errorCount << "\n";
		}
		log << "#\n";
	}

	// --- Per-second CSV data ---
	log << "# C1Interval,LBA,CoveredSectors,RawCount,ErrorsPerSecond\n";
	for (const auto& sample : result.c1Samples) {
		log << "# C1Interval," << sample.lba << ",";
		if (sample.sectors > 0) log << sample.sectors;
		log << "," << sample.errors << ",";
		if (result.c1.RateAvailable() && sample.sectors > 0)
			log << std::fixed << std::setprecision(4) << sample.errors * 75.0 / sample.sectors;
		log << "\n";
	}

	log << "# ==============================\n";
	log << (!result.CanAssessC2() ? "# Per-Sample Measured Quality Counts\n" : "# Per-Second C2 Error Data\n");
	log << "# ==============================\n";
	if (!result.CanAssessC2()) {
		if (result.c2PointerDataRecorded) {
			log << "# Recorded pointer readings; zero does not establish a clean-disc result.\n";
			log << "Time,Second,LBA,C2_Reported,DetectionVerified\n";
			const size_t count = std::min(result.perSecondC2.size(),
				static_cast<size_t>(std::max(0, result.totalSeconds)));
			for (size_t i = 0; i < count; ++i) {
				const auto& sample = result.perSecondC2[i];
				log << (i / 60) << ":" << std::setfill('0') << std::setw(2) << (i % 60)
					<< std::setfill(' ') << "," << i << "," << sample.first
					<< "," << sample.second << ",0\n";
			}
		}
		else if (result.pioneerVendorQuality) {
			log << "Time,Second,LBA,C1,PioneerE22\n";
			size_t count = std::max(result.perSecondC1.size(), result.perSecondPioneerE22.size());
			for (size_t i = 0; i < count; i++) {
				DWORD lba = i < result.perSecondC1.size() ? result.perSecondC1[i].first
					: result.perSecondPioneerE22[i].first;
				int c1 = i < result.perSecondC1.size() ? result.perSecondC1[i].second : 0;
				int e22 = i < result.perSecondPioneerE22.size() ? result.perSecondPioneerE22[i].second : 0;
				log << (lba / 75 / 60) << ":" << std::setfill('0') << std::setw(2) << (lba / 75 % 60)
					<< std::setfill(' ') << "," << (lba / 75) << "," << lba << "," << c1 << "," << e22 << "\n";
			}
		}
		else if (result.HasC1Observations() && !result.perSecondC1.empty()) {
			log << "Time,Second,LBA,C1\n";
			for (size_t i = 0; i < result.perSecondC1.size(); i++)
				log << (result.perSecondC1[i].first / 75 / 60) << ":" << std::setfill('0') << std::setw(2) << (result.perSecondC1[i].first / 75 % 60)
					<< std::setfill(' ') << "," << (result.perSecondC1[i].first / 75) << "," << result.perSecondC1[i].first
					<< "," << result.perSecondC1[i].second << "\n";
		}
		else {
			log << "# No verified per-second C2 data is available.\n";
		}
		return log.good();
	}
	log << "# (only seconds with non-zero errors)\n";

	// Count how many seconds have errors
	bool hasErrors = false;
	for (size_t i = 0; i < result.perSecondC2.size(); i++) {
		if (result.perSecondC2[i].second > 0) {
			hasErrors = true;
			break;
		}
	}

	if (hasErrors) {
		log << "Time,Second,LBA,C2_Errors\n";

		for (size_t i = 0; i < result.perSecondC2.size(); i++) {
			int c2 = result.perSecondC2[i].second;
			if (c2 == 0) continue;  // skip clean seconds

			int minutes = static_cast<int>(i) / 60;
			int seconds = static_cast<int>(i) % 60;
			DWORD lba = static_cast<DWORD>(result.perSecondC2[i].first);

			log << minutes << ":" << std::setfill('0') << std::setw(2) << seconds
				<< std::setfill(' ')
				<< "," << i
				<< "," << lba
				<< "," << c2 << "\n";
		}
	}
	else {
		log << "# No errors detected. All " << result.perSecondC2.size()
			<< " seconds read cleanly with zero C2 errors.\n";
	}

	return log.good();
}
} // namespace

bool OpticalDrive::SaveBlerLog(const BlerResult& result,const std::wstring& filename) {
    if (result.aborted || result.mediumChanged || g_interrupt.IsInterrupted()) return false;
    if (result.quickC2) return QuickC2::Save(result,filename);
    if (result.blerScan && !result.blerScan->completed) return false;
    const std::filesystem::path target(filename);
    ArtifactTransaction transaction(target);
    std::ofstream log(transaction.Stage(target));
    if (!log) return false;
    if (!(result.blerScan ? WriteDetailed(log,result) : WriteCounters(log,result))) return false;
    log.close();
    return log.good() && !g_interrupt.IsInterrupted() && transaction.Commit();
}
