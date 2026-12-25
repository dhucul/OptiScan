#define NOMINMAX
#include "OpticalDrive.h"
#include "ConsoleGraph.h"
#include "QuickC2Report.h"
#include "InterruptHandler.h"
#include "PioneerVendor.h"
#include <iostream>
#include <iomanip>
#include <vector>
#include <algorithm>
#include <cctype>
#include <cmath>

// ============================================================================
// C2 Error Scanning - Quick disc health check
// ============================================================================

// Helper function to calculate total audio sectors
DWORD OpticalDrive::CalculateTotalAudioSectors(const DiscInfo& disc) const {
    uint64_t total = 0;
    for (const auto& t : disc.tracks) {
        if (!t.isAudio) continue;
        const DWORD start = t.trackNumber == 1 ? 0 : t.pregapLBA;
        if (t.endLBA < start) continue;  // Matches the surface scan's skipped ranges.
        total += uint64_t{t.endLBA} - start + 1;
        if (total > INT_MAX) return 0;  // Progress callbacks take signed int.
    }
    return static_cast<DWORD>(total);
}

namespace {
using QuickC2::Event;

// The first sector can be damaged. Probe only audio and never guess an
// address inside an intervening data track.
bool FindC2Mode(ScsiDrive& drive, const DiscRot::AudioRanges& ranges, DWORD sectors,
                BalanceProbeEvidence& probe) {
    DWORD previous=MAXDWORD;
    for (DWORD offset : {0UL, sectors/2, sectors-1}) {
        for (auto [first,last] : ranges) {
            const DWORD length=last-first+1;
            if (offset>=length) { offset-=length; continue; }
            const DWORD at=first+offset;
            if (at==previous) break;
            previous=at;
            if (g_interrupt.IsInterrupted() || probe.mediumChanged || !drive.IsOpen()) return false;
            if (drive.CheckBalanceC2Support(at,&probe) && drive.ActiveC2Mode()!=C2Mode::NotSupported)
                return true;
            break;
        }
    }
    return false;
}

const char* Method(C2Mode mode) {
    switch (mode) {
    case C2Mode::PlextorD8: return "Plextor D8 bitmap and block count";
    case C2Mode::ErrorPointers: return "READ CD bitmap with MMC summary";
    case C2Mode::ErrorBlock: return "READ CD bitmap";
    default: return "Unavailable";
    }
}

void RecordSector(BlerResult& result, QuickC2::Evidence& scan, const Event& event, bool trackStart) {
    if (event.readable) scan.changedFormat |= event.trace.ChangedFormat();
    if (!event.readable) {
        ++result.totalReadFailures;
        if (event.medium) ++scan.mediaFailures;
        else ++scan.otherFailures;
    } else {
        result.c2PointerDataRecorded=true;
        ++scan.readable;
        ScanQuality::AppendC1Sector(scan.intervals,event.lba,event.pointers,trackStart);
        if (event.recovered) ++scan.recoveredReads;
        if (event.retryFault) ++scan.retries;
        if (event.trace.conflictingCounters) ++scan.conflicts;
        if (event.trace.unconfirmed) {
            scan.unconfirmedPointers+=event.trace.unconfirmed;
            ++scan.unconfirmedSectors;
        }
        switch (event.trace.recheck) {
        case C2ReadTrace::Recheck::SameAudio: ++scan.rechecked; break;
        case C2ReadTrace::Recheck::DifferentAudio: ++scan.differentAudio; break;
        case C2ReadTrace::Recheck::Unavailable: ++scan.unavailable; break;
        default: break;
        }
        if (event.pointers) {
            result.totalC2Errors+=event.pointers;
            ++result.totalC2Sectors;
            // Recovered is a subset of the observed pointers. Sense 01 does
            // not prove the flagged audio bytes were recovered correctly.
            if (event.recovered) {
                result.recoveredC2Errors+=event.pointers;
                ++result.recoveredC2Sectors;
            }
            if (event.pointers>result.maxC2InSingleSector) {
                result.maxC2InSingleSector=event.pointers;
                result.worstSectorLBA=event.lba;
            }
        }
    }
    if (event.Flagged()) scan.events.push_back(event);
}

// Track totals come directly from each sector. A 75-sector display window
// can never move an observation to a neighboring track.
void RecordTrack(BlerResult& result,const TrackInfo& t,const Event& event,DWORD start,bool collectC1,int c1) {
    const DWORD lba=event.lba;
    const bool trackStart=lba==start;
    if (trackStart) result.tracks.push_back({t.trackNumber,start,t.endLBA-start+1});
    auto& row=result.tracks.back();
    if ((lba-start)%75==0) result.perSecondReadFailures.emplace_back(lba,0);
    if (!event.readable) {
        ++result.perSecondReadFailures.back().second;
        if (event.medium) ++row.mediaFailures;
        else ++row.otherFailures;
        return;
    }

    ++row.readable;
    row.pointers+=event.pointers;
    row.unconfirmed+=event.trace.unconfirmed;
    row.flagged+=event.pointers>0;
    row.warning|=event.recovered || event.retryFault || event.trace.conflictingCounters || event.trace.ChangedFormat();

    // Only a successful D8 response has a trailing C1 block counter.
    // Neither MMC bitmap format supplies this field.
    const auto& trace=event.trace;
    if (!collectC1 || trace.lastSuccess<0 || trace.commands[trace.lastSuccess].blocks<0) return;
    ScanQuality::AppendC1Sector(result.c1Samples,lba,c1,trackStart);
    ++row.c1Sectors;
    row.c1+=c1;
    result.totalC1Errors+=c1;
    result.totalC1Sectors+=c1>0;
    if (c1>result.maxC1InSingleSector) {
        result.maxC1InSingleSector=c1;
        result.worstC1SectorLBA=lba;
    }
}

void SummarizeSweep(BlerResult& result, const QuickC2::Evidence& scan) {
    const auto reporting=scan.ReportingForScan(result.totalC2Errors!=0);
    result.c2Unverified=reporting!=QuickC2::Reporting::Confirmed || scan.Limited() ||
        result.totalReadFailures || scan.recoveredReads || scan.IncompleteValidation();
    if (scan.readable) result.avgC2PerSecond=75.0*result.totalC2Errors/scan.readable;
    double peak=0;
    for (const auto& window : scan.intervals) {
        result.perSecondC2.emplace_back(window.lba,window.errors);
        const double rate=window.errors*75.0/window.sectors;
        if (rate>peak) { peak=rate; result.worstSecondLBA=window.lba; }
    }
    result.maxC2PerSecond=static_cast<int>(std::ceil(peak));
    if (result.blerScan) return; // Detailed analysis also considers D8 C1 measurements.
    if (scan.mediaFailures) result.qualityRating="BAD";
    else if (scan.Limited() || (scan.IncompleteValidation() && result.totalC2Errors))
        result.qualityRating="NOT RATED";
    else if (result.c2Unverified) result.qualityRating="UNVERIFIED";
    else if (!result.totalC2Errors) result.qualityRating="NO C2 POINTERS REPORTED";
    else result.qualityRating=result.PointerBand();
}
} // namespace

