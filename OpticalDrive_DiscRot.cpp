#define NOMINMAX
#include "OpticalDrive.h"
#include "BalanceLocation.h"
#include "InterruptHandler.h"
#include "ConsoleColor.h"
#include "ConsoleGraph.h"
#include "QualityScanSession.h"
#include "DiscRotQuality.h"
#include "DiscFollowUp.h"
#include "DiscRotReadConsistency.h"
#include "ConsoleFormat.h"
#include "PioneerVendor.h"
#include <iostream>
#include <iomanip>
#include <sstream>
#include <vector>
#include <algorithm>
#include <cstring>
#include <cstdint>

// ============================================================================
// Disc Rot Detection
// ============================================================================

namespace {
// PioneerPureReadOffGuard and PioneerPerformanceModeGuard are now in
// PioneerVendor.h (shared with OpticalDrive_QCheck.cpp).

void RecalculateQCheckTotals(QCheckResult& result) {
	result.totalC1 = 0;
	result.totalC2 = 0;
	result.totalCU = 0;
	result.totalPioneerE22 = 0;
	result.maxC1PerSample = 0;
	result.maxC1SampleIndex = -1;
	result.maxC2PerSecond = 0;
	result.maxC2SecondIndex = -1;
	result.maxCUPerSecond = 0;
	result.maxPioneerE22PerSecond = 0;
	result.maxPioneerE22SecondIndex = -1;

	for (int i = 0; i < static_cast<int>(result.samples.size()); i++) {
		const auto& s = result.samples[i];
		result.totalC1 += s.c1;
		result.totalC2 += s.c2;
		result.totalCU += s.cu;
		result.totalPioneerE22 += s.pioneerE22;
		if (s.c1 > result.maxC1PerSample) {
			result.maxC1PerSample = s.c1;
			result.maxC1SampleIndex = i;
		}
		if (s.c2 > result.maxC2PerSecond) {
			result.maxC2PerSecond = s.c2;
			result.maxC2SecondIndex = i;
		}
		if (s.cu > result.maxCUPerSecond)
			result.maxCUPerSecond = s.cu;
		if (s.pioneerE22 > result.maxPioneerE22PerSecond) {
			result.maxPioneerE22PerSecond = s.pioneerE22;
			result.maxPioneerE22SecondIndex = i;
		}
	}

	ComputeTimedC1(result);
	const auto c2 = BuildQCheckCounterGraph(result, &QCheckSample::c2);
	const auto e22 = BuildQCheckCounterGraph(result, &QCheckSample::pioneerE22);
	result.avgC2PerSecond = c2.RateAvailable() ? c2.average : 0.0;
	result.avgPioneerE22PerSecond = e22.RateAvailable() ? e22.average : 0.0;
}

// The E22 tier thresholds used to be duplicated here and in
// OpticalDrive_QCheck.cpp. They now come from ScanResults.h / ScanQualityRating
// so the rot scan and the quality scan cannot disagree about the same disc, and
// both judge the sustained level instead of the raw peak.
}  // namespace

