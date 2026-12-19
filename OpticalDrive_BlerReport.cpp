#define NOMINMAX
#include "OpticalDrive.h"
#include "ConsoleGraph.h"
#include "BlerReport.h"
#include <iostream>
#include <iomanip>
#include <sstream>
#include <algorithm>

// ============================================================================
// BLER Reporting - Text Report Generation
// ============================================================================

void OpticalDrive::PrintBlerReport(const DiscInfo&, const BlerResult& result) {
    if (result.aborted || result.mediumChanged) return;
    if (result.blerScan) {
        if (!result.blerScan->completed) return;
        const auto flags=std::cout.flags();
        const auto precision=std::cout.precision();
        std::cout<<"\n"<<std::string(64,'=')<<"\n                   BLER SCAN REPORT\n"<<std::string(64,'=')<<'\n';
        BlerReport::Summary(std::cout,result,"  ");
        if (result.hasC1Data) ScanQuality::PrintC1Policy(std::cout);
        if (result.consecutiveErrorSectors) {
            PrintBlerZoneStats(result);
            PrintBlerClusters(result);
            PrintBlerWorstSectors(result);
        }
        PrintBlerDensityDistribution(result);
        PrintBlerGraph(result);
        QuickC2::Preview(std::cout,*result.blerScan);
        std::cout<<std::string(64,'=')<<'\n';
        std::cout.flags(flags);
        std::cout.precision(precision);
        return;
    }

	bool hasC1Support = result.hasC1Data;

	std::cout << "\n" << std::string(60, '=') << "\n";
	if (hasC1Support)
		std::cout << "              BLER QUALITY SCAN REPORT\n";
	else
		std::cout << "              DISC INTEGRITY REPORT (C2)\n";
	std::cout << std::string(60, '=') << "\n";

	std::cout << "\n--- Scan Configuration ---\n";
	std::cout << "  Requested sectors: " << result.totalSectors << "\n";
	std::cout << "  Disc length:     "
		<< (result.totalSeconds / 60) << ":" << std::setfill('0') << std::setw(2) << (result.totalSeconds % 60)
		<< std::setfill(' ') << " (mm:ss)\n";
	std::cout << "  C1 reporting:    " << result.C1MeasurementLabel() << "\n";
	if (!result.measurementMethod.empty())
		std::cout << "  Method:          " << result.measurementMethod << "\n";

	std::cout << "\n--- C1 Observations ---\n";
	PrintMethodC1Summary(std::cout, result);
	if (hasC1Support) ScanQuality::PrintC1Policy(std::cout);
	ScanQuality::PrintConfidenceCaveat(std::cout, result.peaks.PeakConfidence());

	if (!result.CanAssessC2()) {
		std::cout << "\n--- C2 Measurement ---\n";
		PrintUnverifiedC2Summary(std::cout, result);
		if (result.pioneerVendorQuality) {
			std::cout << "\n--- Pioneer E22 Diagnostic (not C2) ---\n";
			std::cout << "  Total E22:        " << result.pioneerE22Total << "\n";
			ScanQuality::PrintCounterSummary(std::cout, "E22", result.pioneerE22Observations);
			if (result.pioneerE22Observations.RateAvailable() && result.peaks.sustainedMeasurable)
				std::cout << "  Sustained E22/sec: " << result.peaks.sustainedPioneerE22PerSecond << "\n";
			else std::cout << "  Sustained E22: unavailable\n";
			std::cout << "  Rating:           " << result.pioneerE22Rating
				<< " (" << PioneerE22RatingDescription(result.pioneerE22Rating)
				<< "; diagnostic only)\n";
			if (result.pioneerE22Observations.RateAvailable() &&
				std::all_of(result.c1Samples.begin(), result.c1Samples.end(),
					[](const ScanQuality::C1Interval& s) { return s.sectors == 75; }) &&
				ScanQuality::TransientNoteWarranted(result.pioneerE22Peak,
					result.peaks.peakPioneerE22Transient,
					ScanQuality::kMinE22PeakWorthExplaining)) {
				ScanQuality::SeriesStats shown;
				shown.peak = result.pioneerE22Peak;
				shown.peakRunLength = result.peaks.peakPioneerE22RunLength;
				shown.sustainedPeak = result.peaks.sustainedPioneerE22PerSecond;
				ScanQuality::PrintWrapped(std::cout,
					ScanQuality::TransientNote("E22", shown), "  ");
			}
			if (result.peaks.pioneerE22PeakTracksC1)
				ScanQuality::PrintWrapped(std::cout,
					"E22 and C1 peak at the same time slice - one event counted by "
					"two decoder stages, not two independent findings.", "  ");
			std::cout << "  Uncorrectable:    ";
			if (result.pioneerCdCheckPartial)
				std::cout << PioneerCdCheckStatus(result) << " ("
					<< result.pioneerCdCheckC2Bytes << " bytes, worst observed window)\n";
			else if (!result.pioneerCdCheckRun)
				std::cout << "NOT MEASURED\n";
			else if (result.pioneerCdCheckC2Bytes > 0)
				std::cout << "YES - " << result.pioneerCdCheckC2Bytes
					<< " C2-uncorrectable byte(s), worst window; DATA LOSS\n";
			else
				std::cout << "NO - completed Pioneer CD Check\n";
		}
		PrintBlerGraph(result);
		std::cout << "\n" << std::string(60, '=') << "\n";
		return;
	}

	PrintBlerGraph(result);
}