bool OpticalDrive::RunC2Scan(const DiscInfo& disc, BlerResult& result, int scanSpeed) {
    if (!RunC2Sweep(disc,result,scanSpeed,false)) return false;
    if (result.quickC2) PrintC2ScanReport(result,disc,scanSpeed);
    if (!g_interrupt.IsInterrupted()) return true;
    result.qualityRating.clear();
    result.aborted=true;
    if (result.quickC2) result.quickC2->completed=false;
    return false;
}

// Both menu items negotiate the same transport, retain every command outcome
// and validate the same drive/method. Only the detailed scan collects C1.
bool OpticalDrive::RunC2Sweep(const DiscInfo& disc, BlerResult& result, int scanSpeed, bool detailed) {
    result=BlerResult{};
    result.aborted=true;
    const auto ranges=Diagnostics::QualityAudioRanges(disc);
    if (ranges.empty()) {
        Console::Error("No valid audio ranges for the selected session.\n");
        return false;
    }
    BalanceProbeEvidence evidence;
    ScopedBalanceReads monitor(m_drive,&evidence,true);
    Diagnostics::QualityMedium medium{disc.mediaIdentity};
    auto stopped=[&] {
        return g_interrupt.IsInterrupted() || evidence.mediumChanged || !m_drive.IsOpen();
    };
    auto abortScan=[&] {
        // A partial sweep, especially across a disc change, is never a
        // publishable measurement even if a caller retains the result.
        result.aborted=true;
        result.c2Unverified=true;
        result.qualityRating.clear();
        if (result.quickC2) result.quickC2->completed=false;
        if (result.blerScan) result.blerScan->completed=false;
        result.mediumChanged=evidence.mediumChanged || !m_drive.IsOpen();
        if (result.mediumChanged) Console::Warning("\nDisc changed or unavailable. Refresh the disc before scanning again.\n");
        else if (g_interrupt.IsInterrupted()) Console::Warning("\nScan cancelled. No report saved.\n");
        else Console::Warning("\nCould not verify the disc. Scan stopped.\n");
        return false;
    };
    if (stopped() || !medium.Check(m_drive,evidence) || stopped()) return abortScan();
    const bool ok=CollectC2Sectors(disc,result,scanSpeed,detailed,ranges,medium,evidence);
    // Cleanup commands can consume the only media-change notification.
    if (stopped() || !medium.Check(m_drive,evidence) || stopped()) return abortScan();
    if (!ok) {
        result.aborted=true;
        return false;
    }
    result.aborted=false;
    if (result.quickC2) result.quickC2->completed=true;
    if (result.blerScan) result.blerScan->completed=true;
    return true;
}