bool OpticalDrive::RunDiscRotScan(DiscInfo& disc, DiscRotAnalysis& result, int scanSpeed) {
	result = DiscRotAnalysis{};
    BalanceProbeEvidence evidence;
    ScopedBalanceReads monitor(m_drive,&evidence,true);
    Diagnostics::QualityMedium medium{disc.mediaIdentity};
    auto cancelled = [&] { return g_interrupt.IsInterrupted() || evidence.mediumChanged; };
    auto sameDisc = [&] {
        if (medium.Check(m_drive,evidence)) return true;
        std::cout << "\nDisc changed or unavailable. Refresh the disc before scanning again.\n";
        result.history={};
        if (evidence.mediumChanged) disc={};
        return false;
    };
	if (cancelled() || !m_drive.IsOpen()) return false;
	// Lock the tray for the multi-phase scan so an accidental eject can't abort it.
	std::optional<DriveDoorLockGuard> doorLock(std::in_place,m_drive);
	std::cout << "\n=== Disc Rot Detection Scan ===\n";
	std::cout << "This scan checks read reliability and heuristic degradation patterns.\n\n";

    auto audioRanges=Diagnostics::QualityAudioRanges(disc);
    if (audioRanges.empty() || !sameDisc()) {
        Console::Warning("No valid audio range for this disc. Scan incomplete.\n");
        return false;
    }
    const auto firstLBA=audioRanges.front().first, lastLBA=audioRanges.back().second;
    DWORD totalSectors=0;
    for (auto [first,last]:audioRanges) totalSectors+=last-first+1;
	DriveCapabilities cacheCaps;
	DetectDriveCapabilities(cacheCaps);
	if (cancelled() || !m_drive.IsOpen()) return false;
	const auto mode = Diagnostics::DiagnosticC2Mode(m_drive, cacheCaps);
	const bool hasC2 = mode != C2Mode::NotSupported;
	if (cancelled() || !m_drive.IsOpen()) return false;
	if (!hasC2) std::cout << "LIMITED - no READ CD C2 support. Checking audio readability and consistency.\n";

	auto cacheReader = [&](DiscRotAnalysis::PhaseStats& stats) {
		return [&](DWORD start, DWORD count, BYTE* data) {
			if (!m_drive.ReadSectorsAudioOnly(start, count, data)) return false;
			stats.cacheSectors += count;
			return true;
		};
	};
	result.discIdentity = Diagnostics::ScanDiscIdentity(disc);
	result.qualityRequestedSpeed = scanSpeed;
	std::optional<ScopedDriveSpeed> restoreSpeed(std::in_place,m_drive);
	std::vector<DWORD> errorLBAs;
	result.c2Unavailable=!hasC2;
    auto& history=result.history;
    history.layout=result.discIdentity;
    Diagnostics::HardwareSpeedEvidence primarySpeed,sampleSpeed;

	// ── Phase 0 (optional): C1 quality scan for early degradation ────
	// C1 errors are correctable — they reveal disc stress BEFORE C2
	// errors appear.  Available on Plextor, Pioneer, and LiteOn/MediaTek
	// drives that expose hardware quality-scan commands.
	QCheckResult c1Result;
	bool hasC1 = false;

	PioneerVendor pioneerProbe(m_drive);
	bool isPioneerDrive = pioneerProbe.IsPioneerDrive();
	result.pioneerDrive = isPioneerDrive;
	std::optional<PioneerPureReadOffGuard> pioneerPureReadGuard(std::in_place,m_drive,isPioneerDrive);
	std::optional<PioneerPerformanceModeGuard> pioneerPerfGuard(std::in_place,m_drive,isPioneerDrive);

    bool usePlextor = m_drive.SupportsQCheck(firstLBA,audioRanges.front().second);
    if (cancelled() || !m_drive.IsOpen()) return false;
	bool usePioneer = false;
	bool useLiteOn = false;

	if (!usePlextor) {
		usePioneer = m_drive.SupportsPioneerScan(audioRanges);
        if (!cancelled() && !usePioneer && !isPioneerDrive)
            useLiteOn=m_drive.SupportsLiteOnScan(firstLBA,audioRanges.front().second,&evidence);
    }
    result.qualityProbe.Capture(evidence);
    result.qualityProbe.Print(std::cout,"  ");
    if (cancelled() || !sameDisc()) return false;

	if (!m_drive.IsOpen()) { std::cout << "ERROR: Drive closed after scan cleanup failed. Reopen it.\n"; return false; }
	if (usePlextor || usePioneer || useLiteOn) {
		c1Result.supported = true;
		c1Result.scanMethod = usePlextor
			? "Plextor Q-Check (0xE9/0xEB)"
			: usePioneer ? "Pioneer (0x3B/0x3C)"
			: m_drive.LiteOnScanMethodName();
		c1Result.cuMeasured = usePlextor || (useLiteOn && m_drive.LiteOnScanMeasuresCu());
		c1Result.audioRanges=audioRanges;
		c1Result.totalSectors = totalSectors;
		c1Result.graphStartLba = firstLBA;
		c1Result.graphSectors = std::uint64_t{lastLBA} - firstLBA + 1;
		c1Result.totalSeconds = (c1Result.totalSectors + 74) / 75;

		std::cout << "Phase 0: C1 quality scan (early degradation detection)...\n";
		std::cout << "  Method: " << c1Result.scanMethod << "\n";

        result.qualitySpeedAccepted=m_drive.RequestSpeed(scanSpeed);

        c1Result.startup.Reset(firstLBA,(std::min)(Diagnostics::kQualityStartupSectors,audioRanges.front().second-firstLBA+1));
        c1Result.startupCacheCleared=Diagnostics::PrepareQualityScanCache(m_drive,audioRanges,
            firstLBA,firstLBA+c1Result.startup.plannedSectors-1,cacheCaps.bufferSizeKB,cancelled);
        result.qualityStartup=c1Result.startup;
        result.qualityStartupCacheCleared=c1Result.startupCacheCleared;
        if(cancelled())return false;
		QualityScanSession c1Session([&]() {
			return usePlextor ? m_drive.PlextorQCheckStop()
				: usePioneer ? m_drive.PioneerScanStop() : m_drive.LiteOnScanStop();
		});
		auto startRange = [&](DWORD first,DWORD last) {
			return usePlextor ? m_drive.PlextorQCheckStart(first,last)
				: usePioneer ? m_drive.PioneerScanStart(first,last) : m_drive.LiteOnScanStart(first,last,/*callerOwnsStop=*/true);
		};
		bool started = startRange(firstLBA,audioRanges.front().second);

		if (started) {
			c1Result.throughput.Begin(Diagnostics::ScanNowMs());
			const bool speedReady=Diagnostics::CaptureScanSpeedChecked(m_drive,c1Result.speed,cancelled);
			Diagnostics::QualityRangeCursor cursor(audioRanges);
			bool scanDone = false;
			bool c1Cancelled = !speedReady;
			bool c1Failed = false;
			std::string c1FailureReason;
			DWORD lastReportedLBA = DWORD(-1);
			auto lastLBAProgress = std::chrono::steady_clock::now();
			DWORD progressLBA = DWORD(-1);
			constexpr auto QCHECK_STALL_TIMEOUT = std::chrono::seconds(30);

			ProgressIndicator c1Progress(40);
			c1Progress.SetLabel("  C1 Scan");
			c1Progress.SetShowTransferRate(false);
			c1Progress.Start();

			while ((!scanDone || cursor.More()) && !c1Cancelled) {
				if (scanDone) {
					if (!cursor.Advance(c1Session,m_drive,startRange,cancelled)) {
						c1Failed=true;
						c1FailureReason="could not continue into the next audio range";
						break;
					}
					scanDone=false;
				}
				if (cancelled()) {
					c1Cancelled = true;
					break;
				}

                if (usePlextor && !m_drive.PlextorHasBufferedPoll())
					std::this_thread::sleep_for(std::chrono::milliseconds(500));

				if (cancelled()) { c1Cancelled = true; break; }
				int c1 = 0, c2 = 0, cu = 0;
				DWORD currentLBA = 0;
				DWORD measuredSectors = 0, requestedSectors = 0;
                bool sampleValid = usePlextor;

				bool pollOk = usePlextor
					? m_drive.PlextorQCheckPoll(c1, c2, cu, currentLBA, scanDone)
					: usePioneer
					? m_drive.PioneerScanPoll(c1, c2, cu, currentLBA, scanDone,
						&sampleValid, &measuredSectors)
					: m_drive.LiteOnScanPoll(c1, c2, cu, currentLBA, scanDone, &measuredSectors, &sampleValid, &requestedSectors);

                if (!pollOk && useLiteOn && sampleValid && !evidence.mediumChanged &&
                    RecordQualityPacket(c1Result,cursor,currentLBA,measuredSectors,c1,c2,cu,false,true,requestedSectors)) {
                    c1Failed=true;
                    c1FailureReason="counter reset failed after a valid packet";
                    break;
                }
                if (cancelled()) {
                    if (pollOk && sampleValid && !usePioneer && !evidence.mediumChanged && (cu || c2))
                        RecordQualityPacket(c1Result,cursor,currentLBA,measuredSectors,c1,c2,cu,false,false,requestedSectors);
                    c1Cancelled=true;
                    break;
                }
                if (!pollOk && usePioneer) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    if (cancelled()) { c1Cancelled = true; break; }
                    pollOk=m_drive.PioneerScanPoll(c1,c2,cu,currentLBA,scanDone,
							&sampleValid, &measuredSectors);
				}
				if (cancelled()) { c1Cancelled = true; break; }
				if (!pollOk) {
					c1Failed = true;
					std::ostringstream reason;
					reason << "lost communication or returned invalid positions";
					if (lastReportedLBA != DWORD(-1))
						reason << " after the sample at LBA " << lastReportedLBA;
					reason << " (" << AudioScanCoverage(c1Result).Describe() << ")";
					c1FailureReason = reason.str();
					break;
				}

				// Match Q-Check's completion ordering: detect LiteOn's positional
				// end marker before filtering empty, duplicate, or startup samples.


				auto pollTime = std::chrono::steady_clock::now();
				if (scanDone || progressLBA == DWORD(-1) || currentLBA > progressLBA) {
					progressLBA = currentLBA;
					lastLBAProgress = pollTime;
				}
				else if (pollTime - lastLBAProgress >= QCHECK_STALL_TIMEOUT) {
					c1Failed = true;
					c1FailureReason = "stalled for 30 seconds at LBA " +
						std::to_string(currentLBA);
					break;
				}
                if (!Diagnostics::CaptureScanSpeedChecked(m_drive,c1Result.speed,cancelled)) {
                    if (!usePioneer && sampleValid && !evidence.mediumChanged && (c2 || cu))
                        RecordQualityPacket(c1Result,cursor,currentLBA,measuredSectors,c1,c2,cu,false,false,requestedSectors);
                    c1Cancelled=true;
                    break;
                }
                if (usePlextor && measuredSectors==0 && currentLBA==0 && c1==0 && c2==0 && cu==0 && !scanDone)
                    continue;
                const auto decision=cursor.sequence.Observe(currentLBA,measuredSectors,c1,c2,cu,sampleValid);
                if (decision==Diagnostics::QualitySampleDecision::Invalid) {
                    c1Failed=true;c1FailureReason="invalid quality sample range, order or counter";break;
                }
                if (decision==Diagnostics::QualitySampleDecision::Ignore) {
                    if (sampleValid) RetainRepeatedErrors(c1Result,currentLBA,c2,cu,usePioneer,false);
                    continue;
                }
                lastReportedLBA=currentLBA;
                c1Result.throughput.Observe(measuredSectors,Diagnostics::ScanNowMs());
				QCheckSample sample;
				sample.lba = currentLBA;
				sample.measuredSectors = measuredSectors;
                sample.requestedSectors = requestedSectors;
				sample.elapsedMs = c1Result.throughput.endMs-c1Result.throughput.startMs;
				sample.c1 = c1;
				// Pioneer reports E22 here, not verified C2/E32. Keep it in the
				// diagnostic field so it cannot masquerade as a copy error.
				if (usePioneer)
					sample.pioneerE22 = c2;
				else
					sample.c2 = c2;
				sample.cu = cu;
				c1Result.samples.push_back(sample);
                c1Result.startup.Record(sample.lba,sample.measuredSectors,sample.c1,usePioneer?sample.pioneerE22:sample.c2,sample.cu);
				c1Result.totalC1 += sample.c1;
				c1Result.totalC2 += sample.c2;
				c1Result.totalCU += sample.cu;
				c1Result.totalPioneerE22 += sample.pioneerE22;
				int idx = static_cast<int>(c1Result.samples.size()) - 1;
				if (c1 > c1Result.maxC1PerSample) {
					c1Result.maxC1PerSample = c1;
					c1Result.maxC1SampleIndex = idx;
				}
				if (sample.c2 > c1Result.maxC2PerSecond) {
					c1Result.maxC2PerSecond = sample.c2;
					c1Result.maxC2SecondIndex = idx;
				}
				if (cu > c1Result.maxCUPerSecond)
					c1Result.maxCUPerSecond = cu;
				if (sample.pioneerE22 > c1Result.maxPioneerE22PerSecond) {
					c1Result.maxPioneerE22PerSecond = sample.pioneerE22;
					c1Result.maxPioneerE22SecondIndex = idx;
				}
				c1Progress.SetLabel("  C1 Scan " + Diagnostics::ScanSpeedText(c1Result.throughput.CurrentX()));

				if (currentLBA >= firstLBA) {
					int done = static_cast<int>(std::min<DWORD>(
						cursor.Progress(currentLBA,measuredSectors), c1Result.totalSectors));
					c1Progress.Update(done,
						static_cast<int>(c1Result.totalSectors));
				}
			}

			c1Result.throughput.Finish(Diagnostics::ScanNowMs());
			result.qualitySpeed=c1Result.speed;
			result.qualityThroughput=c1Result.throughput;
			// A failed stop or cancellation can end the workflow here. Keep
			// accepted samples, but only grade them after successful cleanup.
			DiscRot::RecordQualityEvidence(c1Result, false, result);
			const bool covered = scanDone && !c1Failed && result.qualityCoverage.Complete();
			const bool stopped = c1Session.StopOrClose([&] { m_drive.CloseAfterScanFailure(); });
			c1Cancelled = c1Cancelled || cancelled();
			c1Progress.Finish(stopped && !c1Cancelled && covered, static_cast<int>(c1Result.totalSectors));
			if (!stopped || c1Cancelled) {
				if (result.qualityCUCount || result.qualityC2Count) {
					std::cout << "\nWARNING: Partial quality scan recorded C2 corrections=" << result.qualityC2Count
						<< ", CU=" << (result.qualityCuMeasured ? std::to_string(result.qualityCUCount) : "unmeasured")
						<< ". Back up and verify the audio.\n";
				}
				if (!stopped) {
					std::cout << "\nERROR: Could not stop C1 scan. Remaining Disc Rot checks cancelled. Reopen the drive.\n";
					return false;
				}
				m_drive.SetSpeed(0);
				std::cout << "*** Disc rot scan cancelled ***\n";
				return false;
			}
			if (c1Failed) {
				std::cout << "  C1 quality scan " << c1FailureReason
					<< "; partial raw counts retained, C1 rates and ratings withheld.\n";
			}

			RecalculateQCheckTotals(c1Result);

			hasC1 = covered && (c1Result.totalC1 > 0 ||
				c1Result.totalC2 > 0 || c1Result.totalCU > 0 || c1Result.totalPioneerE22 > 0);
			c1Result.c1Unverified = !hasC1;
			if (!c1Failed && !covered)
				std::cout << "  Phase 0 coverage incomplete or unverified. Raw counters retained without a grade.\n";
			if (covered && !hasC1)
				std::cout << "  C1 NOT RATED: all counters are zero; measurement unverified.\n";

			// Same sustained-level statistics the quality scan computes, from
			// the same helper, so both scans rate this disc identically. Only
			// used for pattern analysis when the phase completed with activity.
			// RecordQualityEvidence retains raw totals separately for partial phases.
			if (hasC1) {
				ComputeScanPeakContext(c1Result.samples, c1Result.speed.ActualSpeed(), c1Result.peaks);
				ComputeTimedC1(c1Result);
				result.peaks = c1Result.peaks;
			}
			if (covered) DiscRot::RecordQualityEvidence(c1Result, true, result);
            if (!usePioneer && c1Result.totalC2 && !c1Failed) {
                const bool ok=RecheckC2(c1Result,cacheCaps.bufferSizeKB,medium,evidence,audioRanges);
                c1Result.probe=result.qualityProbe;
                result.qualityRecheck.Capture(c1Result,Diagnostics::BalanceLocations(disc));
                if (!ok) {
                    if (evidence.mediumChanged) sameDisc();
                    result.qualityRecheck.report.Print(std::cout,"  ");
                    return false;
                }
            }
			if (hasC1)
				std::cout << "\r  C1 scan complete: " << c1Result.samples.size()
				<< " samples, avg C1=" << std::fixed << std::setprecision(1)
				<< (c1Result.c1.RateAvailable() ? std::to_string(c1Result.avgC1PerSecond) + "/sec" : "unavailable (duration unknown)") << "\n\n";
		}
		else {
			if (!c1Session.StopOrClose([&] { m_drive.CloseAfterScanFailure(); })) {
				std::cout << "  ERROR: C1 cleanup failed; drive closed before further checks.\n";
				return false;
			}
			DiscRot::RecordQualityEvidence(c1Result, false, result);
			std::cout << "  C1 quality scan could not start; continuing with "
				"the independent audio checks.\n";
		}
	}
	else {
		std::cout << "  (C1 scan not available - drive lacks quality scan support)\n";
		std::cout << "  (Continuing with the available read checks)\n\n";
	}

	// ── Phase 0b: Pioneer uncorrectable cross-check (CD Check 0xE6) ───
	// On Pioneer the vendor scan (Phase 0) has no CU counter and the per-sector
	// READ CD C2 area (Phase 1 below) reads all-zero, so uncorrectable data would
	// otherwise be invisible here. The CD Check protocol measures it directly.
	// Data loss is the strongest rot signal, so a non-zero result escalates the
	// verdict after the pattern analysis. Fast no-op on firmware that dropped the
	// protocol (e.g. BDR-S13U).
	//
	// E22 and E32 are distinct outcomes, so a clean E22/C1 profile cannot prove
	// that CU is absent. Always attempt the cross-check; unsupported firmware
	// such as BDR-S13U rejects the start command quickly and remains unmeasured.
    if (cancelled() || !sameDisc()) return false;
	if (isPioneerDrive) {
		// Disc Rot still has audio reads ahead. Require a clean exit from
		// inspection mode before issuing any of them, even after valid data.
		PioneerCdCheckSummary summary;
        const bool complete = RunPioneerCdCheckMeasurement(disc,PioneerCdCheckScanMode::Full,summary,"  CD Check",{},true);
        evidence.mediumChanged |= summary.mediumChanged;
        result.pioneerCdCheckRun=complete && !summary.cleanupFailed && !summary.mediumChanged;
        result.pioneerCdCheckPartial=!result.pioneerCdCheckRun && (summary.validSamples || summary.worstC2Bytes);
		result.pioneerCdCheckC1Frames = summary.worstC1Frames;
		result.pioneerCdCheckC2Bytes = summary.worstC2Bytes;
		if (summary.cleanupFailed) {
			if (HasPioneerCdCheckLoss(result))
				std::cout << "\n*** " << PioneerCdCheckStatus(result) << " ***\n"
					<< result.pioneerCdCheckC2Bytes << " uncorrectable bytes in the worst observed window. "
					<< "Back up the disc immediately and verify the audio.\n";
			std::cout << "\nERROR: Pioneer CD Check cleanup failed. Reopen the drive before continuing.\n";
			m_drive.Close();
			return false;
		}
		if (g_interrupt.IsInterrupted()) {
			m_drive.SetSpeed(0);
			std::cout << "\n*** Disc rot scan cancelled during CD Check cross-check ***\n";
			return false;
		}
		std::cout << "\n";
	}

	if (cancelled() || !m_drive.IsOpen()) return false;
	const auto primaryStart = Diagnostics::ScanNowMs();
    std::cout<<(hasC2 ? "Phase 1: C2 pointer distribution scan...\n" : "Phase 1: audio readability scan...\n");
	m_drive.SetSpeed(scanSpeed);

	ProgressIndicator progress(40);
	progress.SetLabel(hasC2 ? "  C2 Scan" : "  Audio Scan");
	progress.SetCdSpeedUnits(true);
	progress.Start();

	ScsiDrive::C2ReadOptions c2Opts;
	c2Opts.countBytes = true;
    auto read=[&](DWORD at,BYTE* bytes,int& c2) {
        c2=0;
        return hasC2 ? m_drive.ReadSectorWithC2Ex(at,bytes,nullptr,c2,nullptr,c2Opts)
                     : m_drive.ReadSectorAudioOnly(at,bytes);
    };

	DWORD scannedSectors = 0;
	int maxC2InSector = 0;
	const int c2BucketCount = std::max(1, static_cast<int>((totalSectors + 74) / 75));
	std::vector<int> discRotC2PerSecond(c2BucketCount, 0);
	std::vector<int> discRotReadFailuresPerSecond(c2BucketCount, 0);
	int pioneerTransientC2 = 0;
	if (hasC2 && isPioneerDrive) {
		std::cout << "  [Pioneer] C2-positive sectors will be verified with a second read.\n";
	}
	for (const auto& [start, end] : audioRanges) {
		for (DWORD first = start; first <= end;) {
			const DWORD count = (std::min)(DWORD(DiscRot::kMaxBatch), end - first + 1);
			const auto rows = DiscRot::ReadPhase1Group(first, count, isPioneerDrive,
				audioRanges, cacheCaps.bufferSizeKB, read, cacheReader(result.primary), cancelled);
			if (rows.empty() || cancelled()) { progress.Finish(false); return false; }
			DWORD lba = first;
			for (const auto& sector : rows) {
				const size_t secIdx = scannedSectors / 75;
				DiscRot::RecordPhase1Evidence(sector, result);
				if (scannedSectors % 4500 == 0 &&
					!Diagnostics::CaptureScanSpeedChecked(m_drive, primarySpeed, cancelled)) {
					progress.Finish(false);
					return false;
				}
				if (sector.observedC2) history.sites[lba]|=Diagnostics::C2;
				if (sector.HasUnrecoveredFailure()) history.sites[lba]|=Diagnostics::Failure;
				if (sector.recoveredReadFailure) history.sites[lba]|=Diagnostics::Recovered;
				if (sector.differingAudio) history.sites[lba]|=Diagnostics::Different;
				if (sector.transientC2) ++pioneerTransientC2;
				if (sector.HasUnrecoveredFailure()) ++discRotReadFailuresPerSecond[secIdx];
				const bool hasError = sector.HasUnrecoveredFailure() || sector.c2Errors > 0;
				ClassifyZone(lba, firstLBA, lastLBA, hasError ? 1 : 0, result.zones);
				if (hasError) errorLBAs.push_back(lba);
				if (sector.c2Errors > 0) {
					discRotC2PerSecond[secIdx] += sector.c2Errors;
					maxC2InSector = std::max(maxC2InSector, sector.c2Errors);
				}

				++scannedSectors;
				++lba;
			}
			first += count;
			progress.Update(static_cast<int>(scannedSectors), static_cast<int>(totalSectors));
		}
	}
	progress.Finish(true);
	if (pioneerTransientC2 > 0) {
		std::cout << "  [Pioneer] Retained warning for " << pioneerTransientC2
			<< " transient C2 sector" << (pioneerTransientC2 == 1 ? "" : "s")
			<< " not reproduced on cache-cleared verification read.\n";
	}
	if (result.recoveredReadFailures > 0) {
		std::cout << "  [Pioneer] Recovered " << result.recoveredReadFailures
			<< " transient read failure" << (result.recoveredReadFailures == 1 ? "" : "s")
			<< " on verification read.\n";
	}

	if (!Diagnostics::CaptureScanSpeedChecked(m_drive, primarySpeed, cancelled)) return false;
	result.primary.elapsedMs = Diagnostics::ScanNowMs() - primaryStart;
	std::sort(errorLBAs.begin(), errorLBAs.end());
	DetectErrorClusters(errorLBAs, result.clusters, scanSpeed);
	result.maxC2InSingleSector = maxC2InSector;

	// Reuse the exact track-anchored zone grid for progress and for the three sweeps.
	const auto sites = DiscRot::AdaptiveSites(disc, audioRanges, result.zones);
	const auto adaptiveStart = Diagnostics::ScanNowMs();
	std::cout << "\nPhase 2: Adaptive read consistency check (" << sites.size()
		<< " samples, three reads each)...\n";
	if (cacheCaps.bufferSizeKB <= 0)
		std::cout << "  Drive buffer capacity is unknown. Matching rereads will remain unverified.\n";
	else
		std::cout << "  Clearing the " << cacheCaps.bufferSizeKB
			<< " KiB drive buffer between groups of reads at the same addresses.\n";
	m_drive.SetSpeed(scanSpeed);
	progress.SetLabel("  Adaptive Check");
	progress.SetShowTransferRate(false);
	progress.Start();
	const bool completed = DiscRot::AdaptiveCheck(m_drive, result, audioRanges, sites,
		cacheCaps.bufferSizeKB, sampleSpeed, cacheReader(result.adaptive), cancelled,
		[&](size_t done) { progress.Update(int(done), int(sites.size() * 3)); });
	result.adaptive.elapsedMs = Diagnostics::ScanNowMs() - adaptiveStart;
	progress.Finish(completed);
	if (!completed) {
		std::cout << "\n*** Disc rot scan cancelled during consistency check ***\n";
		return false;
	}

	const auto targets = DiscRot::Targets(result, audioRanges);
	const auto confirmationStart = Diagnostics::ScanNowMs();
	if (!targets.empty()) {
		std::cout << "\nPhase 3: confirming " << targets.size() << " suspect and neighboring sectors in three passes.\n";
		progress.SetLabel("  Confirmation");
		progress.Start();
	}
	const bool confirmed = DiscRot::FollowUp(m_drive, disc, result, audioRanges, targets,
		Diagnostics::FollowUpSpeeds(scanSpeed, cacheCaps.supportedReadSpeeds), read,
		cacheCaps.bufferSizeKB, cacheReader(result.confirmation), cancelled,
		[&](size_t done) { progress.Update(int(done), int(targets.size() * 3)); });
	result.confirmation.elapsedMs = Diagnostics::ScanNowMs() - confirmationStart;
	if (!targets.empty()) progress.Finish(confirmed);
	if (!confirmed) return false;
    history.method=Diagnostics::ReadMethod(mode)+" / grouped rereads v1 / "+result.qualityScanMethod+
        " / buffer KiB "+std::to_string(cacheCaps.bufferSizeKB);
    history.speeds="request "+std::to_string(scanSpeed)+" (0=max), primary "+std::to_string(primarySpeed.ActualSpeed())+
        "x, adaptive "+std::to_string(sampleSpeed.ActualSpeed())+"x (0=unconfirmed)";
    if (result.qualityCountersRecorded)
        history.speeds+=", vendor "+std::to_string(result.qualitySpeed.ActualSpeed())+"x";
    history.comparable=primarySpeed.ActualSpeed()>0 && sampleSpeed.ActualSpeed()>0 &&
        !result.qualityProbe.Warning() && !DiscRot::QualityPhaseLimited(result) &&
        (!result.qualityCountersRecorded || result.qualitySpeed.ActualSpeed()>0) &&
        scannedSectors==totalSectors && size_t(result.totalRereadTests)==sites.size() && !result.consistencyUnverifiedSamples;
    m_drive.SetSpeed(scanSpeed);
    Diagnostics::Identify(history,m_drive,cacheCaps,audioRanges,cancelled);
    // Restoration and unlock can consume the last media-change notification.
    pioneerPerfGuard.reset();
    pioneerPureReadGuard.reset();
    restoreSpeed.reset();
    doorLock.reset();
    if (!sameDisc() || cancelled()) return false;

	AnalyzeErrorPatterns(errorLBAs, result);
    history.clusters=int(result.clusters.size());

	// ── Factor C1 data into rot assessment ───────────────────────────
	if (hasC1) {
		AnalyzeC1RotPatterns(c1Result, firstLBA, lastLBA, result);
	}

	// Read evidence takes precedence over the absence of spatial patterns.
	DiscRot::Finalize(result);

	PrintDiscRotReport(result);

	// Print C1 graph if available
	if (!c1Result.samples.empty()) {
		const auto c1Graph = BuildQCheckCounterGraph(c1Result, &QCheckSample::c1);
		const auto& c1Values = c1Graph.values;

		int maxC1 = 1;
		for (int v : c1Values)
			if (v > maxC1) maxC1 = v;

		// Ensure the chart is tall enough to show the Red Book reference line
		if (!c1Graph.rawCounts && maxC1 < 250) maxC1 = 250;

		Console::GraphOptions c1Opts;
		c1Opts.title = "C1 Quality Profile";
		c1Opts.subtitle = c1Graph.rawCounts ? "Recorded C1 counts per sample; per-second rate unavailable"
			: "C1 = corrected errors - early warning for degradation";
		c1Opts.width = 60;
		c1Opts.height = 10;
		Console::ConfigureC1Graph(c1Opts);
		Console::ConfigureTimedGraph(c1Opts, c1Graph);


		const auto& buckets = c1Graph.values;
		if (c1Graph.valid)
			Console::DrawBarGraph(buckets, maxC1, c1Opts, c1Result.totalSeconds);

		// Pioneer E22 uses the same source samples as the numeric summary. Show
		// it separately from C1 and C2 because it is diagnostic-only.
		if (usePioneer) {
			const auto e22Graph = BuildQCheckCounterGraph(c1Result, &QCheckSample::pioneerE22);
			int peakE22 = e22Graph.valid ? *std::max_element(e22Graph.values.begin(), e22Graph.values.end()) : 0;
			if (e22Graph.valid && (peakE22 > 0 || e22Graph.rawCounts)) {
				Console::GraphOptions e22Opts;
				e22Opts.title = "Disc Rot Pioneer E22 Profile (Diagnostic Only)";
				e22Opts.subtitle = e22Graph.rawCounts ? "Recorded E22 counts per sample; diagnostic only; per-second rate unavailable"
					: "E22 distribution used for early-warning pattern analysis; not C2/CU";
				e22Opts.width = 60;
				e22Opts.height = 10;
				e22Opts.unitSuffix = "/sec";
				e22Opts.severityLowThreshold = 25;
				e22Opts.severityHighThreshold = 100;
				e22Opts.severityLowLabel = "1-24/sec low";
				e22Opts.severityModerateLabel = "25-99/sec elevated";
				e22Opts.severityHighLabel = "100+/sec heavy";
				Console::ConfigureTimedGraph(e22Opts, e22Graph);
				const auto& e22Buckets = e22Graph.values;
				peakE22 = *std::max_element(e22Buckets.begin(), e22Buckets.end());
				Console::DrawBarGraph(e22Buckets, std::max(peakE22, e22Graph.rawCounts ? 1 : 100),
					e22Opts, c1Result.totalSeconds);
			}
		}
	}

	// Phase 1 distribution: show retained positive C2 activity (Pioneer
	// positives are re-read when possible). A zero-only
	// Pioneer bitmap is deliberately not rendered as a green clean graph.
	int peakDiscRotC2 = *std::max_element(discRotC2PerSecond.begin(), discRotC2PerSecond.end());
	if (peakDiscRotC2 > 0) {
		Console::GraphOptions graphOptions;
		graphOptions.title = "Disc Rot C2 Pointer Distribution";
		graphOptions.subtitle = "Retained C2 pointer activity per second during Phase 1";
		graphOptions.width = 60;
		graphOptions.height = 10;
		graphOptions.unitSuffix = "/sec";
		graphOptions.severityLowThreshold = 5;
		graphOptions.severityHighThreshold = 20;
		graphOptions.severityLowLabel = "1-4/sec low";
		graphOptions.severityModerateLabel = "5-19/sec moderate";
		graphOptions.severityHighLabel = "20+/sec high";
		auto c2Buckets = Console::BucketData(discRotC2PerSecond, graphOptions.width);
		Console::DrawBarGraph(c2Buckets, peakDiscRotC2, graphOptions,
			static_cast<DWORD>(discRotC2PerSecond.size()));
	}
    else if (!hasC2) std::cout<<"\n  C2 graph unavailable in audio-only mode.\n";
	else if (isPioneerDrive) {
		Console::SetColorRGB(Console::Theme::YellowR, Console::Theme::YellowG, Console::Theme::YellowB);
		std::cout << "\n  Disc Rot C2 graph omitted: Pioneer returned a zero-only READ CD C2 series;\n"
			<< "  that bitmap is not trusted as proof of a clean disc.\n";
		Console::Reset();
	}
	else {
		Console::SetColorRGB(Console::Theme::GreenR, Console::Theme::GreenG, Console::Theme::GreenB);
		std::cout << "\n  " << Console::Sym::Check << " No C2 pointers reported during Disc Rot Phase 1; graph omitted.\n";
		Console::Reset();
	}

	int peakReadFailures = *std::max_element(
		discRotReadFailuresPerSecond.begin(), discRotReadFailuresPerSecond.end());
	if (peakReadFailures > 0) {
		Console::GraphOptions failOpts;
		failOpts.title = "Disc Rot Read-Failure Distribution";
		failOpts.subtitle = "Failed sector reads per second; kept separate from measured C2";
		failOpts.width = 60;
		failOpts.height = 8;
		failOpts.unitSuffix = "/sec";
		auto failBuckets = Console::BucketData(discRotReadFailuresPerSecond, failOpts.width);
		Console::DrawBarGraph(failBuckets, peakReadFailures, failOpts,
			static_cast<DWORD>(discRotReadFailuresPerSecond.size()));
	}

	return true;
}