void OpticalDrive::PrintBlerZoneStats(const BlerResult& result) {
	std::cout << "\n--- Flagged sectors by zone ---\n";
	std::cout << "  Inner  (0-33%):   " << std::fixed << std::setprecision(2)
		<< result.zoneStats.InnerErrorRate() << "% ("
		<< result.zoneStats.innerErrors << "/" << result.zoneStats.innerSectors << ")\n";
	std::cout << "  Middle (33-66%):  " << std::fixed << std::setprecision(2)
		<< result.zoneStats.MiddleErrorRate() << "% ("
		<< result.zoneStats.middleErrors << "/" << result.zoneStats.middleSectors << ")\n";
	std::cout << "  Outer  (66-100%): " << std::fixed << std::setprecision(2)
		<< result.zoneStats.OuterErrorRate() << "% ("
		<< result.zoneStats.outerErrors << "/" << result.zoneStats.outerSectors << ")\n";
	if (result.hasEdgeConcentration)
		std::cout << "  ** Edge concentration detected **\n";
	if (result.hasProgressivePattern)
		std::cout << "  ** Increasing activity toward the outer edge **\n";
}

void OpticalDrive::PrintBlerClusters(const BlerResult& result) {
	if (result.errorClusters.empty()) return;

	std::cout << "\n--- Error Clusters ---\n";
	std::cout << "  Cluster count:    " << result.errorClusters.size() << "\n";
	std::cout << "  Largest cluster:  " << result.largestClusterSize << " sectors\n";

	auto sortedClusters = result.errorClusters;
	std::sort(sortedClusters.begin(), sortedClusters.end(),
		[](const ErrorCluster& a, const ErrorCluster& b) { return a.size() > b.size(); });
	int clusterShow = std::min(10, static_cast<int>(sortedClusters.size()));
	std::cout << "\n  Top " << clusterShow << " cluster" << (clusterShow > 1 ? "s" : "") << ":\n";
	std::cout << "  #    Start LBA    End LBA     Size   Position\n";
	std::cout << "  " << std::string(50, '-') << "\n";
	for (int i = 0; i < clusterShow; i++) {
		const auto& c = sortedClusters[i];
		int posMin = (c.startLBA / 75) / 60;
		int posSec = (c.startLBA / 75) % 60;
		std::cout << "  " << std::setw(2) << (i + 1) << "   "
			<< std::setw(10) << c.startLBA << "   "
			<< std::setw(10) << c.endLBA << "   "
			<< std::setw(4) << c.size() << "   "
			<< posMin << ":" << std::setfill('0') << std::setw(2) << posSec
			<< std::setfill(' ') << "\n";
	}
}

void OpticalDrive::PrintBlerWorstSectors(const BlerResult& result) {
	if (result.topWorstC2Sectors.empty()) return;

	std::cout << "\n--- Top " << result.topWorstC2Sectors.size() << " Sectors by C2 pointers ---\n";
	if (result.totalReadFailures > 0)
		std::cout << "  Note: " << result.totalReadFailures
		<< " read-failure sector(s) are not listed here (no C2 count available).\n";
	std::cout << "  #    LBA         Pointers   Position\n";
	std::cout << "  " << std::string(44, '-') << "\n";
	for (size_t i = 0; i < result.topWorstC2Sectors.size(); i++) {
		auto [lba, cnt] = result.topWorstC2Sectors[i];
		int posMin = (lba / 75) / 60;
		int posSec = (lba / 75) % 60;
		std::cout << "  " << std::setw(2) << (i + 1) << "   "
			<< std::setw(9) << lba << "   "
			<< std::setw(8) << cnt << "   "
			<< posMin << ":" << std::setfill('0') << std::setw(2) << posSec
			<< std::setfill(' ') << "\n";
	}
}

void OpticalDrive::PrintBlerDensityDistribution(const BlerResult& result) {
    if (!result.blerScan || result.blerScan->intervals.empty()) return;
    // Count only full seconds. The time series and graph retain the tails.
    std::array<int,6> bands{};
    int partial=0;
    for (const auto& w : result.blerScan->intervals) {
        if (w.sectors<75) {++partial; continue;}
        const int n=w.errors;
        ++bands[n==0?0:n<=5?1:n<=20?2:n<=50?3:n<=100?4:5];
    }
    std::cout<<"\n--- C2 pointers per full second ---\n";
    constexpr const char* labels[]={"0","1-5","6-20","21-50","51-100","101+"};
    for (size_t i=0;i<bands.size();++i)
        std::cout<<"  "<<std::setw(8)<<labels[i]<<" pointers   "<<bands[i]<<" sec\n";
    if (partial) std::cout<<"  Shorter intervals shown separately in the graph and CSV: "<<partial<<'\n';
}