bool OpticalDrive::CollectC2Sectors(const DiscInfo& disc, BlerResult& result, int scanSpeed,
    bool detailed, const DiscRot::AudioRanges& ranges, Diagnostics::QualityMedium& medium,
    BalanceProbeEvidence& evidence) {
    auto stopped=[&] {return g_interrupt.IsInterrupted() || evidence.mediumChanged || !m_drive.IsOpen();};
    DriveDoorLockGuard doorLock(m_drive);
    PioneerVendor pioneerProbe(m_drive);
    PioneerPureReadOffGuard pureRead(m_drive,pioneerProbe.IsPioneerDrive());
    if (stopped()) return false;
    const auto fallback=RunPioneerVendorQualityFallback(disc,result,scanSpeed,detailed?"BLER Scan":"C2 Error Scan");
    if (stopped() || !medium.Check(m_drive,evidence) || stopped()) return false;
    if (fallback!=PioneerQualityFallbackResult::NotApplicable)
        return fallback==PioneerQualityFallbackResult::Completed;

    auto& scan=(detailed ? result.blerScan : result.quickC2).emplace();
    result.graphStartLba=ranges.front().first;
    result.graphSectors=ranges.back().second-result.graphStartLba+1;
    for (auto [first,last] : ranges) result.totalSectors+=last-first+1;
    result.totalSeconds=static_cast<int>((result.totalSectors+74)/75);
    std::cout << (detailed ? "\n=== BLER Scan (Detailed) ===\n" : "\n=== C2 Error Scan (Quick) ===\n")
              << "  Single pass over " << result.totalSectors << " audio sectors. Use Cancel to stop.\n";
    const bool available=FindC2Mode(m_drive,ranges,result.totalSectors,evidence);
    if (stopped() || !medium.Check(m_drive,evidence) || stopped()) return false;
    if (!available) {
        Console::Error(evidence.ReadWarning()
            ? "C2 discovery failed during audio reads. Drive support is undetermined.\n"
            : "No supported C2 pointer format was found at the audio probe sites.\n");
        return false;
    }
    scan.probe=evidence;
    result.measurementMethod=Method(m_drive.ActiveC2Mode());
    std::cout << "  " << result.measurementMethod << "\n";
    scan.requestedSpeed=scanSpeed;
    ProgressIndicator progress(40);
    progress.SetLabel(detailed ? "  BLER Scan" : "  C2 Scan");
    const bool collectC1=detailed && m_drive.ActiveC2Mode()==C2Mode::PlextorD8;
    std::array<BYTE,AUDIO_SECTOR_SIZE> audio{};
    std::vector<DWORD> flagged;
    {
        ScopedDriveSpeed restore(m_drive);
        scan.speedAccepted=m_drive.RequestSpeed(scanSpeed);
        if (stopped()) return false;
        Diagnostics::CaptureScanSpeed(m_drive,scan.speed);
        progress.Start();
        DWORD done=0;
        size_t track=0;
        for (auto [first,last] : ranges) {
            int run=0;
            for (DWORD lba=first;lba<=last;++lba) {
                if (stopped()) return false;
                while (disc.tracks[track].endLBA<lba) ++track;
                Event event;
                event.lba=lba;
                const auto& t=disc.tracks[track];
                event.track=t.trackNumber;
                const DWORD start=t.trackNumber==1 ? 0 : t.pregapLBA;
                const bool trackStart=detailed && lba==start;
                int c1=0;
                C2ReadOptions options;
                options.trace=&event.trace; // bit counts, negotiated layout, every command
                options.recheckMmc=true;
                BYTE key=0,asc=0,ascq=0;
                event.readable=m_drive.ReadSectorWithC2Ex(lba,audio.data(),nullptr,event.pointers,
                    nullptr,options,&key,&asc,&ascq,collectC1 ? &c1 : nullptr);
                if (stopped()) return false;
                event.Classify();
                RecordSector(result,scan,event,trackStart);
                if (detailed) RecordTrack(result,t,event,start,collectC1,c1);
                // Only media observations contribute to spatial patterns.
                const bool affected=event.pointers>0 || (!event.readable && event.medium);
                if (event.readable || event.medium)
                    ClassifyZone(lba,ranges.front().first,ranges.back().second,affected,result.zoneStats);
                if (affected) {
                    flagged.push_back(lba);
                    result.consecutiveErrorSectors=(std::max)(result.consecutiveErrorSectors,++run);
                } else run=0;
                progress.Update(static_cast<int>(++done),static_cast<int>(result.totalSectors));
                if (done%4500==0 && done<result.totalSectors) {
                    if (stopped() || !medium.Check(m_drive,evidence) || stopped()) return false;
                    Diagnostics::CaptureScanSpeed(m_drive,scan.speed);
                }
            }
        }
        if (stopped()) return false;
        Diagnostics::CaptureScanSpeed(m_drive,scan.speed);
    }
    if (stopped() || !medium.Check(m_drive,evidence) || stopped()) return false;

    // Use the conservative default spacing when speed could not be measured.
    // Never join clusters across a data track or a skipped session.
    auto begin=flagged.begin();
    for (auto [first,last] : ranges) {
        const auto end=std::upper_bound(begin,flagged.end(),last);
        std::vector<ErrorCluster> clusters;
        DetectErrorClusters(std::vector<DWORD>(begin,end),clusters,scan.speed.ActualSpeed());
        for (const auto& cluster : clusters) {
            result.largestClusterSize=(std::max)(result.largestClusterSize,cluster.size());
            result.errorClusters.push_back(cluster);
        }
        begin=end;
    }
    const double inner=result.zoneStats.InnerErrorRate(), middle=result.zoneStats.MiddleErrorRate(),
        outer=result.zoneStats.OuterErrorRate();
    result.hasEdgeConcentration=(outer>inner*2 && outer>1) || (inner>outer*2 && inner>1);
    result.hasProgressivePattern=inner<middle && middle<outer && outer>0.5;
    if (stopped()) return false;
    progress.Finish(true);
    if (!CheckScanReporting(disc,scan,medium,evidence) || stopped()) return false;
    SummarizeSweep(result,scan);
    return true;
}