// ============================================================================
// Helper Functions
// ============================================================================

bool OpticalDrive::TestReadConsistency(DWORD lba, int passes, int& mismatchCount,
	const std::vector<std::pair<DWORD, DWORD>>& audioRanges, int bufferSizeKB, bool& cacheCleared) {
	auto cancelled = []() { return g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey(); };
	const auto checked = DiscRot::CheckReadConsistency(lba, passes,
		[&](DWORD sector, BYTE* data) { return m_drive.ReadSectorAudioOnly(sector, data); },
		[&](DWORD sector) {
			return DiscRot::EvictAudioCache(sector, audioRanges, bufferSizeKB,
				[&](DWORD start, DWORD count, BYTE* data) { return m_drive.ReadSectorsAudioOnly(start, count, data); },
				cancelled);
		}, cancelled);
	mismatchCount = checked.mismatches;
	cacheCleared = checked.cacheCleared;
	return checked.readable;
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

void OpticalDrive::AnalyzeErrorPatterns(const std::vector<DWORD>& errorLBAs,
	DiscRotAnalysis& analysis) {
	analysis.readInstability = analysis.inconsistencyRate > 5.0;
	if (errorLBAs.empty()) {
		analysis.rotRiskLevel = AssessRotRisk(analysis);
		return;
	}

	if (analysis.zones.outerSectors > 0 && analysis.zones.innerSectors > 0) {
		double outerRate = analysis.zones.OuterErrorRate();
		double innerRate = analysis.zones.InnerErrorRate();
		analysis.edgeConcentration =
			(outerRate > innerRate * 2.0 && outerRate > 1.0) ||
			(innerRate > outerRate * 2.0 && innerRate > 1.0);
	}

	analysis.progressivePattern = analysis.zones.innerSectors > 0 &&
		analysis.zones.middleSectors > 0 && analysis.zones.outerSectors > 0 &&
		analysis.zones.InnerErrorRate() < analysis.zones.MiddleErrorRate() &&
		analysis.zones.MiddleErrorRate() < analysis.zones.OuterErrorRate() &&
		analysis.zones.OuterErrorRate() > 0.5;

	int smallClusters = 0;
	for (const auto& c : analysis.clusters) {
		if (c.size() <= 3) smallClusters++;
	}
	analysis.pinholePattern = (smallClusters > 10) &&
		(smallClusters > static_cast<int>(analysis.clusters.size()) / 2);

	analysis.rotRiskLevel = AssessRotRisk(analysis);
}

std::string OpticalDrive::AssessRotRisk(const DiscRotAnalysis& analysis) {
	return DiscRot::AssessPatternRisk(analysis);
}

void OpticalDrive::PrintDiscRotReport(const DiscRotAnalysis& analysis) {
	using namespace Console;

	std::cout << "\n";
	SetColorRGB(Theme::CyanR, Theme::CyanG, Theme::CyanB);
	std::cout << Sym::TopLeft;
	for (int i = 0; i < 58; i++) std::cout << Sym::Horizontal;
	std::cout << Sym::TopRight << "\n";
	Heading("  DISC ROT ANALYSIS REPORT\n");
	SetColorRGB(Theme::CyanR, Theme::CyanG, Theme::CyanB);
	std::cout << Sym::BottomLeft;
	for (int i = 0; i < 58; i++) std::cout << Sym::Horizontal;
	std::cout << Sym::BottomRight << "\n";
	Reset();
	std::cout << "\n--- C1 Observations ---\n";
	std::cout << "  Disc layout: " << analysis.discIdentity << "\n";
    if (!analysis.qualityScanMethod.empty()) Diagnostics::PrintQualitySpeed(std::cout,"  Phase 0 ",analysis.qualityRequestedSpeed,true,analysis.qualitySpeedAccepted);
	Diagnostics::PrintScanTelemetry(std::cout,analysis.qualitySpeed,analysis.qualityThroughput);
    std::cout << "  Sample grid: 75 sectors, origin LBA " << analysis.qualityStartup.firstLba << "\n"
        << "  Startup cache preparation: " << (analysis.qualityStartupCacheCleared?"completed before scan start":"UNVERIFIED") << "\n";
    Diagnostics::PrintQualityStartup(std::cout,analysis.qualityStartup,
        analysis.qualityScanMethod.find("Pioneer")!=std::string::npos?"E22":"C2",analysis.qualityCuMeasured,true);
	ScanQuality::PrintC1Summary(std::cout, analysis.c1, analysis.c1RequestedSectors);
	DiscRot::PrintReadEvidence(std::cout, analysis, "  ");

	// Same measurement-confidence header the quality scan prints, so the two
	// reports state their limits in the same words.
	if (analysis.peaks.scanSpeedX > 0) {
		std::cout << "\n";
		std::cout << "  Drive-reported speed: ~" << analysis.peaks.scanSpeedX << "x\n";
		std::cout << "  Peak confidence: "
			<< ScanQuality::ConfidenceLabel(analysis.peaks.PeakConfidence()) << "\n";
		ScanQuality::PrintConfidenceCaveat(std::cout,
			analysis.peaks.PeakConfidence(), "    ");
	}

	std::cout << "\n";
	Heading("  Zone Error Rates\n");
	SetColorRGB(Theme::DimR, Theme::DimG, Theme::DimB);
	std::cout << "  (Scanned audio span divided into three LBA zones)\n\n";
	Reset();

	auto printZone = [](const char* label, double rate, int errors, int sectors) {
		using namespace Console;

		if (!sectors) {
			std::cout << "  " << label << "No audio in this zone.\n";
			return;
		}
		// Fill scales with rate (capped at 10% = full bar). Severity scales
		// with rate too, but uses a finer-grained scale (5% = full red).
		double fillFrac = std::min(1.0, rate / 10.0);
		double severity = std::min(1.0, rate / 5.0);

		std::ostringstream suffix;
		suffix << std::fixed << std::setprecision(2) << rate << "%  ("
			<< errors << "/" << sectors << ")  ";
		if (rate > 5.0) suffix << Sym::Cross << " severe";
		else if (rate > 1.0) suffix << Sym::Warn << " moderate";
		else suffix << "low observed error rate";

		DrawScoreBar(label, fillFrac, severity, 30, suffix.str());
		};

	printZone("Inner  (0-33%):  ", analysis.zones.InnerErrorRate(),
		analysis.zones.innerErrors, analysis.zones.innerSectors);
	printZone("Middle (33-66%): ", analysis.zones.MiddleErrorRate(),
		analysis.zones.middleErrors, analysis.zones.middleSectors);
	printZone("Outer  (66-100%):", analysis.zones.OuterErrorRate(),
		analysis.zones.outerErrors, analysis.zones.outerSectors);

	std::cout << "\n";
	Heading("  Error Clusters\n");
	Reset();
	std::cout << "  Total clusters:  " << analysis.clusters.size() << "\n";
	if (!analysis.clusters.empty()) {
		int maxSize = 0;
		for (const auto& c : analysis.clusters)
			if (c.size() > maxSize) maxSize = c.size();
		std::cout << "  Largest cluster: " << maxSize << " sectors";
		if (maxSize > 100) { Error("  (large error region; cause unconfirmed)"); }
		else if (maxSize > 20) { Warning("  (localized read problems; cause unconfirmed)"); }
		else { std::cout << "  (small error region; cause unconfirmed)"; }
		std::cout << "\n";
	}

	std::cout << "\n";
	Heading("  Disc Rot Indicators\n");
	Reset();

	auto indicator = [](bool v, const char* yesExplain, const char* noExplain) {
		using namespace Console;
		if (v) {
			SetColorRGB(Theme::RedR, Theme::RedG, Theme::RedB);
			std::cout << Sym::Cross << " YES  - " << yesExplain;
		}
		else {
			SetColorRGB(Theme::GreenR, Theme::GreenG, Theme::GreenB);
			std::cout << Sym::Check << " NO   - " << noExplain;
		}
		Reset();
		std::cout << "\n";
		};

	std::cout << "  Edge concentration:  ";
	indicator(analysis.edgeConcentration,
		"Errors concentrated at ends of the scanned audio span; cause unconfirmed",
		"Errors not edge-concentrated");
	std::cout << "  Progressive pattern: ";
	indicator(analysis.progressivePattern,
		"Error rate increases toward the end of the scanned audio span; cause unconfirmed",
		"No progressive error increase");
	std::cout << "  Pinhole pattern:     ";
	indicator(analysis.pinholePattern,
		"Small scattered error clusters; pitting is not established",
		"Small-cluster threshold not met; physical pinholes were not assessed");
	std::cout << "  Read instability:    ";
	if (analysis.readInstability) {
		SetColorRGB(Theme::RedR, Theme::RedG, Theme::RedB);
		std::cout << Sym::Cross << " YES  - Sampled rereads differ or fail ("
			<< static_cast<int>(analysis.inconsistencyRate) << "% unstable)\n";
	}
	else {
		if (analysis.totalRereadTests == 0 || analysis.consistencyUnverifiedSamples > 0)
			Warning("UNKNOWN - cache eviction was not established for all rereads\n");
		else if (analysis.inconsistentSectors > 0)
			std::cout << "Below threshold, but " << analysis.inconsistentSectors << " sampled rereads differed or failed\n";
		else
			std::cout << "No differences observed in sampled rereads\n";
	}
	Reset();

	if (analysis.pioneerQualityScanRun) {
		std::cout << "\n  Pioneer E22:        " << analysis.pioneerE22Total << " total, "
			<< ScanQuality::CounterAverageText(analysis.pioneerE22Observations)
			<< " avg, " << ScanQuality::CounterPeakText(analysis.pioneerE22Observations) << " peak"
			<< " [" << analysis.pioneerE22Rating << "]\n";
		std::cout << "                       Diagnostic only; E22 is not a verified C2/CU result.\n";
	}

	// Pioneer CD Check (0xE6) uncorrectable cross-check — real data-loss signal
	// that the vendor scan and per-sector C2 can't see on Pioneer drives.
	if (analysis.pioneerDrive) {
		std::cout << "  Uncorrectable:       ";
		if (analysis.pioneerCdCheckPartial) {
			if (HasPioneerCdCheckLoss(analysis)) SetColorRGB(Theme::RedR, Theme::RedG, Theme::RedB);
			else SetColorRGB(Theme::YellowR, Theme::YellowG, Theme::YellowB);
			std::cout << PioneerCdCheckStatus(analysis) << " ("
				<< analysis.pioneerCdCheckC2Bytes << " bytes, worst observed window)\n";
		}
		else if (!analysis.pioneerCdCheckRun) {
			SetColorRGB(Theme::YellowR, Theme::YellowG, Theme::YellowB);
			std::cout << "NOT MEASURED - Pioneer CD Check unavailable or incomplete; CU/E32 unknown\n";
		}
		else if (analysis.pioneerCdCheckC2Bytes > 0) {
			SetColorRGB(Theme::RedR, Theme::RedG, Theme::RedB);
			std::cout << Sym::Cross << " YES  - " << analysis.pioneerCdCheckC2Bytes
				<< " C2-uncorrectable byte(s), worst window (Pioneer CD Check) - data loss\n";
		}
		else {
			SetColorRGB(Theme::GreenR, Theme::GreenG, Theme::GreenB);
			std::cout << Sym::Check << " NO   - No uncorrectable data reported (Pioneer CD Check 0xE6)\n";
		}
		Reset();
	}

	std::cout << "\n";
	Heading("  Risk Assessment\n");
	Reset();
	std::cout << "  Preservation Risk (heuristic): ";
	if (analysis.rotRiskLevel == "CRITICAL" || analysis.rotRiskLevel == "HIGH")
		SetColorRGB(Theme::RedR, Theme::RedG, Theme::RedB);
	else if (analysis.rotRiskLevel == "MODERATE")
		SetColorRGB(Theme::YellowR, Theme::YellowG, Theme::YellowB);
	else
		SetColorRGB(Theme::GreenR, Theme::GreenG, Theme::GreenB);
	std::cout << "\033[1m" << analysis.rotRiskLevel << "\033[22m\n";
	Reset();

	if (!analysis.recommendation.empty()) {
		SetColorRGB(Theme::CyanR, Theme::CyanG, Theme::CyanB);
		std::cout << "\n  " << Sym::Arrow << " " << analysis.recommendation << "\n";
		Reset();
	}

	SetColorRGB(Theme::CyanR, Theme::CyanG, Theme::CyanB);
	std::cout << Sym::BottomLeft;
	for (int i = 0; i < 58; i++) std::cout << Sym::Horizontal;
	std::cout << Sym::BottomRight << "\n";
	Reset();
}

bool OpticalDrive::SaveDiscRotLog(const DiscRotAnalysis& analysis, const std::wstring& path) {
	FILE* f = nullptr;
	if (_wfopen_s(&f, path.c_str(), L"w") != 0 || !f)
		return false;

	fprintf(f, "# ==============================\n");
	fprintf(f, "# Disc Rot Analysis Report\n");
	std::ostringstream c1Summary;
	c1Summary << "# Disc layout: " << analysis.discIdentity << "\n";
    if (!analysis.qualityScanMethod.empty()) Diagnostics::PrintQualitySpeed(c1Summary,"# Phase 0 ",analysis.qualityRequestedSpeed,true,analysis.qualitySpeedAccepted);
	Diagnostics::PrintScanTelemetry(c1Summary,analysis.qualitySpeed,analysis.qualityThroughput,"# ");
    c1Summary << "# Sample grid: 75 sectors, origin LBA " << analysis.qualityStartup.firstLba << "\n"
        << "# Startup cache preparation: " << (analysis.qualityStartupCacheCleared?"completed before scan start":"UNVERIFIED") << "\n";
    Diagnostics::PrintQualityStartup(c1Summary,analysis.qualityStartup,
        analysis.qualityScanMethod.find("Pioneer")!=std::string::npos?"E22":"C2",analysis.qualityCuMeasured,true,"# ");
	ScanQuality::PrintC1Summary(c1Summary, analysis.c1, analysis.c1RequestedSectors, "# ");
	DiscRot::PrintReadEvidence(c1Summary, analysis, "# ");
	fputs(c1Summary.str().c_str(), f);
	fprintf(f, "# ==============================\n");
	fprintf(f, "#\n");
	fprintf(f, "# Risk Level:            %s\n", analysis.rotRiskLevel.c_str());
	if (!analysis.recommendation.empty())
		fprintf(f, "# Recommendation:        %s\n", analysis.recommendation.c_str());
	fprintf(f, "#\n");

	fprintf(f, "# --- Zone Error Rates ---\n");
	const auto& zones = analysis.zones;
	auto writeZone = [&](const char* label, double rate, int errors, int sectors, bool csv) {
		if (csv) {
			fprintf(f, "%s,", label);
			if (sectors) fprintf(f, "%.2f", rate);
			fprintf(f, ",%d,%d\n", errors, sectors);
		}
		else if (sectors) fprintf(f, "# %-21s %.2f%% (%d/%d)\n", label, rate, errors, sectors);
		else fprintf(f, "# %-21s No audio in this zone.\n", label);
	};
	auto writeZones = [&](bool csv) {
		writeZone("Inner (0-33%)", zones.InnerErrorRate(), zones.innerErrors, zones.innerSectors, csv);
		writeZone("Middle (33-66%)", zones.MiddleErrorRate(), zones.middleErrors, zones.middleSectors, csv);
		writeZone("Outer (66-100%)", zones.OuterErrorRate(), zones.outerErrors, zones.outerSectors, csv);
	};
	writeZones(false);
	fprintf(f, "#\n");

	fprintf(f, "# --- Read Consistency ---\n");
	fprintf(f, "# Inconsistent Sectors:  %d / %d tested\n",
		analysis.inconsistentSectors, analysis.totalRereadTests);
	fprintf(f, "# Inconsistency Rate:    %.2f%%\n", analysis.inconsistencyRate);
	fprintf(f, "#\n");

	fprintf(f, "# --- Disc Rot Indicators ---\n");
	fprintf(f, "# Edge Concentration:    %s\n", analysis.edgeConcentration ? "YES" : "NO");
	fprintf(f, "# Progressive Pattern:   %s\n", analysis.progressivePattern ? "YES" : "NO");
	fprintf(f, "# Pinhole Pattern:       %s\n", analysis.pinholePattern ? "YES" : "NO");
	fprintf(f, "# Read Instability:      %s\n", DiscRot::InstabilityStatus(analysis));
	if (analysis.pioneerQualityScanRun) {
		fprintf(f, "# Pioneer E22:          %d total, %s avg, %s peak [%s] (diagnostic, not C2/CU)\n",
			analysis.pioneerE22Total, ScanQuality::CounterAverageText(analysis.pioneerE22Observations).c_str(),
			ScanQuality::CounterPeakText(analysis.pioneerE22Observations).c_str(), analysis.pioneerE22Rating.c_str());
	}
	if (analysis.pioneerCdCheckPartial) {
		fprintf(f, "# Uncorrectable (CDChk): %s (C1 uncorr=%d frames, C2 uncorr=%d bytes, worst observed window)\n",
			PioneerCdCheckStatus(analysis), analysis.pioneerCdCheckC1Frames, analysis.pioneerCdCheckC2Bytes);
	}
	else if (analysis.pioneerDrive && !analysis.pioneerCdCheckRun) {
		fprintf(f, "# Uncorrectable (CDChk): NOT MEASURED - CU/E32 unknown\n");
	}
	else if (analysis.pioneerCdCheckRun) {
		// Pioneer CD Check (0xE6) uncorrectable cross-check — real data-loss
		// measurement the vendor scan / per-sector C2 can't provide on Pioneer.
		fprintf(f, "# Uncorrectable (CDChk): %s (C1 uncorr=%d frames, C2 uncorr=%d bytes, worst window)\n",
			analysis.pioneerCdCheckC2Bytes > 0 ? "YES - data loss" : "NO",
			analysis.pioneerCdCheckC1Frames, analysis.pioneerCdCheckC2Bytes);
	}
	fprintf(f, "#\n");

	fprintf(f, "# ==============================\n");
	fprintf(f, "# Zone Summary\n");
	fprintf(f, "# ==============================\n");
	fprintf(f, "Zone,ErrorRate,Errors,TotalSectors\n");
	writeZones(true);
	fprintf(f, "\n");

	fprintf(f, "# ==============================\n");
	fprintf(f, "# Error Clusters (%zu total)\n", analysis.clusters.size());
	fprintf(f, "# ==============================\n");
	fprintf(f, "ClusterIndex,StartLBA,EndLBA,SectorCount,ErrorCount\n");
	for (size_t i = 0; i < analysis.clusters.size(); i++) {
		const auto& c = analysis.clusters[i];
		fprintf(f, "%zu,%lu,%lu,%d,%d\n",
			i, c.startLBA, c.endLBA, c.size(), c.errorCount);
	}

    fprintf(f, "\n# Phase 0 raw observations; unknown duration is blank, never discarded.\n");
    fprintf(f, "LBA,C1,C2,CU,PioneerE22,CoveredSectors,ElapsedMilliseconds,Region\n");
    auto writeSample=[&](const QCheckSample& sample,const char* region) {
        fprintf(f,"%lu,%d,",sample.lba,sample.c1);
        if (analysis.qualityScanMethod.find("Pioneer")==std::string::npos) fprintf(f,"%d",sample.c2);
        fprintf(f,",");if(analysis.qualityCuMeasured) fprintf(f,"%d",sample.cu);
        fprintf(f,",");if(analysis.qualityScanMethod.find("Pioneer")!=std::string::npos) fprintf(f,"%d",sample.pioneerE22);
        fprintf(f,",");if(sample.measuredSectors>0) fprintf(f,"%lu",sample.measuredSectors);
        fprintf(f,",%llu,%s\n",static_cast<unsigned long long>(sample.elapsedMs),region);
    };
    for (const auto& sample:analysis.qualitySamples)
        writeSample(sample,analysis.qualityStartup.Contains(sample.lba)?"Startup":"Main");
    for (const auto& sample:analysis.qualityRecheck.samples) writeSample(sample,"Verification");
    fputs(analysis.sectorMap.c_str(),f);
    const bool written=ferror(f)==0;
    return fclose(f)==0 && written;
}

void OpticalDrive::AnalyzeC1RotPatterns(const QCheckResult& c1Result,
	DWORD firstLBA, DWORD lastLBA, DiscRotAnalysis& analysis) {
	if (c1Result.samples.empty()) return;

	// Guard invalid ordering and avoid unsigned underflow.
	if (lastLBA <= firstLBA) return;
	const uint64_t range = static_cast<uint64_t>(lastLBA) - static_cast<uint64_t>(firstLBA);
	if (range == 0) return;

	if (!c1Result.c1.RateAvailable()) {
		std::cout << "  C1 zone rates not assessed: sample duration is unverified.\n";
		return;
	}

	// Split measured C1 counts and covered disc sectors into three zones.
	double innerC1 = 0, middleC1 = 0, outerC1 = 0;
	std::uint64_t innerN = 0, middleN = 0, outerN = 0;

	for (const auto& s : c1Result.samples) {
		// Ignore out-of-scan-range samples to avoid wrap and bad positioning.
		if (s.lba < firstLBA || s.lba > lastLBA)
			continue;

		const uint64_t pos = static_cast<uint64_t>(s.lba) - static_cast<uint64_t>(firstLBA);
		double posPct = static_cast<double>(pos) / static_cast<double>(range);

		if (posPct < 0.33) { innerC1 += s.c1; innerN += s.measuredSectors; }
		else if (posPct < 0.66) { middleC1 += s.c1; middleN += s.measuredSectors; }
		else { outerC1 += s.c1; outerN += s.measuredSectors; }
	}

	if (innerN == 0 && middleN == 0 && outerN == 0)
		return;

	double avgInner = innerN > 0 ? innerC1 * 75.0 / innerN : 0;
	double avgMiddle = middleN > 0 ? middleC1 * 75.0 / middleN : 0;
	double avgOuter = outerN > 0 ? outerC1 * 75.0 / outerN : 0;

	std::cout << "\n--- C1 Zone Analysis (early warning) ---\n";
	auto showRate = [](const char* label, double rate, std::uint64_t sectors) {
		std::cout << label;
		if (sectors) std::cout << std::fixed << std::setprecision(1) << rate << "\n";
		else std::cout << "unavailable (no samples)\n";
	};
	showRate("  Inner  avg C1/sec: ", avgInner, innerN);
	showRate("  Middle avg C1/sec: ", avgMiddle, middleN);
	showRate("  Outer  avg C1/sec: ", avgOuter, outerN);

	// Application early-warning indicators based on the measured distribution.
	// Speed, scratches, drive behaviour and chemical degradation can all affect
	// these rates; zone ratios do not uniquely identify the cause.
	const bool zonesComparable = innerN > 0 && middleN > 0 && outerN > 0;
	const auto conf = c1Result.peaks.PeakConfidence();

	bool c1EdgeElevated = zonesComparable && (avgOuter > avgInner * 3.0) && (avgOuter > 10.0);
	bool c1Progressive = zonesComparable && (avgInner < avgMiddle) &&
		(avgMiddle < avgOuter) && (avgOuter > 10.0);
	const auto c1Band = c1Result.c1.Rating();
	bool c1OverallHigh = c1Band == ScanQuality::C1Rating::Fair ||
		c1Band == ScanQuality::C1Rating::Poor;
	bool c1RateHigh = c1Band == ScanQuality::C1Rating::Poor;

	ScanQuality::PrintC1Policy(std::cout);

	if (c1EdgeElevated)
		std::cout << "  ** C1 elevated near end of scanned audio - cause unconfirmed **\n";
	if (c1Progressive)
		std::cout << "  ** C1 rising across scanned audio - spatial pattern, cause unconfirmed **\n";
	if (c1RateHigh)
		std::cout << "  ** C1 average is in the high observed-rate band (>=220/sec) **\n";
	if (c1OverallHigh && !ScanQuality::PeakEvidenceAdmissible(conf))
		ScanQuality::PrintConfidenceCaveat(std::cout, conf);
	std::cout << "  C1 patterns contribute to a heuristic risk score; they do not "
		"diagnose chemical disc rot or predict remaining life.\n";

	// Boost the rot risk score based on C1 findings
	// These are early warnings that wouldn't show up in C2 alone
	int c1Score = 0;
	if (c1EdgeElevated) c1Score += 15;
	if (c1Progressive) c1Score += 20;
	if (c1OverallHigh) c1Score += 10;
	if (c1RateHigh) c1Score += 15;

	if (c1Score > 0) {
		// Re-assess with C1 data factored in
		std::string current = analysis.rotRiskLevel;
		if (current == "NONE" && c1Score >= 15)
			analysis.rotRiskLevel = "LOW";
		if (current == "NONE" && c1Score >= 30)
			analysis.rotRiskLevel = "MODERATE";
		if (current == "LOW" && c1Score >= 20)
			analysis.rotRiskLevel = "MODERATE";
		if (current == "MODERATE" && c1Score >= 25)
			analysis.rotRiskLevel = "HIGH";

		if (analysis.rotRiskLevel != current) {
			std::cout << "  Risk level increased from " << current
				<< " to " << analysis.rotRiskLevel
				<< " based on C1 early-warning data\n";
		}
	}

	// ── Factor Pioneer E22 diagnostics into the rot verdict ─────────
	// On Pioneer BD burners (e.g. BDR-S13U) the per-sector READ CD C2 path
	// (Phase 1) frequently returns GOOD with an all-zero C2 area. The vendor
	// quality scan's E22 counter is useful as an early-warning diagnostic, but
	// it is not verified C2/E32 and does not establish copyability. Only a
	// sustained, edge-concentrated, or progressive E22 pattern raises rot risk.
	if (c1Result.scanMethod.find("Pioneer") != std::string::npos) {
		double innerE22 = 0, middleE22 = 0, outerE22 = 0;
		std::uint64_t inN = 0, midN = 0, outN = 0;
		for (const auto& s : c1Result.samples) {
			if (s.lba < firstLBA || s.lba > lastLBA) continue;
			const uint64_t pos = static_cast<uint64_t>(s.lba) - static_cast<uint64_t>(firstLBA);
			double posPct = static_cast<double>(pos) / static_cast<double>(range);
			if (posPct < 0.33) { innerE22 += s.pioneerE22; inN += s.measuredSectors; }
			else if (posPct < 0.66) { middleE22 += s.pioneerE22; midN += s.measuredSectors; }
			else { outerE22 += s.pioneerE22; outN += s.measuredSectors; }
		}
		double aInE22 = inN > 0 ? innerE22 * 75.0 / inN : 0;
		double aMidE22 = midN > 0 ? middleE22 * 75.0 / midN : 0;
		double aOutE22 = outN > 0 ? outerE22 * 75.0 / outN : 0;

		if (c1Result.totalPioneerE22 > 0) {
			std::cout << "\n--- E22 Zone Analysis (Pioneer diagnostic) ---\n";
			showRate("  Inner  avg E22/sec: ", aInE22, inN);
			showRate("  Middle avg E22/sec: ", aMidE22, midN);
			showRate("  Outer  avg E22/sec: ", aOutE22, outN);
			std::cout << "  Total E22: " << c1Result.totalPioneerE22
				<< " (avg " << std::fixed << std::setprecision(2) << c1Result.avgPioneerE22PerSecond
				<< "/sec, sustained " << c1Result.peaks.sustainedPioneerE22PerSecond
				<< "/sec, peak " << ScanQuality::CounterPeakText(BuildQCheckCounterGraph(c1Result, &QCheckSample::pioneerE22)) << ")\n";
			if (std::all_of(c1Result.samples.begin(), c1Result.samples.end(),
				[](const QCheckSample& s) { return s.measuredSectors == 75; }) &&
				ScanQuality::TransientNoteWarranted(
					c1Result.maxPioneerE22PerSecond,
					c1Result.peaks.peakPioneerE22Transient,
					ScanQuality::kMinE22PeakWorthExplaining)) {
				ScanQuality::SeriesStats shown;
				shown.peak = c1Result.maxPioneerE22PerSecond;
				shown.peakRunLength = c1Result.peaks.peakPioneerE22RunLength;
				shown.sustainedPeak = c1Result.peaks.sustainedPioneerE22PerSecond;
				ScanQuality::PrintWrapped(std::cout,
					ScanQuality::TransientNote("E22", shown), "  ");
			}
			if (c1Result.peaks.pioneerE22PeakTracksC1)
				ScanQuality::PrintWrapped(std::cout,
					"E22 and C1 peak at the same time slice - one event counted by "
					"two decoder stages, not two independent findings.", "  ");
		}

		// Same basis as the C1 block: averages and zone ratios, never a single
		// slice, so these stay admissible at any scan speed.
		bool e22EdgeElevated = zonesComparable && (aOutE22 > aInE22 * 3.0) && (aOutE22 > 2.0);
		bool e22Progressive = zonesComparable && (aInE22 < aMidE22) && (aMidE22 < aOutE22) && (aOutE22 > 2.0);
		bool e22OverallHigh = (c1Result.avgPioneerE22PerSecond > 1.0);
		bool e22Heavy = (c1Result.avgPioneerE22PerSecond > 5.0);

		if (e22EdgeElevated)
			std::cout << "  ** E22 elevated near end of scanned audio - cause unconfirmed **\n";
		if (e22Progressive)
			std::cout << "  ** E22 rising across scanned audio - spatial pattern, cause unconfirmed **\n";
		if (e22Heavy)
			std::cout << "  ** Sustained heavy E22 - reduced correction margin **\n";

		int e22Score = 0;
		if (e22EdgeElevated) e22Score += 20;
		if (e22Progressive) e22Score += 20;
		if (e22OverallHigh) e22Score += 15;
		if (e22Heavy) e22Score += 20;

		if (e22Score > 0) {
			std::string current = analysis.rotRiskLevel;
			if (current == "NONE" && e22Score >= 15) analysis.rotRiskLevel = "LOW";
			if (current == "NONE" && e22Score >= 30) analysis.rotRiskLevel = "MODERATE";
			if (current == "LOW" && e22Score >= 20) analysis.rotRiskLevel = "MODERATE";
			if (current == "MODERATE" && e22Score >= 25) analysis.rotRiskLevel = "HIGH";
			if (analysis.rotRiskLevel != current)
				std::cout << "  Risk level increased from " << current
					<< " to " << analysis.rotRiskLevel
					<< " based on Pioneer E22 diagnostics\n";
		}
	}
}