OpticalDrive::PioneerQualityFallbackResult OpticalDrive::RunPioneerVendorQualityFallback(
	const DiscInfo& disc, BlerResult& result,
	int scanSpeed, const char* featureLabel) {
	// Only relevant on Pioneer drives that expose the 0x3B/0x3C vendor scan.
	// SupportsPioneerScan() caches its probe, so the repeat call inside
	// RunQCheckScan below is cheap.
	if (!m_drive.IsPioneer())
		return PioneerQualityFallbackResult::NotApplicable;
	const auto ranges=Diagnostics::QualityAudioRanges(disc);
    if (ranges.empty()) return PioneerQualityFallbackResult::Failed;
    if (!m_drive.SupportsPioneerScan(ranges)) {
		std::string vendor, model;
		m_drive.GetDriveInfo(vendor, model);
		std::string upperModel = model;
		std::transform(upperModel.begin(), upperModel.end(), upperModel.begin(),
			[](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
		if (upperModel.find("BDR-") != std::string::npos ||
			upperModel.find("BDR_") != std::string::npos) {
			Console::Error("  [Pioneer] Vendor quality scan is unavailable on this BDR drive.\n");
			Console::Info("  Refusing the per-sector C2 fallback because Pioneer BDR C2 bitmaps are not trustworthy.\n");
			return PioneerQualityFallbackResult::Failed;
		}
		return PioneerQualityFallbackResult::NotApplicable;
	}

	Console::Warning("  [Pioneer] ");
	std::cout << (featureLabel ? featureLabel : "This scan")
		<< ": this drive doesn't populate the per-sector C2 error-pointer\n"
		<< "            bitmap (it reads all-zero), so switching to the Pioneer vendor\n"
		<< "            quality scan (option 7). It measures BLER plus diagnostic\n"
		<< "            E22; verified C2/E32 remains unavailable unless CD Check succeeds.\n";

	QCheckResult qc;
	if (!RunQCheckScan(disc, qc, scanSpeed)) {
		Console::Error("  [Pioneer] Vendor quality scan failed; no C2/BLER result was produced.\n");
		Console::Info("  The per-sector C2 path was not used because this drive's bitmap is known to read all-zero.\n");
		return PioneerQualityFallbackResult::Failed;
	}

	// Translate only verified fields into the BlerResult the option-7/8 writer
	// expects. Pioneer E22 remains in QCheck's diagnostic output and is not
	// copied into totalC2Errors as if it were a verified C2 pointer.
	const DWORD firstLBA=ranges.front().first, lastLBA=ranges.back().second;

	result = BlerResult{};
	result.measurementMethod = qc.scanMethod;
	result.totalSectors = qc.totalSectors;
	result.graphStartLba = qc.graphStartLba;
	result.graphSectors = qc.graphSectors;
	result.totalSeconds = static_cast<int>(qc.totalSeconds);
	result.hasC1Data = !qc.c1Unverified && !qc.samples.empty();
	result.totalC1Errors = qc.totalC1;
	result.avgC1PerSecond = qc.avgC1PerSecond;
	result.c1 = qc.c1;
	result.c1Samples = C1Intervals(qc.samples);
	result.maxC1PerSample = qc.maxC1PerSample;
	result.totalC2Errors = qc.totalC2;
	result.avgC2PerSecond = qc.avgC2PerSecond;
	result.maxC2PerSecond = qc.maxC2PerSecond;
	result.c2Unverified = true;
	result.qualityRating = qc.qualityRating.empty() ? "UNKNOWN" : qc.qualityRating;
	result.pioneerVendorQuality = true;
	result.pioneerE22Total = qc.totalPioneerE22;
	result.pioneerE22AvgPerSecond = qc.avgPioneerE22PerSecond;
	result.pioneerE22Peak = qc.maxPioneerE22PerSecond;
	result.pioneerE22Observations = BuildQCheckCounterGraph(qc, &QCheckSample::pioneerE22);
	result.pioneerE22Rating = qc.pioneerE22Rating;
	// Carry the sustained-level statistics and scan-speed confidence across, so
	// the BLER-shaped report reaches the same verdict as the Q-Check report it
	// was derived from instead of re-deriving tiers from the raw peaks.
	result.peaks = qc.peaks;
	result.sustainedC1Rating = qc.sustainedC1Rating;
	CopyPioneerCdCheckEvidence(qc, result);

	result.perSecondC1.reserve(qc.samples.size());
	result.perSecondC2.reserve(qc.samples.size());
	result.perSecondPioneerE22.reserve(qc.samples.size());
	for (const auto& s : qc.samples) {
		result.perSecondC1.push_back({ s.lba, s.c1 });
		result.perSecondC2.push_back({ s.lba, s.c2 });
		result.perSecondPioneerE22.push_back({ s.lba, s.pioneerE22 });
		if (s.c1 > 0) result.totalC1Sectors++;
		if (s.c2 > 0) {
			result.totalC2Sectors++;
			if (s.c2 > result.maxC2InSingleSector) {
				result.maxC2InSingleSector = s.c2;
				result.worstSectorLBA = s.lba;
			}
		}
		ClassifyZone(s.lba, firstLBA, lastLBA, s.c2 > 0 ? 1 : 0, result.zoneStats);
	}

	return PioneerQualityFallbackResult::Completed;
}

void OpticalDrive::PrintC2ScanReport(const BlerResult& result, const DiscInfo&, int) {
    if (!result.quickC2 || !result.quickC2->completed) return;
    std::cout<<"\n"<<std::string(64,'=')<<"\n                 C2 ERROR SCAN REPORT\n"
             <<std::string(64,'=')<<'\n';
    QuickC2::Summary(std::cout,result,"  ");
    if (!result.quickC2->events.empty() || result.quickC2->ProbeWarning() || result.quickC2->ValidationRecovered()) {
        std::cout<<"\n  Scan details ("<<result.qualityRating<<")\n";
        QuickC2::Details(std::cout,result,"  ");
    }
    PrintC2Chart(result);
    QuickC2::Preview(std::cout,*result.quickC2);
    std::cout<<std::string(64,'=')<<'\n';
}

void OpticalDrive::PrintC2Chart(const BlerResult& result,int width,int height) {
    if (!result.quickC2 || !result.totalC2Errors) return;
    const auto graph=ScanQuality::BuildTimedCounterGraph(result.quickC2->intervals,
        result.graphStartLba,result.graphSectors,width);
    if (!graph.valid) return;
    Console::GraphOptions opts;
    opts.title="C2 Pointer Distribution";
    opts.subtitle="Disc position and peak pointers/sec. Gaps are unmeasured.";
    opts.width=width;
    opts.height=height;
    opts.unitSuffix="/sec";
    opts.severityLowThreshold=5;
    opts.severityHighThreshold=20;
    opts.severityLowLabel="1-4/sec low";
    opts.severityModerateLabel="5-19/sec moderate";
    opts.severityHighLabel="20+/sec high";
    Console::ConfigureTimedGraph(opts,graph);
    Console::DrawBarGraph(graph.values,(std::max)(1,result.maxC2PerSecond),opts,result.totalSeconds);
}

void OpticalDrive::ClassifyZone(DWORD lba, DWORD totalStart, ULONG totalEnd,
	int hasError, DiscZoneStats& zones) {
	DWORD range = totalEnd - totalStart;

	DWORD relative = lba - totalStart;
	double position = range ? static_cast<double>(relative) / range : 0;

	if (position < 0.33) {
		zones.innerSectors++;
		zones.innerErrors += hasError;
	}
	else if (position < 0.66) {
		zones.middleSectors++;
		zones.middleErrors += hasError;
	}
	else {
		zones.outerSectors++;
		zones.outerErrors += hasError;
	}
}

int OpticalDrive::CalculateClusterTolerance(int scanSpeed) {
	// scanSpeed typically ranges from 1-48x
	// Map to tolerance: slower speeds = tighter clusters (lower tolerance)
	//                   faster speeds = scattered sectors (higher tolerance)
	if (scanSpeed >= 40) return 8;      // Very fast: 8-sector window
	if (scanSpeed >= 24) return 7;      // Fast: 7-sector window
	if (scanSpeed >= 16) return 6;      // Medium-fast: 6-sector window
	if (scanSpeed >= 8) return 5;       // Medium: 5-sector window
	if (scanSpeed >= 4) return 4;       // Medium-slow: 4-sector window
	return 3;                           // Slow: 3-sector window (tight clustering)
}

void OpticalDrive::DetectErrorClusters(const std::vector<DWORD>& errorLBAs,
	std::vector<ErrorCluster>& clusters, int scanSpeed) {
	clusters.clear();
	if (errorLBAs.empty()) return;

	// Defensive: callers should pass sorted LBAs, but normalize here to avoid silent misclustering.
	std::vector<DWORD> sortedLBAs = errorLBAs;
	if (!std::is_sorted(sortedLBAs.begin(), sortedLBAs.end())) {
		std::sort(sortedLBAs.begin(), sortedLBAs.end());
	}

	int tolerance = CalculateClusterTolerance(scanSpeed);

	ErrorCluster current;
	current.startLBA = sortedLBAs[0];
	current.endLBA = sortedLBAs[0];
	current.errorCount = 1;

	for (size_t i = 1; i < sortedLBAs.size(); i++) {
		const DWORD next = sortedLBAs[i];

		// Overflow-safe window test.
		const bool inWindow =
			(next >= current.endLBA) &&
			(static_cast<uint64_t>(next) - static_cast<uint64_t>(current.endLBA) <=
				static_cast<uint64_t>(tolerance));

		// If the next error is within the adaptive tolerance window, extend the current cluster
		if (inWindow) {
			current.endLBA = next;
			current.errorCount++;
		}
		else {
			// Gap exceeds tolerance; finalize current cluster and start a new one
			clusters.push_back(current);
			current.startLBA = next;
			current.endLBA = next;
			current.errorCount = 1;
		}
	}
	// Don't forget the last cluster
	clusters.push_back(current);
}
