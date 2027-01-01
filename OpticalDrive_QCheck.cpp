// ============================================================================
// OpticalDrive_QCheck.cpp - Hardware-driven CD quality scan
//
// Performs a hardware error-rate scan using either Plextor Q-Check vendor
// commands (0xE9 start / 0xEB poll), Pioneer vendor scan (0x3B/0x3C), or
// the LiteOn/MediaTek equivalent (0xDF). Unlike the D8-based BLER scan
// which reads audio data and inspects C2 pointers, this mode puts the drive
// into a dedicated error-measurement state where the CIRC decoder reports
// aggregate correction statistics per time slice — no audio is transferred.
//
// Plextor/LiteOn produce C1/C2/CU metrics. Pioneer produces C1/BLER plus
// diagnostic E22; verified C2/E32 and CU require its separate CD Check:
//   C1 = block error rate (first-level Reed-Solomon correction)
//   C2 = second-level correction (C1 failures that needed C2 help)
//   CU = uncorrectable errors (both C1 and C2 failed — data loss)
// ============================================================================
#define NOMINMAX
#include "OpticalDrive.h"
#include "BuildInfo.h"
#include "InterruptHandler.h"
#include "ConsoleGraph.h"
#include "QualityScanSession.h"
#include "BalanceLocation.h"
#include "PioneerVendor.h"
#include <iostream>
#include <iomanip>
#include <sstream>
#include <thread>
#include <chrono>
#include <algorithm>
#include <functional>
#include <fstream>
#include <filesystem>
#include <cmath>

namespace {
bool IsPioneerScanMethod(const std::string& method) {
	return method.find("Pioneer") != std::string::npos;
}

bool PrimaryCoverageComplete(const QCheckResult& result) {
    return !result.primaryResetFailed && AudioScanCoverage(result).Complete();
}

const char* E22Assessment(const QCheckResult& result) {
	if (!PrimaryCoverageComplete(result)) return "incomplete measurement coverage";
	if (result.c1Unverified) return "counter reporting unverified";
	return PioneerE22RatingDescription(result.pioneerE22Rating);
}

// Unknown-duration polls retain their counters but cannot fill a hole.
// Report the first unverified range even when a tiny gap rounds to 100.00%.
void PrintQCheckCoverage(std::ostream& out, const QCheckResult& result, const char* prefix) {
	out << prefix << "Primary coverage: " << AudioScanCoverage(result).Describe() << "\n";
    if (result.unlocatedC2Windows)
        out << prefix << "C2 windows without a measured extent: " << result.unlocatedC2Windows
            << " (not rechecked). Original errors retained.\n";
    if (result.c2RecheckAttempted) {
        out << prefix << "C2 recheck scope: " << result.recheckSectors << " of " << result.totalSectors
            << " audio sectors in " << result.recheckRanges.size() << " flagged range(s).\n";
        out << prefix << "Verification coverage: " << AudioScanCoverage(result,true).Describe()
            << " of the targeted ranges only.\n";
        if (result.silentRecheckRanges)
            out << prefix << "Ranges with no counter activity: " << result.silentRecheckRanges
                << ". Zero readings there are unverified.\n";
    }
}

std::string C2CorrectionCount(int n) {
    return std::to_string(n)+(n==1 ? " C2 correction" : " C2 corrections");
}

const char* C2StabilityText(QCheckC2Stability stability, const QCheckResult& result) {
	switch (stability) {
	case QCheckC2Stability::Intermittent: return "INTERMITTENT READ INSTABILITY";
	case QCheckC2Stability::Unrecoverable: return "UNRECOVERABLE ACTIVITY ON VERIFICATION PASS";
	case QCheckC2Stability::OverlapUnverified: return "C2 CORRECTIONS IN OVERLAPPING WINDOWS, REPEATABILITY UNVERIFIED";
    case QCheckC2Stability::ConditionsUnverified: return "NO C2 CORRECTIONS REPORTED ON RECHECK, CONDITIONS NOT COMPARABLE";
    case QCheckC2Stability::Reproducible: return "REPRODUCIBLE C2 CORRECTIONS IN OVERLAPPING WINDOWS";
	case QCheckC2Stability::DifferentWindows: return "C2 CORRECTIONS ON BOTH PASSES IN DIFFERENT WINDOWS";
	case QCheckC2Stability::LocationUnknown: return "C2 CORRECTIONS ON BOTH PASSES, LOCATION MATCH UNVERIFIED";
	case QCheckC2Stability::RecheckCountersUnverified: return "C2 CORRECTIONS REPORTED. RECHECK COUNTERS UNVERIFIED";
	case QCheckC2Stability::RecheckIncomplete: return "C2 CORRECTIONS REPORTED. RECHECK INCOMPLETE";
	case QCheckC2Stability::RecheckUnverified: return "C2 CORRECTIONS REPORTED. RECHECK FRESHNESS UNVERIFIED";
	default: return result.c1Unverified ? "COUNTER REPORTING UNVERIFIED" :
		PrimaryCoverageComplete(result) ? "NO C2 CORRECTIONS REPORTED" : "NO C2 CORRECTIONS REPORTED IN AVAILABLE SAMPLES";
	}
}

// Shared observed C1 bands and separate Pioneer E22 diagnostics.

void PrintQualityEvidence(std::ostream& out,const QCheckResult& result,const char* prefix,bool detailed) {
    result.probe.Print(out,prefix);
    Diagnostics::PrintQualitySpeed(out,prefix,result.requestedSpeed,result.speedDispatched,result.speedAccepted);
    if (result.primaryResetFailed || result.recheckResetFailed)
        out << prefix << (result.primaryResetFailed ? "Primary" : "Verification")
            << " pass incomplete. Counter reset failed after the last recorded sample.\n";
    if (!result.c2RecheckAttempted) return;
    if (!detailed && (!result.recheckC1.RateAvailable() ||
        result.recheckC1.Rating()<=result.c1.Rating())) return;
    if (detailed) out << prefix << "Pass comparison: speeds " << (ComparableQCheckSpeeds(result) ? "comparable" : "different or unknown")
        << ", cache preparation " << (result.startupCacheCleared && result.recheckStartupCacheCleared ?
            "confirmed" : "unverified") << '\n';
    if (!result.recheckC1.RateAvailable()) {
        out << prefix << "Verification C1 rate: NOT RATED\n";
        return;
    }
    out << prefix << "Verification C1 average: " << result.recheckC1.average
        << "/sec (" << ScanQuality::C1RatingName(result.recheckC1.Rating())
        << "), peak " << result.recheckC1.peakRate << "/sec\n";
    if (result.TargetedRecheck())
        out << prefix << "Verification rates apply only to flagged areas. The disc grade uses primary rates and all uncorrectable errors.\n";
    else if (result.c1.RateAvailable() && result.recheckC1.Rating()>result.c1.Rating())
        out << prefix << "WARNING: C1 rose to a worse band on verification. The overall grade uses the worse measured band.\n";
}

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

std::vector<QCheckTrackErrors> MapQCheckTrackErrors(
	const std::vector<QCheckSample>& samples, const DiscInfo& disc) {
	std::vector<QCheckTrackErrors> tracks;
	for (const auto& s : samples) {
		if (s.c2 == 0 && s.cu == 0) continue;
        const auto end=std::uint64_t{s.lba}+(s.TargetWidth() ? s.TargetWidth() : 1)-1;
        int first=0, last=0;
        for (const auto& t : disc.tracks) {
            if (!t.isAudio || (disc.selectedSession && t.session!=disc.selectedSession)) continue;
            const DWORD start=t.trackNumber==1 ? 0 : t.pregapLBA;
            if (end < start || s.lba > t.endLBA) continue;
            if (!first) first=t.trackNumber;
            last=t.trackNumber;
        }
        if (!first) continue;
        auto it=std::find_if(tracks.begin(),tracks.end(),[&](const auto& e) {
            return e.trackNumber==first && e.lastTrack==last;
        });
        if (it==tracks.end()) {
            QCheckTrackErrors entry;
            entry.trackNumber=first;
            entry.lastTrack=last;
            tracks.push_back(entry);
            it=tracks.end()-1;
        }
        it->c2Count+=s.c2;
        it->cuCount+=s.cu;
	}

	std::sort(tracks.begin(), tracks.end(),
		[](const QCheckTrackErrors& a, const QCheckTrackErrors& b) {
			return a.trackNumber < b.trackNumber;
		});
	return tracks;
}

// PioneerPureReadOffGuard and PioneerPerformanceModeGuard are now in
// PioneerVendor.h (shared with OpticalDrive_DiscRot.cpp).
}  // namespace

void C2VerificationReport::Build(const QCheckResult& scan, const Diagnostics::BalanceLocations& locations) {
    text.clear();
    if (!scan.totalC2) return;
    const auto coverage=AudioScanCoverage(scan,true);
    const bool complete=scan.c2RecheckCompleted && coverage.Complete() && !scan.unlocatedC2Windows;
    const bool primaryComplete=PrimaryCoverageComplete(scan);
    const auto status=ClassifyQCheckC2Stability(scan);
    const bool haveRescan=!scan.c2RecheckSamples.empty();
    const bool critical=scan.totalCU || scan.c2RecheckTotalCU || scan.probe.cu;
    std::ostringstream out;
    auto label=[&](const char* name) -> std::ostream& {
        return out << std::left << std::setw(22) << name;
    };

    // Totals cover all ranges. Bound the list on badly damaged discs. The
    // saved observation rows still contain every original and repeated LBA.
    constexpr size_t maxRanges=6;
    const size_t shown=(std::min)(maxRanges,scan.recheckRanges.size());
    for (size_t i=0;i<shown;++i) {
        const auto [first,last]=scan.recheckRanges[i];
        locations.PrintInterval(out,first,last);
        out << '\n';
    }
    if (scan.recheckRanges.size()>shown)
        out << "Showing " << shown << " of " << scan.recheckRanges.size()
            << " flagged ranges. Totals include all ranges.\n";
    label("Original scan") << C2CorrectionCount(scan.totalC2) << (primaryComplete ? "" : " (partial)") << '\n';
    label("Targeted rescan");
    if (!scan.c2RecheckAttempted) out << "Not performed\n";
    else if (!haveRescan) out << "No usable readings\n";
    else out << C2CorrectionCount(scan.c2RecheckTotal) << (complete ? "" : " (partial)") << '\n';
    label("Uncorrectable errors");
    if (!scan.cuMeasured) out << "Not measured\n";
    else if (scan.totalCU || scan.c2RecheckTotalCU) {
        out << scan.totalCU << " original";
        if (haveRescan) out << ", " << scan.c2RecheckTotalCU << " on rescan";
        out << '\n';
    } else out << (complete && primaryComplete ? "0\n" : "0 reported (partial)\n");
    if (scan.probe.cu) label("Preliminary check") << scan.probe.cu << " uncorrectable\n";
    if (scan.c2RecheckAttempted && (!complete || scan.recheckRanges.size()>1))
        label("Sectors rechecked") << coverage.covered << '/' << scan.recheckSectors << '\n';

    out << '\n';
    if (critical)
        out << "[BAD] Uncorrectable errors were detected.\n"
            << "Back up the audio and verify the rip.\n";
    if (!complete) {
        if (scan.recheckResetFailed || scan.primaryResetFailed) out << "Counter reset failed.\n";
        if (scan.unlocatedC2Windows)
            out << "Skipped " << scan.unlocatedC2Windows
                << (scan.unlocatedC2Windows==1 ? " interval" : " intervals") << " of unknown length.\n";
        if (scan.c2RecheckTotal)
            out << "[CAUTION] The partial rescan also reported C2 corrections.\n";
        else
            out << "[CAUTION] C2 verification is incomplete.\n";
        out << "The original correction count still applies.\n";
    } else if (scan.c2RecheckTotal) {
        if (status==QCheckC2Stability::Reproducible)
            out << "[CAUTION] C2 corrections recurred in the same area.\n"
                << "The exact sectors are unknown.\n";
        else if (status==QCheckC2Stability::DifferentWindows)
            out << "[CAUTION] C2 corrections occurred in different areas.\n";
        else if (!critical)
            out << "[CAUTION] Both scans reported C2 corrections.\n"
                << "Repeatability could not be confirmed.\n";
    } else if (!critical) {
        out << "The drive reported corrections on the first read.\n";
        if (scan.cuMeasured && primaryComplete)
            out << "Neither read reported uncorrectable errors.\n";
        if (status==QCheckC2Stability::RecheckCountersUnverified) {
            if (scan.c2RecheckTotalC1)
                out << "[CAUTION] All counters were zero in at least\n"
                    << "one rescan range. Its result is uncertain.\n";
            else
                out << "[CAUTION] All rescan counters were zero.\n";
            out << "The drive may have needed no corrections,\n"
                << "or the counters may have been inactive.\n";
        } else {
            out << "[CAUTION] The rescan reported no C2 corrections.\n";
            if (status==QCheckC2Stability::Intermittent)
                out << "The need for corrections appears intermittent.\n";
            else
                out << "Repeatability could not be confirmed.\n";
        }
    }
    if (complete && scan.silentRecheckRanges && scan.c2RecheckTotal)
        out << "Some ranges had no counter activity.\n"
            << "Those ranges remain unverified.\n";
    if (complete && !primaryComplete) out << "Original scan coverage was incomplete.\n";
    if (complete && (!scan.startupCacheCleared || !scan.recheckStartupCacheCleared))
        out << "A fresh read from the disc could not be confirmed.\n";
    if (complete && !ComparableQCheckSpeeds(scan))
        out << "Scan speeds differed or could not be verified.\n";
    text=out.str();
}

void C2RecheckEvidence::Capture(const QCheckResult& result, const Diagnostics::BalanceLocations& locations) {
    samples=result.c2RecheckSamples;
    speedX=result.recheckSpeed.ActualSpeed();
    c2=result.c2RecheckTotal;
    cu=result.c2RecheckTotalCU;
    reproducible=ClassifyQCheckC2Stability(result)==QCheckC2Stability::Reproducible;
    limited=!ComparableQCheckPasses(result) || result.silentRecheckRanges;
    report.Build(result,locations);
}

// Only a host-driven scan supplies a bounded interval. The asynchronous
// Plextor and F3 protocols expose positions, not the size of a counter window.
bool OpticalDrive::RecheckC2(QCheckResult& result, int bufferKB, Diagnostics::QualityMedium& medium,
    BalanceProbeEvidence& evidence, const DiscRot::AudioRanges& audio, int speedLimitKB) {
    PlanC2Recheck(result);
    if (result.unlocatedC2Windows)
        std::cout << "  Cannot target " << result.unlocatedC2Windows
                  << " C2 window(s) with unknown size. Keeping the original warnings.\n";
    const auto& targets=result.recheckRanges;
    if (targets.empty()) return true;
    const auto cancelled=[&] {
        return evidence.mediumChanged || !m_drive.IsOpen() || g_interrupt.IsInterrupted();
    };
    result.c2RecheckAttempted=true;
    const auto [first,last]=targets.front();
    std::cout << "\n  C2 corrections reported. Rechecking " << result.recheckSectors << " of "
              << result.totalSectors << " audio sectors in " << targets.size()
              << " flagged range(s).\n";
    // Allow the stopped drive to settle once, even for many isolated ranges.
    for (int i=0; i<20 && !cancelled(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (cancelled() || !medium.Check(m_drive,evidence) || cancelled()) return false;
    // Balance has a hard speed ceiling, including during cache preparation.
    if (speedLimitKB) {
        WORD read=0,write=0;
        if (!m_drive.GetActualSpeed(read,write) || !read || read>speedLimitKB) {
            result.recheckSpeedStopped=true;
            return false;
        }
    }
    result.recheckStartup.Reset(first,(std::min)(Diagnostics::kQualityStartupSectors,last-first+1));
    result.recheckStartupCacheCleared=(result.TargetedRecheck() || audio!=result.audioRanges)
        ? Diagnostics::PrepareTargetedCache(m_drive,audio,targets,bufferKB,cancelled)
        : Diagnostics::PrepareQualityScanCache(m_drive,audio,first,
            first+result.recheckStartup.plannedSectors-1,bufferKB,cancelled);
    if (cancelled()) return false;

    QualityScanSession session([&] {return m_drive.LiteOnScanStop();});
    Diagnostics::QualityRangeCursor cursor(targets);
    auto start=[&](DWORD begin,DWORD end) {
        return m_drive.LiteOnScanStart(begin,end,/*callerOwnsStop=*/true);
    };
    auto captureSpeed=[&] {
        if (!Diagnostics::CaptureScanSpeedChecked(m_drive,result.recheckSpeed,cancelled)) return false;
        if (speedLimitKB && (result.recheckSpeed.missing || result.recheckSpeed.maximumKB>speedLimitKB))
            result.recheckSpeedStopped=true;
        return !result.recheckSpeedStopped;
    };
    auto& timing=result.recheckThroughput;
    timing.Begin(Diagnostics::ScanNowMs());
    bool failed=!start(first,last);
    if (failed) std::cout << "  Could not start verification at LBA " << first << ".\n";
    bool done=false;
    auto lastPaint=timing.startMs;
    while (!failed && !cancelled()) {
        // Each disjoint range starts a new counter session. Speed and decoder
        // activity from an earlier session cannot validate a silent restart.
        if (!captureSpeed()) {failed=true;break;}
        bool active=false;
        done=false;
        auto lastProgress=Diagnostics::ScanNowMs();
        while (!done && !cancelled()) {
            int c1=0,c2=0,cu=0;
            DWORD at=0,sectors=0,requested=0;
            bool valid=false;
            const bool ok=m_drive.LiteOnScanPoll(c1,c2,cu,at,done,&sectors,&valid,&requested);
            if (evidence.mediumChanged) break;
            // Keep positive evidence before a speed command, timeout, or
            // cancellation can interrupt this session, including a failed reset.
            const auto now=Diagnostics::ScanNowMs();
            if (valid) {
                if (cursor.sequence.havePrevious && at==cursor.sequence.previous) {
                    if (cursor.sequence.Observe(at,sectors,c1,c2,cu,true)!=Diagnostics::QualitySampleDecision::Ignore) {
                        failed=true;
                        break;
                    }
                    RetainRepeatedErrors(result,at,c2,cu,false,true);
                    result.recheckResetFailed |= !ok;
                } else {
                    if (!RecordQualityPacket(result,cursor,at,sectors,c1,c2,cu,true,!ok,requested)) {
                        failed=true;
                        break;
                    }
                    lastProgress=now;
                }
                active |= c1 || c2 || cu;
            }
            if (!ok || now-lastProgress>=30000 || now-timing.startMs>=90*60000) {
                failed=true;
                std::cout << "\n  Verification stopped at LBA " << at
                          << (result.recheckResetFailed ? " after a counter reset failure." :
                              !ok ? " after a drive error." : " after a timeout.") << '\n';
                break;
            }
            if (!captureSpeed()) {failed=true;break;}
            if (valid && (now-lastPaint>=250 || (done && !cursor.More()))) {
                lastPaint=now;
                // The native progress strip and accessibility announcements parse the percentage.
                std::ostringstream line;
                line << "\r  Recheck " << std::fixed << std::setprecision(1)
                     << 100.0*timing.sectors/result.recheckSectors << "%  "
                     << timing.sectors << "/" << result.recheckSectors
                     << " sectors confirmed  " << Diagnostics::ScanSpeedText(timing.CurrentX())
                     << "  C2=" << result.c2RecheckTotal << " CU=" << result.c2RecheckTotalCU;
                std::cout << line.str() << std::flush;
            }
        }
        if (failed || cancelled() || result.recheckSpeedStopped) break;
        if (!active) ++result.silentRecheckRanges;
        if (!cursor.More()) break;
        if (!cursor.Advance(session,m_drive,start,cancelled)) {
            if (!cancelled())
                std::cout << "\n  Could not restart verification at LBA " << targets[cursor.index].first << ".\n";
            failed=true;
            break;
        }
    }
    timing.Finish(Diagnostics::ScanNowMs());
    if (!session.StopOrClose([&]{m_drive.CloseAfterScanFailure();})) {
        std::cout << "\nERROR: Could not stop verification. Reopen the drive.\n";
        return false;
    }
    if (cancelled() || result.recheckSpeedStopped) return false;
    if (!medium.Check(m_drive,evidence) || cancelled()) {
        std::cout << "\n  Disc changed or unavailable. Verification discarded.\n";
        return false;
    }
    result.c2RecheckCompleted=done && !failed && !result.unlocatedC2Windows && AudioScanCoverage(result,true).Complete();
    if (!result.c2RecheckCompleted)
        std::cout << "\n  Verification incomplete. Original C2 correction count retained.\n";
    if (result.c2RecheckTotalCU)
        std::cout << "\n  [BAD] The rescan found uncorrectable errors.\n";
    else std::cout << '\n';
    return true;
}

// ============================================================================
// Plextor Q-Check Quality Scan (0xE9 / 0xEB vendor commands)
// ============================================================================
// This is fundamentally different from the D8-based BLER scan.  The drive
// enters a dedicated error-measurement mode: it spins at ~1x and reports
// aggregate CIRC decoder statistics (C1/C2/CU) per time slice without
// transferring any audio data.  This matches QPXTool's C1/C2 scan.
// ============================================================================

static DiscAdvice::Recommendation QualityAdvice(const QCheckResult&, QCheckC2Stability);

bool OpticalDrive::RunQCheckScan(const DiscInfo& disc, QCheckResult& result, int scanSpeed) {
	// Callers may reuse a result object. Never mix a new measurement with stale
	// samples, totals, or backend flags from an earlier scan.
	result = QCheckResult{};
	result.discIdentity = Diagnostics::ScanDiscIdentity(disc);
	result.requestedSpeed = scanSpeed;
    BalanceProbeEvidence evidence;
    ScopedBalanceReads monitor(m_drive,&evidence,true);
    Diagnostics::QualityMedium medium{disc.mediaIdentity};
    const auto scanCancelled=[&] {
        return evidence.mediumChanged || g_interrupt.IsInterrupted() || !m_drive.IsOpen();
    };
    auto sameDisc=[&] {
        if (medium.Check(m_drive,evidence)) return true;
        std::cout << "\nDisc changed or unavailable. Refresh the disc before scanning again.\n";
        return false;
    };
    if (scanCancelled()) return false;

    {
    // Keep the media monitor alive until speed, vendor modes and the tray
    // lock have been restored. Any one of those commands may signal a swap.
	DriveDoorLockGuard doorLock(m_drive);
	std::cout << "\n=== CD Hardware Quality Scan ===\n";

	// ── Confirm there is actually a disc before choosing a backend ───
	// The Pioneer vendor scan commands answer GOOD with an EMPTY tray —
	// verified on a BDR-S13U: `3B 02 E1` (WRITE BUFFER, scan on) and
	// `3C 02 E1` (READ BUFFER) both return status 0x00 with no media, so
	// PioneerScanReadSlice cannot tell loaded from empty. The only step in
	// that path that notices missing media is the SEEK, which fails far
	// later with a bare "could not seek". Ask the drive up front instead, so
	// a scan aimed at the wrong (or emptied) drive says so in plain words.
	{
		DriveHealthCheck media;
        if (!m_drive.GetMediaStatus(media)) {
            Console::Error("Cannot confirm media state; quality scan was not started.\n");
            return false;
        }
		if (!media.mediaPresent) {
			std::cout << "ERROR: No disc in this drive"
				<< (media.trayOpen ? " (tray is open)." : ".") << "\n";
			std::cout << "       If you moved the disc to another drive, run "
				"\"Rescan disc\" first —\n"
				"       a batch run keeps using the drive it started on.\n";
			result.supported = false;
			return false;
		}
        if (!media.mediaReady && !m_drive.WaitForDriveReady(15)) {
            Console::Error("Media did not become ready; quality scan was not started.\n");
            return false;
        }
	}

	// ── Probe drive for hardware quality scan support ────────
	// Try Plextor Q-Check first (classic PX-708A through PX-760A drives),
	// then Pioneer vendor scan (0x3B/0x3C), then fall back to the
	// LiteOn/MediaTek vendor commands.
    if (!sameDisc() || scanCancelled()) return false;
	result.audioRanges=Diagnostics::QualityAudioRanges(disc);
	const auto& scanAudio=result.audioRanges;
	if (scanAudio.empty()) {
		std::cout << "No usable audio ranges.\n";
		return false;
	}
    bool usePlextor = m_drive.SupportsQCheck(scanAudio.front().first,scanAudio.front().second);
    if (scanCancelled()) {
        if (!m_drive.IsOpen()) std::cout << "ERROR: Probe cleanup failed. Reopen the drive.\n";
        return false;
    }
	PioneerVendor pioneerProbe(m_drive);
	PioneerPureReadOffGuard pioneerPureReadGuard(m_drive, pioneerProbe.IsPioneerDrive());
	PioneerPerformanceModeGuard pioneerPerfGuard(m_drive, pioneerProbe.IsPioneerDrive());
	bool usePioneer = false;
	bool useLiteOn = false;

	if (!usePlextor) {
		usePioneer = m_drive.SupportsPioneerScan(scanAudio);
        if (!scanCancelled() && !usePioneer && !pioneerProbe.IsPioneerDrive())
            useLiteOn = m_drive.SupportsLiteOnScan(scanAudio.front().first,scanAudio.front().second,&evidence);
	}

	// Neither scan backend is available, so report the hardware limitation
	// once without leaking probe-level fallback chatter into normal output.
    result.probe.Capture(evidence);
    result.probe.Print(std::cout,"  ");
    if (scanCancelled() || !sameDisc()) return false;
    if (!usePlextor && !usePioneer && !useLiteOn) {
        result.backendUnavailable=true;
		std::cout << "ERROR: This drive does not support a hardware CD quality-scan backend.\n";
		std::cout << "       Supported backends: Plextor Q-Check, Pioneer, LiteOn/MediaTek.\n";
		result.supported = false;
		return false;
	}

	result.supported = true;

	if (usePlextor)
		result.scanMethod = "Plextor Q-Check (0xE9/0xEB)";
	else if (usePioneer)
		result.scanMethod = "Pioneer (0x3B/0x3C)";
	else
		result.scanMethod = m_drive.LiteOnScanMethodName();

	// The Pioneer vendor scan reports C1 (BLER) and the E22 second-stage
	// counter but no uncorrectable (E32/CU) figure, so its CU is 0 by omission.
	// Flag that so the report doesn't present it as a passed CU check.
	result.cuMeasured = usePlextor || (useLiteOn && m_drive.LiteOnScanMeasuresCu());

	std::cout << "Using " << result.scanMethod << "\n";
	if (!usePioneer) std::cout << Diagnostics::kHardwareC2Legend << "\n";

	// ── Determine scan range ─────────────────────────────────
	// Scan all audio sectors on the disc, starting from LBA 0 for track 1
	// (to include the hidden pre-gap) and from pregapLBA for other tracks.
	// Data tracks are skipped — the error-measurement mode only works on
	// audio sectors (the drive expects Red Book framing).
	const DWORD firstLBA=scanAudio.front().first, lastLBA=scanAudio.back().second;
	for (auto [first,last] : scanAudio) result.totalSectors+=last-first+1;
	result.graphStartLba = firstLBA;
	result.graphSectors = std::uint64_t{lastLBA} - firstLBA + 1;
	result.totalSeconds = (result.totalSectors + 74) / 75;

	std::cout << "Scan range: LBA " << firstLBA << " - " << lastLBA
		<< " (" << result.totalSectors << " sectors, ~"
		<< result.totalSeconds << " sec)\n";
	if (usePlextor)
		std::cout << "Drive will scan at ~1x internally (hardware-driven).\n";
	else if (usePioneer)
		std::cout << "Drive will scan internally (hardware-driven).\n";
    std::cout << "  Use the Cancel control to stop the scan.\n\n";

	// ── Start the hardware scan ──────────────────────────────
	// For LiteOn drives, set the spindle speed before starting — the drive
	// scans at whatever speed is currently configured.  Plextor Q-Check
	// and Pioneer ignore the speed setting and scan internally.
	ScopedDriveSpeed speedRestore(m_drive);
	if (useLiteOn) {
        result.speedDispatched=true;
        result.speedAccepted=m_drive.RequestSpeed(scanSpeed);
        if (scanCancelled()) return false;
        if (!result.speedAccepted) std::cout << "  Scan speed command failed. Check the drive readback below.\n";
	}

    const int scanBufferKB=Diagnostics::QualityScanBufferKB(m_drive);
    result.startup.Reset(firstLBA,(std::min)(Diagnostics::kQualityStartupSectors,scanAudio.front().second-firstLBA+1));
    result.startupCacheCleared=Diagnostics::PrepareQualityScanCache(m_drive,scanAudio,
        firstLBA,firstLBA+result.startup.plannedSectors-1,scanBufferKB,scanCancelled);
    if(scanCancelled())return false;

	// Send the vendor-specific "start scan" command.  The drive begins
	// scanning immediately and will report results via polling.
	QualityScanSession primarySession([&]() {
		return usePlextor ? m_drive.PlextorQCheckStop()
			: usePioneer ? m_drive.PioneerScanStop() : m_drive.LiteOnScanStop();
	});
	auto startRange = [&](DWORD first,DWORD last) {
		return usePlextor ? m_drive.PlextorQCheckStart(first,last)
			: usePioneer ? m_drive.PioneerScanStart(first,last) : m_drive.LiteOnScanStart(first,last,/*callerOwnsStop=*/true);
	};
	bool started = startRange(firstLBA,scanAudio.front().second);

	if (!started) {
		primarySession.StopOrClose([&] {m_drive.CloseAfterScanFailure();});
		std::cout << "ERROR: Failed to start quality scan.\n";
		return false;
	}

    auto stopPrimaryScan = [&]() {
        result.throughput.Finish(Diagnostics::ScanNowMs());
        return primarySession.StopOrClose([&] {
            m_drive.CloseAfterScanFailure();
            std::cout << "\nERROR: Quality scan cleanup failed; drive closed. Reopen it before continuing.\n";
        });
    };
    auto cancelPrimaryScan = [&]() {
        stopPrimaryScan();
        std::cout << "\n*** Quality scan cancelled; no completed result published ***\n";
        return false;
    };

	// ── Poll for results ─────────────────────────────────────
	// The drive scans asynchronously.  We poll periodically to retrieve
	// C1/C2/CU counts and the current LBA position.  Each successful
	// poll returns one time-slice of aggregated error statistics.
	result.throughput.Begin(Diagnostics::ScanNowMs());
	if (!Diagnostics::CaptureScanSpeedChecked(m_drive,result.speed,scanCancelled)) return cancelPrimaryScan();
	Diagnostics::QualityRangeCursor primary(scanAudio);
	bool scanDone = false;
	DWORD lastReportedLBA = DWORD(-1);   // Tracks duplicate reports from the same position

	// ── Timer state for elapsed / ETA display ────────────────
	auto scanStartTime = std::chrono::steady_clock::now();
	auto lastProgressPaint = scanStartTime - std::chrono::milliseconds(250);
	auto lastPrimaryLBAProgress = scanStartTime;
	DWORD primaryProgressLBA = DWORD(-1);
	int lastLineLength = 0;              // For padding '\r' lines to clear remnants
	constexpr int BAR_WIDTH = 25;        // Width of the UTF-8 progress bar in columns
	constexpr auto PROGRESS_PAINT_INTERVAL = std::chrono::milliseconds(250);
	constexpr auto QCHECK_STALL_TIMEOUT = std::chrono::seconds(30);
	constexpr auto QCHECK_TOTAL_TIMEOUT = std::chrono::minutes(90);

	while (!scanDone || primary.More()) {
		if (scanDone) {
			if (!primary.Advance(primarySession,m_drive,startRange,scanCancelled)) {
				stopPrimaryScan();
				std::cout << "\nQuality scan stopped between audio ranges.\n";
				return false;
			}
			scanDone=false;
		}
		// ── Check for user cancellation ──────────────────────
		// Stop the hardware scan gracefully before returning so the drive
		// doesn't continue spinning in measurement mode indefinitely.
		if (scanCancelled()) return cancelPrimaryScan();

		// Plextor Q-Check is asynchronous — the drive scans internally and
		// we poll for updates.  Pioneer and LiteOn block on their SCSI
		// command sequence, so adding a fixed delay makes scans needlessly
		// slow.
        if (usePlextor && !m_drive.PlextorHasBufferedPoll())
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (scanCancelled()) return cancelPrimaryScan();

		int c1 = 0, c2 = 0, cu = 0;
		DWORD currentLBA = 0;
		DWORD measuredSectors = 0, requestedSectors = 0;
        bool sampleValid = usePlextor;

		// Poll the drive for the next time-slice of error statistics.
		// Returns false on communication failure, true otherwise.
		// `scanDone` is set to true by the driver when it reaches lastLBA.
		bool pollOk = usePlextor
			? m_drive.PlextorQCheckPoll(c1, c2, cu, currentLBA, scanDone)
			: (usePioneer ? m_drive.PioneerScanPoll(c1, c2, cu, currentLBA, scanDone,
				&sampleValid, &measuredSectors)
				: m_drive.LiteOnScanPoll(c1, c2, cu, currentLBA, scanDone, &measuredSectors, &sampleValid, &requestedSectors));

        if (!pollOk && useLiteOn && sampleValid && !evidence.mediumChanged &&
            RecordQualityPacket(result,primary,currentLBA,measuredSectors,c1,c2,cu,false,true,requestedSectors)) {
            std::cout << "\nCounter reset failed. Retained the final primary packet (C2 corrections "
                      << c2 << ", CU " << cu << "). Scan incomplete.\n";
            break;
        }
        if (scanCancelled()) {
            if (pollOk && sampleValid && !usePioneer && !evidence.mediumChanged && (cu || c2))
                RecordQualityPacket(result,primary,currentLBA,measuredSectors,c1,c2,cu,false,false,requestedSectors);
            return cancelPrimaryScan();
        }
        if (!pollOk) {
            if (usePioneer) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                if (scanCancelled()) return cancelPrimaryScan();
                pollOk=m_drive.PioneerScanPoll(c1,c2,cu,currentLBA,scanDone,&sampleValid,&measuredSectors);
            }
			if (!pollOk) {
				// Communication lost.  Stop the scan if possible.
				stopPrimaryScan();
				std::cout << "\nERROR: Drive communication failed or returned an invalid scan position";
				if (!result.samples.empty()) {
					std::cout << " after " << result.samples.size()
						<< " sample(s)";
					if (lastReportedLBA != DWORD(-1))
						std::cout << ", last sample at LBA " << lastReportedLBA;
					std::cout << ", coverage " << AudioScanCoverage(result).Describe();
					std::cout << "; partial data will not be rated";
				}
				std::cout << ".\n";
				return false;
			}
		}

		// LiteOn reports completion by position rather than through the poll
		// result. Detect it before filtering so a short scan's terminal sample
		// is not discarded as startup noise.


		// Empty and duplicate responses are normal briefly, but a drive that
		// never advances must not leave the workflow polling forever.
		auto primaryPollTime = std::chrono::steady_clock::now();
		if (scanDone || primaryProgressLBA == DWORD(-1) || currentLBA > primaryProgressLBA) {
			primaryProgressLBA = currentLBA;
			lastPrimaryLBAProgress = primaryPollTime;
		}
		else if (primaryPollTime - lastPrimaryLBAProgress >= QCHECK_STALL_TIMEOUT) {
			stopPrimaryScan();
			std::cout << "\nERROR: Quality scan stalled for 30 seconds at LBA "
				<< currentLBA << "; partial data will not be rated.\n";
			return false;
		}
		if (primaryPollTime - scanStartTime >= QCHECK_TOTAL_TIMEOUT) {
			stopPrimaryScan();
			std::cout << "\nERROR: Quality scan exceeded its 90-minute budget.\n";
			return false;
		}
        if (!Diagnostics::CaptureScanSpeedChecked(m_drive,result.speed,scanCancelled)) {
            if (!usePioneer && sampleValid && !evidence.mediumChanged && (c2 || cu))
                RecordQualityPacket(result,primary,currentLBA,measuredSectors,c1,c2,cu,false,false,requestedSectors);
            return cancelPrimaryScan();
        }

        if (usePlextor && measuredSectors==0 && currentLBA==0 && c1==0 && c2==0 && cu==0 && !scanDone)
            continue;
        const auto decision=primary.sequence.Observe(currentLBA,measuredSectors,c1,c2,cu,sampleValid);
        if (decision==Diagnostics::QualitySampleDecision::Invalid) {
            stopPrimaryScan();
            std::cout << "\nERROR: Invalid quality sample range, order or counter; pass incomplete.\n";
            return false;
        }
        if (decision==Diagnostics::QualitySampleDecision::Ignore) {
            if (sampleValid) RetainRepeatedErrors(result,currentLBA,c2,cu,usePioneer,false);
            continue;
        }
        lastReportedLBA=currentLBA;
        result.throughput.Observe(measuredSectors,Diagnostics::ScanNowMs());

		// ── Record the sample ────────────────────────────────
		QCheckSample sample;
		sample.lba = currentLBA;
		sample.measuredSectors = measuredSectors;
        sample.requestedSectors = requestedSectors;
		sample.elapsedMs = result.throughput.endMs-result.throughput.startMs;
		sample.c1 = c1;    // C1 corrections this time slice (first-level Reed-Solomon)
		// Pioneer's response field is E22: correctable second-decoder activity,
		// not verified E32/CU or a READ CD C2-pointer result. Keep it separate so
		// it remains diagnostic and cannot drive copy/no-copy decisions.
		if (usePioneer)
			sample.pioneerE22 = c2;
		else
			sample.c2 = c2;
		sample.cu = cu;     // Uncorrectable errors (both correction stages failed)
		result.samples.push_back(sample);
        result.startup.Record(sample.lba,sample.measuredSectors,sample.c1,usePioneer?sample.pioneerE22:sample.c2,sample.cu);

		// Running totals for summary statistics.
		result.totalC1 += sample.c1;
		result.totalC2 += sample.c2;
		result.totalCU += sample.cu;
		result.totalPioneerE22 += sample.pioneerE22;

		// Track peak values and their positions for the report.
		int idx = static_cast<int>(result.samples.size()) - 1;

		if (c1 > result.maxC1PerSample) {
			result.maxC1PerSample = c1;
			result.maxC1SampleIndex = idx;    // Sample index where peak C1 occurred
		}
		if (sample.c2 > result.maxC2PerSecond) {
			result.maxC2PerSecond = sample.c2;
			result.maxC2SecondIndex = idx;
		}
		if (sample.pioneerE22 > result.maxPioneerE22PerSecond) {
			result.maxPioneerE22PerSecond = sample.pioneerE22;
			result.maxPioneerE22SecondIndex = idx;
		}
		if (cu > result.maxCUPerSecond)
			result.maxCUPerSecond = cu;


		// ── Compute progress, elapsed, and ETA ───────────────
		// Progress is calculated from the LBA position relative to the
		// total scan range, not from sample count, since time slices
		// don't have a fixed sector width.
		double pct = 0.0;
		if (currentLBA >= firstLBA && result.totalSectors > 0) {
			pct = static_cast<double>(primary.Progress(currentLBA,measuredSectors)) * 100.0 / result.totalSectors;
			if (pct > 100.0) pct = 100.0;
		}

		auto now = std::chrono::steady_clock::now();
		int elapsedSec = static_cast<int>(
			std::chrono::duration_cast<std::chrono::seconds>(now - scanStartTime).count());

		// ETA: linear extrapolation from elapsed time and progress fraction.
		// Only shown after 1% progress to avoid wildly inaccurate estimates
		// during the initial seek.
		int etaSec = -1;
		if (pct > 1.0 && pct < 100.0) {
			double remaining = (100.0 - pct) / pct;
			etaSec = static_cast<int>(elapsedSec * remaining);
		}

		const bool shouldPaintProgress =
			scanDone || pct >= 100.0 ||
			(now - lastProgressPaint) >= PROGRESS_PAINT_INTERVAL;
		if (!shouldPaintProgress)
			continue;
		lastProgressPaint = now;

		// ── Format progress bar ──────────────────────────────
		// Uses UTF-8 block characters: █ (filled) and ░ (empty) for a
		// smooth visual progress indicator on the same console line (\r).
		int filled = static_cast<int>(pct * BAR_WIDTH / 100.0);
		std::ostringstream line;
		line << "\r  [";
		for (int i = 0; i < BAR_WIDTH; i++)
			line << (i < filled ? "\xe2\x96\x88" : "\xe2\x96\x91"); // █ or ░
		line << "] " << std::fixed << std::setprecision(1) << pct << "%";

		// Append elapsed time as M:SS.
		line << "  " << (elapsedSec / 60) << ":"
			<< std::setfill('0') << std::setw(2) << (elapsedSec % 60);

		// Append ETA in adaptive format (Xh Ym Zs / Xm Zs / Zs).
		if (etaSec >= 0) {
			line << " ETA:";
			if (etaSec >= 3600)
				line << (etaSec / 3600) << "h"
				<< std::setfill('0') << std::setw(2) << ((etaSec % 3600) / 60) << "m"
				<< std::setfill('0') << std::setw(2) << (etaSec % 60) << "s";
			else if (etaSec >= 60)
				line << (etaSec / 60) << "m"
				<< std::setfill('0') << std::setw(2) << (etaSec % 60) << "s";
			else
				line << etaSec << "s";
		}

		// Show live error counts so the user can spot problems immediately
		// without waiting for the full report.
		line << "  scan " << Diagnostics::ScanSpeedText(result.throughput.CurrentX())
			<< " (avg " << Diagnostics::ScanSpeedText(result.throughput.AverageX()) << ")";
		line << "  C1=" << c1;
		if (usePioneer)
			line << " E22=" << c2 << " CU=N/A";
		else
			line << " C2=" << c2 << " CU=" << (result.cuMeasured ? std::to_string(cu) : "N/A");

		// Pad with spaces to overwrite any leftover characters from a
		// longer previous line (e.g. when ETA shrinks).
		std::string output = line.str();
		if (static_cast<int>(output.size()) < lastLineLength)
			output.append(lastLineLength - output.size(), ' ');
		lastLineLength = static_cast<int>(output.size());

		std::cout << output << std::flush;
	}

	result.throughput.Finish(Diagnostics::ScanNowMs());
	if (!stopPrimaryScan()) {
		std::cout << "\nERROR: Could not stop the quality scan; drive closed. Reopen it before continuing.\n";
		return false;
	}
    if (scanCancelled()) return cancelPrimaryScan();
    if (!sameDisc()) return false;
	if (result.samples.empty()) {
		std::cout << "\nERROR: Quality scan completed without any usable measurement samples.\n";
		std::cout << "       The result cannot be rated.\n";
		return false;
	}

	// ── Print final elapsed time ─────────────────────────────
	auto scanEndTime = std::chrono::steady_clock::now();
	int totalElapsed = static_cast<int>(
		std::chrono::duration_cast<std::chrono::seconds>(scanEndTime - scanStartTime).count());

	// Format elapsed time in adaptive units (h/m/s) for readability.
	std::ostringstream elapsed;
	if (totalElapsed >= 3600)
		elapsed << (totalElapsed / 3600) << "h "
		<< std::setfill('0') << std::setw(2) << ((totalElapsed % 3600) / 60) << "m "
		<< std::setfill('0') << std::setw(2) << (totalElapsed % 60) << "s";
	else if (totalElapsed >= 60)
		elapsed << (totalElapsed / 60) << "m "
		<< std::setfill('0') << std::setw(2) << (totalElapsed % 60) << "s";
	else
		elapsed << totalElapsed << "s";

    std::cout << (result.primaryResetFailed ? "\n  Stopped after " : "\n  Done in ") << elapsed.str()
		<< " (" << result.samples.size() << " samples)\n";

	// Preserve every recorded observation. A large early count alone cannot
	// distinguish startup activity from an actual defect.
	RecalculateQCheckTotals(result);

	// Track whether the drive reported any C2 during the primary scan. Used
	// later to avoid a false c1Unverified flag: any reported C2 establishes
	// that the measurement mode is at least partially functional.
	bool hadC2BeforeRecheck = result.totalC2 > 0;

    if (!usePioneer && !result.primaryResetFailed && result.totalC2 &&
        !RecheckC2(result,scanBufferKB,medium,evidence,scanAudio)) return false;
    if (!usePioneer && result.totalC2)
        result.verification.Build(result,Diagnostics::BalanceLocations(disc));

	// Bucket both passes independently so the report and CSV retain where the
	// drive observed trouble, including a different location on the recheck.
	result.errorTracks = MapQCheckTrackErrors(result.samples, disc);
	result.c2RecheckErrorTracks =
		MapQCheckTrackErrors(result.c2RecheckSamples, disc);

	// Normalize each pass by measured coverage, never by poll count.
	const auto primaryC2 = BuildQCheckCounterGraph(result, &QCheckSample::c2);
	const auto primaryE22 = BuildQCheckCounterGraph(result, &QCheckSample::pioneerE22);
	const auto verifiedC2 = BuildQCheckCounterGraph(result, &QCheckSample::c2, 60, true);
	result.avgC2PerSecond = primaryC2.RateAvailable() ? primaryC2.average : 0.0;
	result.avgPioneerE22PerSecond = primaryE22.RateAvailable() ? primaryE22.average : 0.0;
	result.c2RecheckAvgC2PerSecond = verifiedC2.RateAvailable() ? verifiedC2.average : 0.0;

	// ── Sustained-level statistics ───────────────────────────
	// Compute the shared three-sample persistence diagnostic before rating.
	ComputeScanPeakContext(result.samples, result.speed.ActualSpeed(), result.peaks);
	ComputeTimedC1(result);

	// All C1 labels use the shared observed-rate policy. C2/CU evidence may
	// worsen the overall result but can never hide a worse C1 measurement.
	const auto c1Rating = result.c1.Rating();
	const bool anyC2 = result.totalC2 > 0 || result.c2RecheckTotal > 0;
    // Error-selected intervals are biased toward higher rates. Never
    // substitute their local averages for an average across all audio.
    const double worstC2Average = (result.TargetedRecheck() || !result.c2RecheckCompleted || result.silentRecheckRanges) ? result.avgC2PerSecond :
        std::max(result.avgC2PerSecond,result.c2RecheckAvgC2PerSecond);
	const std::string readRating = (result.totalCU > 0 || result.c2RecheckTotalCU > 0)
		? "BAD" : (anyC2 ? (worstC2Average >= 10.0 ? "POOR" : "FAIR") : "EXCELLENT");
	result.qualityRating = ScanQuality::CombineC1Quality(c1Rating, readRating);
    result.recheckC1=ScanQuality::SummarizeC1(C1Intervals(result.c2RecheckSamples),
        result.c2RecheckCompleted && !result.silentRecheckRanges && (result.c2RecheckTotalC1 || result.c2RecheckTotal || result.c2RecheckTotalCU));
    if (!result.TargetedRecheck() && result.recheckC1.RateAvailable())
        result.qualityRating=ScanQuality::CombineC1Quality(result.recheckC1.Rating(),result.qualityRating);
	result.averageC1Rating = ScanQuality::C1RatingName(c1Rating);
	result.sustainedC1Rating = RateSustainedC1(result.peaks);

	// ── Pioneer E22 diagnostic rating ────────────────────────
	// Only meaningful on Pioneer vendor scans; left empty otherwise.
	if (IsPioneerScanMethod(result.scanMethod)) {
		result.pioneerE22Rating = RatePioneerE22(
			result.totalPioneerE22,
			result.avgPioneerE22PerSecond,
			result.peaks);
	}

	// ── Flag potentially non-functional quality scan ─────────
	// A real CD always has some C1 correction activity — even a pristine
	// pressing produces a few C1 errors per second.  If the entire disc
	// scanned with zero C1 AND zero C2, the drive likely accepted the
	// vendor command but is not actually reporting CIRC statistics.
	// This is a known issue with drives that pass the capability probe
	// (e.g. respond to 0xE9/0xDF without error) but don't implement the
	// measurement mode in firmware.
	//
	// Guards against false positives:
	//   !hadC2BeforeRecheck — if the drive did report C2 in the primary
	//     scan, the measurement mode is at least partially functional.
	if (result.totalC1 == 0 && result.totalC2 == 0 && result.totalCU == 0
		&& !result.samples.empty() && !hadC2BeforeRecheck
		&& result.totalPioneerE22 == 0) {
		result.c1Unverified = true;
		result.c1.verified = false;
		result.qualityRating = "UNVERIFIED";
		result.averageC1Rating = "NOT RATED";
		// The sustained level is 0 because nothing was measured, not because
		// the disc is clean. "EXCELLENT" here would present a missing measurement
		// as a good result, which is the one thing this report must not do.
		result.sustainedC1Rating = "NOT RATED";
		if (!result.pioneerE22Rating.empty())
			result.pioneerE22Rating = "NOT RATED";
	}

	// A measured-region average is still useful, but gaps cannot establish
	// a whole-disc grade. Never mask a positive uncorrectable observation.
	if (!PrimaryCoverageComplete(result)) {
		if (result.qualityRating != "BAD" && !result.c1Unverified)
			result.qualityRating = "NOT RATED";
		if (usePioneer) result.pioneerE22Rating = "NOT RATED";
	}

	// ── Pioneer uncorrectable cross-check via CD Check (0xE6) ─
	// The vendor scan reported C1 + E22 but no CU. On Pioneer drives that still
	// implement the CD Check protocol, measure real uncorrectable (C2) data over
	// the same audio range so the report can give a true data-loss answer.
	//
	// E22 and E32 are distinct decoder outcomes: zero E22 does not prove zero
	// E32/CU. Keep CU unmeasured if the separate CD Check is unavailable.
	if (result.probe.cu) result.qualityRating="BAD";
    else if (result.probe.Warning() && result.qualityRating!="BAD" && result.qualityRating!="POOR")
        result.qualityRating="NOT RATED";

    if (usePioneer && !InterruptHandler::Instance().IsInterrupted()) {
		if (!RunPioneerCdCheckCrosscheck(disc, result)) {
            result.qualityRating=HasPioneerCdCheckLoss(result) ? "BAD" : "";
            return false;
        }
        if (!m_drive.IsOpen() || evidence.mediumChanged) return false;
		if (HasPioneerCdCheckLoss(result)) {
			// Uncorrectable data confirmed = data loss, regardless of the C1/E22
			// verdict. Escalate to BAD to match how CU > 0 is treated on the
			// Plextor/LiteOn backends.
			result.qualityRating = "BAD";
		}
		if (InterruptHandler::Instance().IsInterrupted()) {
			std::cout << "\n*** Quality scan cancelled during CD Check cross-check ***\n";
			return false;
		}
	}

    if (scanCancelled()) {
        std::cout << "\n*** Quality scan cancelled; no completed result published ***\n";
        return false;
    }
    } // Restore modes and release the tray before the last identity check.
    if (scanCancelled() || !sameDisc()) {
        result.qualityRating.clear();
        return false;
    }
    result.partialReportReady=result.primaryResetFailed;
    result.hardwareAdvice = QualityAdvice(result, ClassifyQCheckC2Stability(result));
    PrintQCheckReport(result);
    return !result.primaryResetFailed;
}

// ============================================================================
// RunPioneerCdCheckCrosscheck — Pioneer CD Check (0xE6) uncorrectable pass
// ----------------------------------------------------------------------------
// The Pioneer 0x3B/0x3C vendor quality scan reports C1 (BLER) and the E22
// second-stage counter but no uncorrectable (E32/CU) figure. The separate
// Pioneer CD Check (0xE6+0x300000) protocol DOES report a real C2-uncorrectable
// byte count. When the drive implements it, run it over the same audio range so
// the quality-scan report can show a genuine uncorrectable result. Fills the
// result.pioneerCdCheck* fields; returns true only on a complete valid
// measurement. The shared engine below also serves the standalone utility and
// Disc Balance, keeping inspection-state, retries, cleanup and validity aligned.
// ============================================================================
bool OpticalDrive::RunStandalonePioneerCdCheck(const DiscInfo& disc,
	PioneerCdCheckScanMode mode, PioneerCdCheckSummary& summary) {
	const bool measured = RunPioneerCdCheckMeasurement(disc, mode, summary);
	// Only menu 30 needs directions. Menu 7 already runs the hardware scan.
	if (summary.NativeUnavailable() && !InterruptHandler::Instance().IsInterrupted()) {
		std::cout << "  Use menu item 7 (Quality Scan) for Pioneer C1/BLER and E22 measurements.\n"
			<< "  Those counters cannot provide a CD Check grade or uncorrectable-byte count.\n";
	}
    if (!measured && !summary.cancelled && !summary.mediumChanged && !summary.cleanupFailed &&
        !g_interrupt.IsInterrupted() && summary.validSamples>0 && summary.worstC2Bytes>0 &&
        disc.mediaIdentity && m_drive.IsOpen() && m_drive.ReadMediaIdentity()==disc.mediaIdentity) {
        auto advice=DiscAdvice::Test("Incomplete Pioneer CD Check retained valid uncorrectable bytes.",
            "Make a secure backup now and verify the audio independently. No whole-disc grade.").For(DiscAdvice::Evidence::AudioRead);
        advice.detail=std::to_string(summary.worstC2Bytes)+" uncorrectable bytes in the worst valid window.";
        advice.Print(std::cout,"  ");
    }
    if (summary.cleanupFailed) {
        summary.completed = summary.reliable = false;
        m_drive.CloseAfterScanFailure();
        std::cout << "ERROR: CD Check cleanup failed. Reopen the drive.\n";
        return false;
    }
    return measured;
}

bool OpticalDrive::RunPioneerCdCheckMeasurement(const DiscInfo& disc,
	PioneerCdCheckScanMode mode, PioneerCdCheckSummary& summary,
    const char* progressLabel, const std::function<bool()>& speedAllowed, bool includePregaps) {
	summary = {};
	summary.mode = mode;

	PioneerVendor pv(m_drive);
	if (!pv.IsPioneerDrive()) {
		summary.failureReason = "Pioneer drive required";
		return false;
	}

	struct AudioRange {
		DWORD startLBA;
		DWORD endLBA;
	};
	std::vector<AudioRange> audioRanges;
    if (!Diagnostics::QualityAudioRanges(disc).empty()) {
        for (const auto& track : disc.tracks) {
            if (!track.isAudio || (disc.selectedSession && track.session != disc.selectedSession)) continue;
            const DWORD first = includePregaps ? (track.trackNumber == 1 ? 0 : track.pregapLBA) : track.startLBA;
            audioRanges.push_back({first,track.endLBA});
        }
    }
	if (audioRanges.empty()) {
		summary.failureReason = "no usable audio range";
		return false;
	}
	std::sort(audioRanges.begin(), audioRanges.end(),
		[](const AudioRange& a, const AudioRange& b) {
			return a.startLBA < b.startLBA;
		});
	const DWORD startLBA = audioRanges.front().startLBA;
	const DWORD endLBA = audioRanges.back().endLBA;

	constexpr DWORD kFrameOffset = 150;
	constexpr DWORD kInnerOffset = 0x6000 + kFrameOffset;
	constexpr DWORD kFrameToInner = 0x6000;
	constexpr DWORD kUnitSectors = 38;
	constexpr int kCommandRetries = 3;
	summary.startFrame = startLBA + kFrameOffset;
	summary.endFrame = endLBA + kFrameOffset;
	summary.lastFrame = summary.startFrame;

	// These guards also make the standalone menu option behave like Q-Check,
	// BLER, C2, Disc Rot, and Disc Balance. Nested uses are reference-safe.
	DriveDoorLockGuard doorLock(m_drive);
	PioneerPureReadOffGuard pureReadOff(m_drive, true);
	// Disc Balance owns its speed. The normal Performance preset also
	// requests maximum read speed, even for a Quick inspection.
	PioneerPerformanceModeGuard performanceMode(m_drive, !speedAllowed);
	PioneerCdInspectionGuard inspectionMode(m_drive, true);
	summary.inspectionModeActive = inspectionMode.inspectionModeActive();
    inspectionMode.TrackCleanup(summary.cleanupFailed);
	if (!summary.inspectionModeActive) {
		std::cout << "  NOTE: Pioneer inspection-state command was rejected; "
			"trying CD Check directly.\n";
	}

    auto interrupted = [&] {
        return g_interrupt.IsInterrupted() || summary.mediumChanged || m_drive.MonitoredReadStopped();
    };

	ScsiCommandSense startSense;
	bool cleanupFailed = false;
	auto commandError = [](const char* stage, const ScsiCommandSense& sense) {
		std::ostringstream message;
		message << stage;
		if (sense.key == 0xFF) return message.str() + " transport failure (no SCSI sense)";
		if (!sense.hasCodes) return message.str() + " failed (incomplete SCSI sense)";
		message << (sense.Deferred() ? " deferred error from a prior command (sense " : " rejected (sense ")
			<< std::uppercase << std::hex << std::setfill('0') << std::setw(2) << int(sense.key) << '/'
			<< std::setw(2) << int(sense.asc) << '/' << std::setw(2) << int(sense.ascq) << ')';
		if (sense.Rejected()) {
			message << (sense.asc == 0x24 ? " - invalid field in command (CDB)" : " - unsupported command opcode")
				<< " (" << sense.field.DescribeCdCheck() << ')';
		}
		return message.str();
	};
	auto readError = [&](const PioneerCdCheckResult& reading) {
		return reading.commandAccepted
			? "short result (" + std::to_string(reading.transferred) + "/64 bytes)"
			: commandError("result read", reading.sense);
	};
    // The Balance cross-check must retain faults even if a retry succeeds.
    // A rejected optional opcode/field alone says nothing about the medium.
    auto noteFault = [&](const ScsiCommandSense& sense,const std::string& reason) {
        if (sense.Rejected() || sense.BecomingReady()) return;
        if (sense.hasCodes && BalanceProbeEvidence::MediaInvalidated(sense.key,sense.asc))
            summary.mediumChanged=true;
        if (summary.commandFault.empty() || summary.mediumChanged) summary.commandFault=reason;
    };
	auto stopMeasurement = [&](DWORD frameAddress) {
		cleanupFailed = !pv.CdCheckStop(frameAddress + kFrameToInner, kUnitSectors);
        summary.cleanupFailed |= cleanupFailed;
		return !cleanupFailed;
	};
	auto startMeasurement = [&](DWORD frameAddress) {
		// Quick mode retries the entire start/read/stop sequence. Never
		// stack more starts on top of a potentially accepted command.
		const int starts = mode == PioneerCdCheckScanMode::Quick ? 1 : kCommandRetries;
		for (int attempt = 0; attempt < starts; ++attempt) {
			if (interrupted()) return false;
			if (pv.CdCheckStartWithSense(frameAddress + kFrameToInner, kUnitSectors, startSense)) {
				summary.protocolStarted = true;
				return true;
			}
            noteFault(startSense,commandError("start",startSense));
			summary.startRejected = startSense.Rejected();
			if (summary.startRejected) return false;
			// A current NOT READY response did not start a measurement.
			// A deferred error or transport failure leaves that uncertain.
			const bool notReady = startSense.Current() && startSense.key == 2;
			if (!notReady && !stopMeasurement(frameAddress)) return false;
            if (summary.mediumChanged) return false;
			if (attempt + 1 < starts) {
				if (interrupted()) return false;
				if (startSense.BecomingReady()) {
					if (!m_drive.WaitForDriveReady(3)) return false;
				} else {
					std::this_thread::sleep_for(std::chrono::milliseconds(100));
				}
			}
		}
		return false;
	};

	auto readMeasurement = [&](PioneerCdCheckResult& reading) {
		for (int attempt = 0; attempt < kCommandRetries; ++attempt) {
			if (interrupted()) return false;
			if (pv.CdCheckRead(reading)) return true;
            noteFault(reading.sense,readError(reading));
            if (summary.mediumChanged) return false;
			if (reading.sense.Rejected()) {
				// The start succeeded. The caller must still stop this window.
				summary.resultRejected = true;
				return false;
			}
			if (attempt + 1 < kCommandRetries)
				std::this_thread::sleep_for(std::chrono::milliseconds(
					mode == PioneerCdCheckScanMode::Quick ? 20 : 100));
		}
		return false;
	};

    auto recordMeasurement = [&](const PioneerCdCheckResult& reading, bool contributesCoverage=true) {
        if (contributesCoverage) {
            summary.lastValid = reading;
            ++summary.validSamples;
        }
		summary.worstC1Frames = std::max(summary.worstC1Frames,
			static_cast<int>(reading.c1Uncorrectable));
		summary.worstC2Bytes = std::max(summary.worstC2Bytes,
			static_cast<int>(reading.c2Uncorrectable));
		const PioneerCdCheckGrade grade = GradePioneerCdCheckSample(reading);
		const bool moreSevere = static_cast<int>(grade) >
			static_cast<int>(summary.worstGrade);
		const bool worseSameGrade = grade == summary.worstGrade &&
			(reading.c2Uncorrectable > summary.worstSample.c2Uncorrectable ||
			(reading.c2Uncorrectable == summary.worstSample.c2Uncorrectable &&
				reading.c1Uncorrectable > summary.worstSample.c1Uncorrectable));
		if (!summary.worstSample.valid || moreSevere || worseSameGrade) {
			summary.worstGrade = grade;
			summary.worstSample = reading;
		}
	};

	std::cout << "\n  Pioneer CD Check "
		<< (mode == PioneerCdCheckScanMode::Quick
			? "quick radial cross-check (0.05 mm samples)"
			: "full-range uncorrectable cross-check")
		<< " (0xE6)...\n";

	ProgressIndicator progress(40);
	progress.SetLabel(progressLabel ? progressLabel : "  CD Check");
	progress.Start();

	if (mode == PioneerCdCheckScanMode::Full) {
		DWORD totalSectors = 0;
		for (const auto& range : audioRanges) {
			const DWORD rangeSectors = range.endLBA - range.startLBA + 1;
			totalSectors += rangeSectors;
			summary.plannedSamples += static_cast<int>(
				(rangeSectors + kUnitSectors - 1) / kUnitSectors);
		}

		// READ BUFFER is the pacing operation used by the Pioneer utility. Do not
		// add a fixed polling delay: at the utility's estimated 8x inspection rate,
		// a new 38-sector result can be available about every 63 ms. Address
		// continuity below makes a skipped result an explicit unmeasured outcome.
		const auto scanDeadline = std::chrono::steady_clock::now() +
			std::chrono::minutes(90);
		constexpr auto kStallTimeout = std::chrono::seconds(30);
		DWORD completedSectors = 0;
		bool allRangesCompleted = true;

		for (const auto& range : audioRanges) {
			const DWORD rangeStartFrame = range.startLBA + kFrameOffset;
			const DWORD rangeEndFrame = range.endLBA + kFrameOffset;
			const DWORD rangeSectors = range.endLBA - range.startLBA + 1;

			if (!startMeasurement(rangeStartFrame)) {
				allRangesCompleted = false;
				if (interrupted()) {
					summary.cancelled = true;
					summary.failureReason = "cancelled";
				}
				else {
					summary.failureReason = commandError("start", startSense)
						+ " at LBA " + std::to_string(range.startLBA);
					if (cleanupFailed) summary.failureReason += ", stop failed";
				}
				break;
			}

			DWORD lastRecordedEnd = 0;
			bool haveRecordedAddress = false;
			bool rangeCompleted = false;
			auto lastProgressAt = std::chrono::steady_clock::now();

			while (std::chrono::steady_clock::now() < scanDeadline) {
				if (interrupted()) {
					summary.cancelled = true;
					summary.failureReason = "cancelled";
					break;
				}

				PioneerCdCheckResult reading;
				if (!readMeasurement(reading)) {
					summary.cancelled = interrupted();
					summary.failureReason = summary.cancelled ? "cancelled" : readError(reading);
					break;
				}

				const DWORD endAddress = reading.endAddress;
				summary.lastFrame = std::max(summary.lastFrame,
					static_cast<uint32_t>(endAddress));

				// Values below this track's start can be the completed result from the
				// preceding track. Ignore them until this track produces its first unit.
                if (endAddress >= rangeStartFrame && endAddress <= rangeEndFrame) {
                    const bool duplicate=haveRecordedAddress && endAddress==lastRecordedEnd;
                    const DWORD next = haveRecordedAddress ? lastRecordedEnd+1 : rangeStartFrame;
                    const DWORD expectedEnd=(std::min)(rangeEndFrame,next+kUnitSectors-1);
                    if (!reading.valid || !reading.dataValid) {
                        summary.sawInvalidMeasurement=true;
                        summary.failureReason="invalid error data in measurement sequence";
                        break;
                    }
                    if (duplicate) {
                        if (reading.c2Uncorrectable != summary.lastValid.c2Uncorrectable ||
                            reading.c1Uncorrectable != summary.lastValid.c1Uncorrectable) {
                            recordMeasurement(reading,false);
                            summary.sawInvalidMeasurement=true;
                            summary.failureReason="conflicting readings at the same address";
                            break;
                        }
                    } else if (endAddress != expectedEnd) {
                        recordMeasurement(reading,false);
                        summary.sawInvalidMeasurement=true;
                        summary.failureReason="measurement address gap or incomplete unit";
                        break;
                    } else {
                        recordMeasurement(reading);
                        lastRecordedEnd = endAddress;
                        haveRecordedAddress = true;
                        lastProgressAt = std::chrono::steady_clock::now();
                        const DWORD rangeDone=endAddress-rangeStartFrame+1;
                        progress.Update(static_cast<int>(completedSectors+rangeDone),
                            static_cast<int>(totalSectors));
                        if (endAddress==rangeEndFrame) {
                            rangeCompleted=true;
                            break;
                        }
                    }
                } else if (haveRecordedAddress || endAddress > rangeEndFrame) {
                    summary.sawInvalidMeasurement=true;
                    summary.failureReason="measurement outside requested track";
                    break;
                }

				if (std::chrono::steady_clock::now() - lastProgressAt >=
					kStallTimeout) {
					summary.failureReason = "measurement stalled";
					break;
				}
			}
			if (!stopMeasurement(rangeStartFrame)) {
				rangeCompleted = false;
				summary.failureReason += summary.failureReason.empty() ? "stop failed" : ", stop failed";
			}
			if (!rangeCompleted) {
				allRangesCompleted = false;
				if (summary.failureReason.empty())
					summary.failureReason = "measurement timed out";
				break;
			}
			completedSectors += rangeSectors;
		}

		summary.completed = allRangesCompleted && !summary.cancelled &&
			!summary.sawInvalidMeasurement &&
			summary.validSamples >= summary.plannedSamples;
	}
	else {
		// The utility's CD table has a dynamic coefficient at index 5:
		//   radius = sqrt(coefficient * frame + 655360000) / 1024
		// where coefficient = pitch * velocity / 75 / pi * 1048576.
		double linearVelocity = 0.0, trackPitch = 0.0;
		bool physicalParametersValid = false;
		for (int attempt = 0; attempt < kCommandRetries; ++attempt) {
			if (interrupted()) {
				summary.cancelled = true;
				summary.failureReason = "cancelled";
				break;
			}
			if (speedAllowed && !speedAllowed()) {
				summary.cancelled = interrupted();
				summary.failureReason = summary.cancelled ? "cancelled" : "speed unavailable or outside the balance limit";
				progress.Finish(false);
				return false;
			}
			physicalParametersValid =
				pv.GetCdPhysicalTrackParameters(endLBA + kInnerOffset,
					linearVelocity, trackPitch) &&
				std::isfinite(linearVelocity) && std::isfinite(trackPitch) &&
				linearVelocity >= 0.5 && linearVelocity <= 2.5 &&
				trackPitch >= 0.5 && trackPitch <= 3.0;
			if (physicalParametersValid) break;
			if (attempt + 1 < kCommandRetries)
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
		if (!physicalParametersValid) {
			// Standard CD CLV geometry keeps quick mode useful on firmware that
			// supports measurement but not the auxiliary physical-parameter query.
			linearVelocity = 1.2;
			trackPitch = 1.6; // micrometres, matching the vendor response units
			summary.usedFallbackGeometry = true;
		}
		constexpr double kPi = 3.1415926535;
		constexpr double kRadiusIntercept = 655360000.0; // 25 mm squared * 1024^2
		constexpr double kRadiusStepMm = 0.05;
		const double coefficient = trackPitch * linearVelocity / 75.0 / kPi *
			1048576.0;

		std::vector<DWORD> sampleFrames;
		for (const auto& range : audioRanges) {
			const DWORD rangeStartFrame = range.startLBA + kFrameOffset;
			const DWORD rangeEndFrame = range.endLBA + kFrameOffset;
			if (rangeEndFrame < rangeStartFrame + (kUnitSectors - 1)) {
				summary.sawInvalidMeasurement = true;
				summary.failureReason =
					"an audio track is shorter than one complete measurement window";
				break;
			}

			const DWORD lastSampleFrame = rangeEndFrame - (kUnitSectors - 1);
			DWORD frame = rangeStartFrame;
			const size_t firstRangeSample = sampleFrames.size();
			while (frame <= lastSampleFrame) {
				sampleFrames.push_back(frame);
				const double radius =
					std::sqrt(coefficient * frame + kRadiusIntercept) / 1024.0;
				const double nextRadius = radius + kRadiusStepMm;
				const double nextAddress =
					(nextRadius * nextRadius * 1048576.0 - kRadiusIntercept) /
					coefficient;
				DWORD nextFrame = static_cast<DWORD>(
					std::floor(std::max(0.0, nextAddress)));
				if (nextFrame <= frame)
					nextFrame = frame + kUnitSectors;
				frame = nextFrame;
			}
			if (sampleFrames.size() == firstRangeSample ||
				sampleFrames.back() != lastSampleFrame) {
				sampleFrames.push_back(lastSampleFrame);
			}
		}
		if (sampleFrames.empty()) {
			summary.sawInvalidMeasurement = true;
			if (summary.failureReason.empty()) {
				summary.failureReason =
					"no audio track contains a complete measurement window";
			}
		}
		summary.plannedSamples = static_cast<int>(sampleFrames.size());

		for (size_t sampleIndex = 0; sampleIndex < sampleFrames.size() &&
			!summary.cancelled && !summary.sawInvalidMeasurement; ++sampleIndex) {
			if (interrupted()) {
				summary.cancelled = true;
				summary.failureReason = "cancelled";
				break;
			}

			const DWORD targetFrame = sampleFrames[sampleIndex];
			const DWORD expectedEnd = targetFrame + kUnitSectors - 1;
			const DWORD targetLBA = targetFrame - kFrameOffset;
			bool sampleValid = false;
			bool becomingReady = false;
			std::ostringstream attempts;
			for (int measurementAttempt = 0;
				measurementAttempt < kCommandRetries && !sampleValid;
				++measurementAttempt) {
				if (interrupted()) {
					summary.cancelled = true;
					break;
				}
				if (speedAllowed && !speedAllowed()) {
					summary.failureReason = "speed unavailable, outside the balance limit or different from baseline";
					break;
				}
				// The geometry query can leave the pickup far from the first
				// sample. SEEK takes a disc LBA, unlike the vendor start command.
				// Some drives reject SEEK but still support CD Check.
				if (sampleIndex == 0 || measurementAttempt > 0) {
					if (becomingReady) {
						const bool ready = m_drive.WaitForDriveReady(3);
						if (interrupted()) { summary.cancelled = true; break; }
						if (!ready) {
							summary.failureReason = "drive did not become ready";
							break;
						}
						becomingReady = false;
					}
					if (!sampleIndex && !measurementAttempt)
						std::cout << "\n  Positioning for first CD Check sample at LBA "
							<< targetLBA << "...\n" << std::flush;
					if (!m_drive.SeekToLBA(targetLBA) && m_drive.LastSeekFoundNoMedium()) {
                        if (speedAllowed) summary.mediumChanged=true;
						summary.failureReason = "no disc present during positioning";
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(150));
					if (interrupted()) {
						summary.cancelled = true;
						break;
					}
				}
				std::string problem;
				const bool started = startMeasurement(targetFrame);
				if (!started) {
					becomingReady = startSense.BecomingReady();
					problem = commandError("start", startSense);
				}
				else {
					// At 8x a 38-sector window lasts about 63 ms. Read promptly
					// instead of sleeping 100 ms before the very first poll.
					const auto deadline = std::chrono::steady_clock::now() +
						std::chrono::seconds(sampleIndex == 0 && !measurementAttempt ? 10 : 5);
					PioneerCdCheckResult reading;
					do {
						if (!readMeasurement(reading)) {
							becomingReady = reading.sense.BecomingReady();
							problem = readError(reading);
							break;
						}
						// Quick requests a complete 38-sector window. An early
						// endpoint can be a stale or still-in-progress result.
						if (reading.valid && reading.dataValid && reading.teDataValid &&
							reading.endAddress == expectedEnd) {
							recordMeasurement(reading);
							summary.lastFrame = std::max(summary.lastFrame, reading.endAddress);
							sampleValid = true;
							break;
						}
						if (interrupted()) break;
						if (reading.endAddress > expectedEnd &&
							reading.endAddress != 0xFFFFFFFFu && reading.dataValid && reading.teDataValid)
							break;
						std::this_thread::sleep_for(std::chrono::milliseconds(20));
					} while (std::chrono::steady_clock::now() < deadline);
					if (!sampleValid && problem.empty()) {
						std::ostringstream details;
						details << "expected end frame " << expectedEnd
							<< ", got " << reading.endAddress
							<< ", counters " << (reading.dataValid ? "valid" : "unavailable")
							<< ", tracking error " << (reading.teDataValid ? "valid" : "unavailable");
						problem = details.str();
					}
				}
				if (started) stopMeasurement(targetFrame);
				if (interrupted()) { summary.cancelled = true; break; }
				if (cleanupFailed) {
					problem += problem.empty() ? "stop failed" : ", stop failed";
					sampleValid = false;
				}
				if (sampleValid && sampleIndex + 1 == sampleFrames.size() && speedAllowed && !speedAllowed()) {
					summary.cancelled = interrupted();
					summary.failureReason = "speed unavailable, outside the balance limit or different from baseline";
					sampleValid = false;
					break;
				}
				if (sampleValid) break;
				attempts << "\n    Attempt " << measurementAttempt + 1 << ": " << problem;
				if (summary.mediumChanged || summary.startRejected || summary.resultRejected || cleanupFailed) break;
			}

			if (summary.cancelled) {
				summary.failureReason = "cancelled";
				break;
			}
			if (!sampleValid) {
				summary.sawInvalidMeasurement = !summary.startRejected && !summary.resultRejected;
				std::ostringstream reason;
				reason << "radial sample " << sampleIndex + 1 << "/" << summary.plannedSamples
					<< " at LBA " << targetLBA << " (" << summary.validSamples << " valid)";
				if (!summary.failureReason.empty()) reason << ": " << summary.failureReason;
				summary.failureReason = reason.str() + attempts.str();
				break;
			}
			progress.Update(static_cast<int>(sampleIndex + 1),
				static_cast<int>(sampleFrames.size()));
		}
		summary.completed = !summary.cancelled && !summary.sawInvalidMeasurement &&
			summary.validSamples == summary.plannedSamples;
	}

	const bool unavailable = summary.NativeUnavailable();
	progress.Finish(summary.completed, -1, unavailable ? "CD Check unavailable - UNMEASURED" : nullptr);
	if (unavailable) {
		std::cout << "  " << summary.failureReason << "\n"
			<< "  The drive rejected the Pioneer CD Check (0xE6) "
			<< (summary.resultRejected ? "result read" : "start command") << " before any valid measurement.\n"
			<< "  Disc quality and uncorrectable error counts are unknown.\n";
		return false;
	}
	summary.reliable = summary.completed && summary.validSamples > 0 &&
		!summary.sawInvalidMeasurement && !summary.cancelled;
	if (!summary.reliable) {
		if (summary.failureReason.empty())
			summary.failureReason = "no complete valid measurement was produced";
		std::cout << "  CD Check " << summary.failureReason << " - coverage incomplete.\n";
		if (summary.worstC2Bytes > 0)
			std::cout << "  Retained " << summary.worstC2Bytes
				<< " uncorrectable byte(s) from a valid measurement window.\n";
		else
			std::cout << "  A clean uncorrectable result was not established.\n";
	}
	else if (summary.usedFallbackGeometry) {
		std::cout << "  NOTE: Quick mode used standard CD geometry because the drive "
			"did not return physical track parameters.\n";
	}
	return summary.reliable;
}

bool OpticalDrive::RunPioneerCdCheckCrosscheck(const DiscInfo& disc, QCheckResult& result) {
	result.pioneerCdCheckRun = false;
	result.pioneerCdCheckPartial = false;
	result.pioneerCdCheckC1Frames = 0;
	result.pioneerCdCheckC2Bytes = 0;

	PioneerCdCheckSummary summary;
    const bool complete=RunPioneerCdCheckMeasurement(disc,
        PioneerCdCheckScanMode::Full,summary,"  CD Check",{},true);
    result.pioneerCdCheckRun=complete && !summary.cleanupFailed && !summary.mediumChanged;
    result.pioneerCdCheckPartial=!result.pioneerCdCheckRun && (summary.validSamples || summary.worstC2Bytes);
	result.pioneerCdCheckC1Frames = summary.worstC1Frames;
	result.pioneerCdCheckC2Bytes = summary.worstC2Bytes;
    if (summary.cleanupFailed) {
        if (summary.worstC2Bytes)
            std::cout << "WARNING: " << summary.worstC2Bytes << " uncorrectable bytes observed.\n";
        std::cout << "ERROR: Pioneer CD Check cleanup failed. Reopen the drive.\n";
        m_drive.CloseAfterScanFailure();
    }
    return !summary.cleanupFailed && !summary.mediumChanged;
}

// ============================================================================
// PrintQCheckReport — Formatted console report with graphs
// ============================================================================
// Outputs a multi-section report covering:
//   1. Scan metadata (samples, duration, sectors)
//   2. Observed C1 error rates using shared OptiScan bands
//   3. Average and sustained C1 observed-rate tiers
//   4. C2 correction analysis with severity classification
//   5. CU (uncorrectable) count
//   6. Per-metric bar graphs (C1, C2, CU, and Pioneer E22 when available)
//   7. Combined absolute-threshold health map, including diagnostic E22*
//   8. Final quality verdict with colour-coded rating
// ============================================================================

static DiscAdvice::Recommendation QualityVerdict(const QCheckResult& result, QCheckC2Stability stability) {
    if (result.probe.cu || (result.cuMeasured && (result.totalCU || result.c2RecheckTotalCU)) ||
        HasPioneerCdCheckLoss(result)) return DiscAdvice::Uncorrectable;
    if (stability == QCheckC2Stability::Reproducible) return DiscAdvice::RepeatedC2;
    if (result.totalC2 || result.c2RecheckTotal || result.probe.c2) return DiscAdvice::CheckC2;
    if (result.qualityRating == "POOR" || result.qualityRating == "BAD" || result.qualityRating == "FAIR")
        return DiscAdvice::CheckQuality;
    if (!PrimaryCoverageComplete(result) || result.c1Unverified || result.samples.empty() ||
        (result.qualityRating != "GOOD" && result.qualityRating != "EXCELLENT"))
        return DiscAdvice::CheckMeasurement;
    if (IsPioneerScanMethod(result.scanMethod) && !result.pioneerCdCheckRun)
        return DiscAdvice::Test("Pioneer CD Check did not confirm whether any audio was uncorrectable.");
    return DiscAdvice::Clean;
}

static DiscAdvice::Recommendation QualityAdvice(const QCheckResult& result, QCheckC2Stability stability) {
    auto advice=QualityVerdict(result,stability);
    if (advice.action==DiscAdvice::Action::None) return advice;
    std::ostringstream details;
    if (result.probe.cu || result.probe.c2)
        details << "Discovery probe: " << result.probe.cu << " uncorrectable, " << result.probe.c2
            << " C2. Exact position unverified. ";
    if (result.totalC2 || result.c2RecheckTotal) {
        if (stability==QCheckC2Stability::RecheckCountersUnverified)
            details << "Silent recheck counters cannot confirm that corrections cleared. ";
        else details << C2StabilityText(stability,result) << ". ";
        if (stability==QCheckC2Stability::Reproducible) {
            auto b=result.c2RecheckSamples.begin();
            for (const auto& a:result.samples) {
                if (!a.c2 || !a.measuredSectors) continue;
                while (b!=result.c2RecheckSamples.end() && (!b->c2 || !b->measuredSectors ||
                    b->lba+b->measuredSectors<=a.lba)) ++b;
                if (b==result.c2RecheckSamples.end()) break;
                if (b->lba>=a.lba+a.measuredSectors) continue;
                details << "First overlapping correction windows at LBA " << (std::max)(a.lba,b->lba)
                    << "-" << (std::min)(a.lba+a.measuredSectors,b->lba+b->measuredSectors)-1
                    << ". Exact sector and audio loss are unproven. ";
                break;
            }
        }
    }
    if (result.cuMeasured && (result.totalCU || result.c2RecheckTotalCU)) {
        for (const auto& sample:result.totalCU ? result.samples : result.c2RecheckSamples)
            if (sample.cu && sample.measuredSectors) {
                details << "First uncorrectable window LBA " << sample.lba << "-"
                    << sample.lba+sample.measuredSectors-1 << ". ";
                break;
            }
    }
    if (HasPioneerCdCheckLoss(result)) details << "Pioneer CD Check reported uncorrectable bytes. ";
    if (result.c1.RateAvailable())
        details << "Average C1 " << std::fixed << std::setprecision(2) << result.avgC1PerSecond << "/s. ";
    details << "Primary coverage " << AudioScanCoverage(result).Describe();
    if (result.requestedSpeed>0) details << ", requested " << result.requestedSpeed << "x";
    if (result.speed.minimumKB && result.speed.maximumKB)
        details << ", observed " << result.speed.minimumKB << "-" << result.speed.maximumKB << " KB/s";
    details << ". Verify audio independently with Full Multi-Pass (12, option 3).";
    advice.detail=details.str();
    return advice;
}

void OpticalDrive::PrintQCheckReport(const QCheckResult& result) {
	// Pioneer exposes BLER plus E22, not verified C2/E32/CU. Keep its diagnostic
	// presentation separate from the Plextor/LiteOn C2 path.
	const bool pioneerScan = IsPioneerScanMethod(result.scanMethod);
	const bool pioneerE22Observed = pioneerScan;

	// Some backends (the Pioneer vendor scan) don't measure CU at all, so a
	// zero CU total is an absence of measurement, not a clean result. Gate the
	// CU verdict/graph/heatmap on this so we never imply a check that never ran.
	const bool cuMeasured = result.cuMeasured;
	const QCheckC2Stability c2Stability = ClassifyQCheckC2Stability(result);
	const auto c1Graph = BuildQCheckCounterGraph(result, &QCheckSample::c1);
	const auto c2Graph = BuildQCheckCounterGraph(result, &QCheckSample::c2);
	const auto cuGraph = BuildQCheckCounterGraph(result, &QCheckSample::cu);
	const auto e22Graph = BuildQCheckCounterGraph(result, &QCheckSample::pioneerE22);

	std::cout << "\n" << std::string(60, '=') << "\n";
	std::cout << "              CD QUALITY SCAN REPORT\n";
	std::cout << std::string(60, '=') << "\n";

	// ── Section 1: Scan metadata ─────────────────────────────
	std::cout << "\n--- Scan Info ---\n";
	if (!result.scanMethod.empty())
		std::cout << "  Scan method:     " << result.scanMethod << "\n";
	std::cout << "  Samples collected: " << result.samples.size() << "\n";
	std::cout << "  Disc length:       "
		<< (result.totalSeconds / 60) << ":"
		<< std::setfill('0') << std::setw(2) << (result.totalSeconds % 60)
		<< std::setfill(' ') << " (mm:ss)\n";
	std::cout << "  Requested sectors: " << result.totalSectors << "\n";
    std::cout << "  Primary coverage: " << AudioScanCoverage(result).Describe() << '\n';
    std::cout << "  Disc layout: " << result.discIdentity << "\n";
    PrintQualityEvidence(std::cout,result,"  ",false);
    Diagnostics::PrintScanTelemetry(std::cout,result.speed,result.throughput);
    std::cout << "  Sample grid: 75 sectors, origin LBA " << result.graphStartLba << "\n"
        << "  Startup cache preparation: " << (result.startupCacheCleared?"completed before scan start":"UNVERIFIED") << "\n";
    Diagnostics::PrintQualityStartup(std::cout,result.startup,pioneerScan?"E22":"C2",result.cuMeasured,true);
	std::cout << "  Peak confidence:   "
		<< ScanQuality::ConfidenceLabel(result.peaks.PeakConfidence()) << "\n";
	ScanQuality::PrintConfidenceCaveat(std::cout, result.peaks.PeakConfidence(), "    ");

	std::cout << "\n--- Primary C1 Observations ---\n";
	ScanQuality::PrintC1Summary(std::cout, result.c1, result.totalSectors);
	ScanQuality::PrintC1Policy(std::cout);

	// Hardware C2 counts describe second-stage correction activity on each
	// read. CU is reported separately, and Pioneer reports diagnostic E22.
	if (pioneerScan) {
		std::cout << "\n--- C2 Corrections ---\n";
		std::cout << "  C2 corrections: NOT MEASURED by Pioneer vendor scan\n";
		std::cout << "  Copy decision:          Requires CD Check, secure extraction/AccurateRip,\n";
		std::cout << "                          or another drive that reports verified C2/CU.\n";
		std::cout << "\n--- Pioneer E22 Diagnostic (Not a copy trigger) ---\n";
		std::cout << "  Meaning: Raw Pioneer firmware counter; common at low levels.\n";
		std::cout << "  Rating:      ";
		if (result.pioneerE22Rating == "Ideal" || result.pioneerE22Rating == "Good")
			Console::SetColorRGB(Console::Theme::GreenR, Console::Theme::GreenG, Console::Theme::GreenB);
		else if (result.pioneerE22Rating == "Concerning")
			Console::SetColorRGB(Console::Theme::RedR, Console::Theme::RedG, Console::Theme::RedB);
		else
			Console::SetColorRGB(Console::Theme::YellowR, Console::Theme::YellowG, Console::Theme::YellowB);
		std::cout << result.pioneerE22Rating;
		Console::Reset();
		std::cout << " (" << E22Assessment(result) << ")\n";
		std::cout << "  Total E22:        " << result.totalPioneerE22 << "\n";
		ScanQuality::PrintCounterSummary(std::cout, "E22", e22Graph);
		if (e22Graph.RateAvailable() && result.peaks.sustainedMeasurable)
			std::cout << "  Sustained E22/sec: " << result.peaks.sustainedPioneerE22PerSecond << "\n";
		else std::cout << "  Sustained E22: unavailable\n";

		if (e22Graph.RateAvailable() && std::all_of(result.samples.begin(), result.samples.end(),
			[](const QCheckSample& s) { return s.measuredSectors == 75; }) &&
			ScanQuality::TransientNoteWarranted(result.maxPioneerE22PerSecond,
				result.peaks.peakPioneerE22Transient,
				ScanQuality::kMinE22PeakWorthExplaining)) {
			ScanQuality::SeriesStats shown;
			shown.peak = result.maxPioneerE22PerSecond;
			shown.peakRunLength = result.peaks.peakPioneerE22RunLength;
			shown.sustainedPeak = result.peaks.sustainedPioneerE22PerSecond;
			ScanQuality::PrintWrapped(std::cout,
				ScanQuality::TransientNote("E22", shown), "  ");
		}
		// An E22 excursion at the same slice as the C1 excursion is one physical
		// event seen by two counters, so it is not independent corroboration.
		if (result.peaks.pioneerE22PeakTracksC1)
			ScanQuality::PrintWrapped(std::cout,
				"E22 and C1 peak at the same time slice - one event counted by two "
				"decoder stages, not two independent findings.", "  ");
		if (result.pioneerE22Rating == "NOT RATED" && PrimaryCoverageComplete(result))
			ScanQuality::PrintWrapped(std::cout,
				ScanQuality::UnratedNote("E22", result.peaks.scanSpeedX), "  ");
	}
	else {
		std::cout << "\n--- C2 Corrections ---\n";
		std::cout << "  Primary pass total:   " << result.totalC2 << "\n";
		ScanQuality::PrintCounterSummary(std::cout, "Primary C2 correction", c2Graph);

		// Classify C2 severity by average rate.
		if (result.totalC2 > 0 && c2Graph.RateAvailable()) {
			if (c2Graph.average < 1.0)
				std::cout << "  (few, isolated spikes)";
			else if (c2Graph.average < 10.0)
				std::cout << "  (moderate spike activity)";
			else
				std::cout << "  (frequent, sustained corrections)";
		}
		std::cout << "\n";

        if (!result.verification.text.empty()) {
            result.verification.Print(std::cout,"  ");
        } else if (result.c1Unverified || result.samples.empty()) {
            std::cout << "  C2 Assessment: UNVERIFIED - counter reporting was not confirmed\n";
        } else {
            std::cout << "  C2 Assessment: " << C2StabilityText(c2Stability,result) << '\n';
        }
    }

	// ── Section 6: CU (uncorrectable errors) ─────────────────
	// CU records uncorrectable errors. A counter alone cannot establish audibility.
	std::cout << "\n--- CU (Uncorrectable) ---\n";
	if (cuMeasured) {
		std::cout << "  Primary pass total: " << result.totalCU << "\n";
		std::cout << "  Primary pass max:   " << ScanQuality::CounterPeakText(cuGraph) << "\n";
		if (result.c2RecheckAttempted &&
			(!result.c2RecheckSamples.empty() || result.c2RecheckTotalCU > 0)) {
			std::cout << "  Verification "
				<< (result.c2RecheckCompleted ? "total: " : "partial total: ")
				<< result.c2RecheckTotalCU << "\n";
		}
		if (result.probe.cu)
            std::cout << "  CU Assessment: BAD - uncorrectable activity in the preliminary probe\n";
        else if ((result.c1Unverified || result.samples.empty()) && result.totalCU == 0 && result.c2RecheckTotalCU == 0)
			std::cout << "  CU Assessment: UNVERIFIED - counter reporting was not confirmed\n";
		else if (result.totalCU == 0 && result.c2RecheckTotalCU == 0)
			std::cout << "  CU Assessment: No uncorrectable activity reported in measured samples\n";
		else
			std::cout << "  CU Assessment: BAD - uncorrectable activity was reported\n";
	}
	else if (result.pioneerCdCheckRun || result.pioneerCdCheckPartial) {
		// The vendor scan has no CU counter, but the Pioneer CD Check (0xE6)
		// cross-check measured real uncorrectable data over the same range.
		std::cout << "  Source: Pioneer CD Check (0xE6) uncorrectable cross-check\n";
		std::cout << "  C1 uncorrectable frames: " << result.pioneerCdCheckC1Frames
			<< "  (worst window)\n";
		std::cout << "  C2 uncorrectable bytes:  " << result.pioneerCdCheckC2Bytes
			<< "  (worst window)\n";
		if (result.pioneerCdCheckPartial)
			std::cout << "  CU Assessment: " << PioneerCdCheckStatus(result) << "\n";
		else if (result.pioneerCdCheckC2Bytes == 0)
			std::cout << "  CU Assessment: GOOD - no uncorrectable (C2) data reported\n";
		else
			std::cout << "  CU Assessment: BAD - uncorrectable data present; data loss likely\n";
	}
	else {
		std::cout << "  CU Assessment: NOT MEASURED by this scan backend\n";
		std::cout << (pioneerScan
			? "  The Pioneer vendor scan reports C1/E22 only; CD Check was unavailable.\n"
			: "  This LiteOn counter protocol has no CU measurement.\n");
		std::cout << "  An absent CU counter cannot establish that all errors were correctable.\n";
	}

	if (cuMeasured && result.totalCU > 0) {
		bool first = true;
		std::cout << "  Affected tracks:";
		for (const auto& te : result.errorTracks) {
			if (te.cuCount == 0) continue;
			std::cout << (first ? " " : ", ") << te.Label()
				<< " (" << te.cuCount << " CU)";
			first = false;
		}
		if (first) std::cout << " (none mapped - sample LBAs outside any track range)";
		std::cout << "\n";
	}

	// ── Section 7: Distribution graphs ───────────────────────
	// Draw per-metric bar graphs showing error distribution over time.
	// Each column represents the peak within a time bucket; height shows the
	// error rate.  The C1 graph includes a reference line at 220/sec
	// (reference only, not a compliance test).
	if (!result.samples.empty()) {
		constexpr int GRAPH_WIDTH = 60;   // Columns in the bar graph
		constexpr int GRAPH_HEIGHT = 12;  // Rows in the bar graph

		// All measured metrics share one disc-position axis. Missing or partial
		// intervals remain visible; retained sample indices are never timestamps.
		auto plottedPeak = [](const ScanQuality::TimedCounterGraph& graph) {
			return graph.valid ? *std::max_element(graph.values.begin(), graph.values.end()) : 0;
		};

		if (c1Graph.rawCounts && c1Graph.valid) {
			std::cout << (result.c1Unverified
				? "\n  Graphs show recorded counts; the drive's error reporting is unverified.\n"
				: "\n  Graphs show counts per sample because sample duration could not be verified.\n");
		}

		// ── C1 distribution graph ────────────────────────────
		int peakC1 = plottedPeak(c1Graph);
		if (c1Graph.valid) {
			// Y-axis minimum of 250 ensures the 220/sec reference line is
			// always visible even on pristine discs with very low C1.
			int graphMax = std::max(peakC1, c1Graph.rawCounts ? 1 : 250);
			const auto& buckets = c1Graph.values;
			Console::GraphOptions opts;
			opts.title = "C1 Error Distribution - Primary Pass (BLER)";
			opts.subtitle = c1Graph.rawCounts ? "Recorded C1 counts per sample; per-second rate unavailable"
				: "Measured interval rates in whole errors/sec";
			opts.width = GRAPH_WIDTH;
			opts.height = GRAPH_HEIGHT;
			Console::ConfigureC1Graph(opts);
			Console::ConfigureTimedGraph(opts, c1Graph);
			Console::DrawBarGraph(buckets, graphMax, opts, result.totalSeconds);

			// The raw-peak graph retains brief excursions; their cause is unknown.
			if (!c1Graph.rawCounts && peakC1 >= ScanQuality::kC1GraphHighThreshold)
				std::cout << "  Raw C1 crosses the 220/sec reference. A raw peak alone "
					"does not establish a 10-second BLER failure.\n";

		}

		// ── C2 distribution graph ────────────────────────────
		if (!pioneerScan) {
			int peakC2 = plottedPeak(c2Graph);
			if (c2Graph.valid && (peakC2 > 0 || c2Graph.rawCounts)) {
				const auto& buckets = c2Graph.values;
				Console::GraphOptions opts;
				opts.title = "C2 Corrections - Primary Pass";
				opts.unitSuffix = "/sec";
				opts.subtitle = c2Graph.rawCounts ? "C2 corrections per sample. Per-second rate unavailable"
					: "Columns follow disc position. Height shows C2 corrections per second";
				opts.width = GRAPH_WIDTH;
				opts.height = GRAPH_HEIGHT;
				opts.severityLowThreshold = 5;
				opts.severityHighThreshold = 20;
				opts.severityLowLabel = "1-4/sec low";
				opts.severityModerateLabel = "5-19/sec moderate";
				opts.severityHighLabel = "20+/sec high";
				Console::ConfigureTimedGraph(opts, c2Graph);
				Console::DrawBarGraph(buckets, std::max(peakC2, 1), opts, result.totalSeconds);
			}
			else if (c2Graph.valid && PrimaryCoverageComplete(result)) {
				Console::SetColorRGB(Console::Theme::GreenR, Console::Theme::GreenG, Console::Theme::GreenB);
				std::cout << "\n  " << Console::Sym::Check << " No C2 corrections reported on the first pass.\n";
				Console::Reset();
			}
		}

		// ── Pioneer E22 diagnostic distribution graph ──────────
		// E22 is not verified C2/CU and cannot drive copy guidance, but its
		// radial/time distribution is still useful. Keep it on a dedicated,
		// explicitly diagnostic graph so it cannot be mistaken for C2.
		if (pioneerScan) {
			int peakE22 = plottedPeak(e22Graph);
			if (e22Graph.valid && (peakE22 > 0 || e22Graph.rawCounts)) {
				const auto& buckets = e22Graph.values;
				Console::GraphOptions opts;
				opts.title = "Pioneer E22 Distribution (Diagnostic Only)";
				opts.subtitle = e22Graph.rawCounts ? "Recorded E22 counts per sample; diagnostic only; per-second rate unavailable"
					: "Columns follow disc position; E22 is diagnostic, not C2/CU";
				opts.width = GRAPH_WIDTH;
				opts.height = GRAPH_HEIGHT;
				opts.unitSuffix = "/sec";
				opts.severityLowThreshold = 25;
				opts.severityHighThreshold = 100;
				opts.severityLowLabel = "1-24/sec low";
				opts.severityModerateLabel = "25-99/sec elevated";
				opts.severityHighLabel = "100+/sec heavy";
				// Use the E22 peak-rating ceiling as the minimum Y scale so a 33/sec
				// peak is shown as elevated, not misleadingly rendered full-height.
				int graphMax = std::max(peakE22, e22Graph.rawCounts ? 1 : 100);
				Console::ConfigureTimedGraph(opts, e22Graph);
				Console::DrawBarGraph(buckets, graphMax, opts, result.totalSeconds);
			}
			else if (e22Graph.valid && PrimaryCoverageComplete(result)) {
				Console::SetColorRGB(Console::Theme::GreenR, Console::Theme::GreenG, Console::Theme::GreenB);
				std::cout << "\n  " << Console::Sym::Check
					<< " No Pioneer E22 diagnostic activity reported.\n";
				Console::Reset();
			}
		}

		// ── CU distribution graph ────────────────────────────
		// Skip entirely when the backend doesn't measure CU: an all-zero graph
		// or a green "No CU events" check would both misrepresent unmeasured
		// data as a clean result.
		if (cuMeasured) {
			int peakCU = plottedPeak(cuGraph);
			if (cuGraph.valid && (peakCU > 0 || cuGraph.rawCounts)) {
				const auto& buckets = cuGraph.values;
				Console::GraphOptions opts;
				opts.title = "CU (Uncorrectable) Distribution - Primary Pass";
				opts.unitSuffix = "/sec";
				opts.subtitle = cuGraph.rawCounts ? "Recorded CU counts per sample; per-second rate unavailable"
					: "Columns follow disc position; height = measured CU rate";
				opts.width = GRAPH_WIDTH;
				opts.height = GRAPH_HEIGHT;
				Console::ConfigureTimedGraph(opts, cuGraph);
				Console::DrawBarGraph(buckets, std::max(peakCU, 1), opts, result.totalSeconds);
			}
			else if (cuGraph.valid && PrimaryCoverageComplete(result)) {
				Console::SetColorRGB(Console::Theme::GreenR, Console::Theme::GreenG, Console::Theme::GreenB);
				std::cout << "\n  " << Console::Sym::Check << " No CU events on primary pass.\n";
				Console::Reset();
			}
		}

		// ── Section 8: Disc health heatmap ────────────────────
		// One row per measured metric. Each cell is tiered by an absolute
		// threshold (not peak-normalised), so a healthy disc reads almost
		// entirely "none" and trouble spots stand out by colour rather than
		// relative height. Pioneer E22 is included as a clearly marked
		// diagnostic row; it remains excluded from copy/no-copy decisions.
		const bool includeC2InCombined = !pioneerScan;

		std::vector<Console::HeatmapRow> heat;
		if (c1Graph.valid && !c1Graph.rawCounts) {
			Console::HeatmapRow r;
			r.label = "C1";
			r.values = c1Graph.values;
			r.coverageAware = true;
			r.partialCoverage = c1Graph.partialCoverage;
			r.lowThresh = ScanQuality::kC1GraphLowThreshold;      // 1-49/sec = low
			r.highThresh = ScanQuality::kC1GraphHighThreshold;    // >=220/sec = high observed rate
			heat.push_back(std::move(r));
		}
		if (includeC2InCombined && c2Graph.valid && !c2Graph.rawCounts) {
			Console::HeatmapRow r;
			r.label = "C2";
			r.values = c2Graph.values;
			r.coverageAware = true;
			r.partialCoverage = c2Graph.partialCoverage;
			r.lowThresh = 5;
			r.highThresh = 20;
			heat.push_back(std::move(r));
		}
		if (pioneerScan && e22Graph.valid && !e22Graph.rawCounts) {
			Console::HeatmapRow r;
			r.label = "E22*";
			r.values = e22Graph.values;
			r.coverageAware = true;
			r.partialCoverage = e22Graph.partialCoverage;
			r.lowThresh = 25;
			r.highThresh = 100;
			heat.push_back(std::move(r));
		}
		if (cuMeasured && cuGraph.valid && !cuGraph.rawCounts) {
			Console::HeatmapRow r;
			r.label = "CU";
			r.values = cuGraph.values;
			r.coverageAware = true;
			r.partialCoverage = cuGraph.partialCoverage;
			r.lowThresh = 2;       // any CU is a concern
			r.highThresh = 5;
			heat.push_back(std::move(r));
		}

		const std::string subtitle = pioneerScan
			? "Columns follow disc position; ? unmeasured, ~ partial; E22* diagnostic only"
			: "Columns follow disc position; ? unmeasured, ~ partial; colour = observed rate";

		// Build the "(C1, C2, CU)" title from the rows actually shown so it can't
		// advertise a CU row the backend never measured.
		std::string heatTitle = "Primary Pass Disc Health Map (";
		for (size_t i = 0; i < heat.size(); ++i) {
			if (i > 0) heatTitle += ", ";
			heatTitle += heat[i].label;
		}
		heatTitle += ")";
		Console::DrawHeatmap(heat, heatTitle, subtitle, result.totalSeconds,
			result.graphStartLba, result.graphSectors);

		// Captions use the same normalized observations as the plotted columns.
		Console::SetColorRGB(Console::Theme::DimR, Console::Theme::DimG, Console::Theme::DimB);
		auto printPeak = [](const char* label, const ScanQuality::TimedCounterGraph& graph) {
			std::cout << "  " << label << " peak: ";
			if (graph.valid) std::cout << graph.peak << (graph.rawCounts ? "/sample" : "/sec");
			else std::cout << "unavailable";
		};
		printPeak("Primary C1",c1Graph);
		if (includeC2InCombined) printPeak("C2",c2Graph);
		if (cuMeasured) printPeak("CU",cuGraph);
		if (pioneerE22Observed) printPeak("E22 (diagnostic)",e22Graph);
		std::cout << "\n";
		Console::Reset();
	}

	// ── Final verdict ────────────────────────────────────────
	// Colour-coded overall quality rating with actionable advice.
	Console::SetColorRGB(Console::Theme::DimR, Console::Theme::DimG, Console::Theme::DimB);
	std::cout << "\n" << std::string(60, '-') << "\n";

	std::string qr = result.qualityRating;
	if (qr == "EXCELLENT" || qr == "GOOD")
		Console::SetColorRGB(Console::Theme::GreenR, Console::Theme::GreenG, Console::Theme::GreenB);
	else if (qr == "FAIR" || qr == "UNVERIFIED" || qr == "NOT RATED")
		Console::SetColorRGB(Console::Theme::YellowR, Console::Theme::YellowG, Console::Theme::YellowB);
	else
		Console::SetColorRGB(Console::Theme::RedR, Console::Theme::RedG, Console::Theme::RedB);

	std::cout << (pioneerScan && !result.pioneerCdCheckRun && !HasPioneerCdCheckLoss(result)
		? "  C1 QUALITY:    " : "  QUALITY:       ") << qr << "\n";
	Console::Reset();

	if (!pioneerScan && result.totalC2 > 0) {
		std::cout << "  C2 corrections: ";
		if (!c2Graph.RateAvailable() || c2Graph.average < 1.0)
			Console::SetColorRGB(Console::Theme::YellowR, Console::Theme::YellowG, Console::Theme::YellowB);
		else
			Console::SetColorRGB(Console::Theme::RedR, Console::Theme::RedG, Console::Theme::RedB);
		if (!c2Graph.RateAvailable())
			std::cout << "Observed; rate unavailable";
		else if (c2Graph.average < 1.0)
			std::cout << "Isolated";
		else if (c2Graph.average < 10.0)
			std::cout << "Moderate";
		else
			std::cout << "Heavy";
		Console::Reset();
		std::cout << " (" << result.totalC2 << " total, peak "
			<< ScanQuality::CounterPeakText(c2Graph) << ")\n";
	}
	if (!pioneerScan && result.verification.text.empty()) {
		std::cout << "  C2 Stability:   ";
		if (c2Stability == QCheckC2Stability::Unrecoverable ||
			c2Stability == QCheckC2Stability::Reproducible)
			Console::SetColorRGB(Console::Theme::RedR, Console::Theme::RedG, Console::Theme::RedB);
		else if (c2Stability == QCheckC2Stability::NoActivity &&
			!result.c1Unverified && PrimaryCoverageComplete(result))
			Console::SetColorRGB(Console::Theme::GreenR, Console::Theme::GreenG, Console::Theme::GreenB);
		else
			Console::SetColorRGB(Console::Theme::YellowR, Console::Theme::YellowG, Console::Theme::YellowB);
		std::cout << C2StabilityText(c2Stability, result);
		Console::Reset();
		std::cout << "\n";
	}
	if (pioneerE22Observed) {
		std::cout << "  Pioneer E22:   ";
		if (result.pioneerE22Rating == "Ideal" || result.pioneerE22Rating == "Good")
			Console::SetColorRGB(Console::Theme::GreenR, Console::Theme::GreenG, Console::Theme::GreenB);
		else if (result.pioneerE22Rating == "Acceptable" || result.pioneerE22Rating == "NOT RATED")
			Console::SetColorRGB(Console::Theme::YellowR, Console::Theme::YellowG, Console::Theme::YellowB);
		else
			Console::SetColorRGB(Console::Theme::RedR, Console::Theme::RedG, Console::Theme::RedB);
		std::cout << result.pioneerE22Rating;
		Console::Reset();
		std::cout << " (" << result.totalPioneerE22
			<< " total, peak " << ScanQuality::CounterPeakText(e22Graph) << ")\n";
	}
	if (pioneerScan) {
		std::cout << "  Data-Loss Check: " << PioneerCdCheckStatus(result) << "\n";
	}
	std::cout << "  Prior Copy:     NOT VERIFIED BY THIS QUALITY SCAN\n";
    QualityAdvice(result, c2Stability).Print(std::cout, "  ");

	Console::SetColorRGB(Console::Theme::DimR, Console::Theme::DimG, Console::Theme::DimB);
	std::cout << std::string(60, '-') << "\n";
	Console::Reset();

	// Actionable recommendation based on the overall rating and repeatability.
	if (qr == "BAD") {
		std::cout << "  Uncorrectable activity detected. Prioritize verified recovery.\n";
	}
	else if (!PrimaryCoverageComplete(result)) {
		std::cout << "  Coverage is incomplete or unverified. The measurements apply only to the observed windows.\n";
	}
	else if (!pioneerScan && c2Stability == QCheckC2Stability::Intermittent) {
		std::cout << "  Only the original scan reported C2 corrections.\n"
			<< "  Use Safe mode and verify the rip independently.\n";
	}
	else if (qr == "EXCELLENT") {
		if (pioneerScan && !result.pioneerCdCheckRun)
			std::cout << "  C1 quality is excellent; copyability remains unmeasured.\n";
		else
			std::cout << "  Low C1 activity observed in this scan; copy integrity requires verification.\n";
	}
	else if (qr == "GOOD") {
		if (pioneerScan && !result.pioneerCdCheckRun)
			std::cout << "  C1 average is in the GOOD rate band; copyability remains unmeasured.\n";
		else
			std::cout << "  C1 average is in the GOOD rate band for this scan.\n";
	}
	else if (qr == "FAIR") {
		if (result.totalC2 > 0)
			std::cout << "  C2 corrections were reported. Verify the rip independently.\n";
		else
			std::cout << "  Elevated C1 rate. Consider cleaning the disc.\n";
	}
	else if (qr == "POOR")
		std::cout << "  Significant errors. Back up this disc.\n";
	else if (qr == "UNVERIFIED" || qr == "NOT RATED")
		std::cout << "  Measurement unavailable or unverified; no clean result is established.\n";
	else
		std::cout << "  Critical errors detected. Data loss likely.\n";
	if (pioneerScan)
		std::cout << "  Use menu 12 (Multi-Pass Verification) to check audio read consistency independently.\n";
	std::cout << std::string(60, '=') << "\n";

	// ── Drive compatibility warning ──────────────────────────
	if (result.c1Unverified) {
		Console::SetColorRGB(Console::Theme::YellowR, Console::Theme::YellowG, Console::Theme::YellowB);
		std::cout << "\n  ** WARNING: Zero C1 errors across entire disc. **\n";
		Console::Reset();
		std::cout << "     This is extremely unlikely on any real CD.\n"
			<< "     Your drive may have accepted the quality scan command\n"
			<< "     but does not actually report CIRC error statistics.\n"
			<< "     Quality scan results from this drive are unreliable.\n\n"
			<< "     Suggestions:\n"
			<< "       - Try Multi-Pass Verification (option 12) for independent audio reads.\n"
			<< "       - Use a known-compatible drive (Plextor PX-708A\n"
			<< "         through PX-760A, or LiteOn/MediaTek-based).\n";
	}
}

// ============================================================================
// SaveQCheckLog — Export scan data to CSV for external analysis
// ============================================================================
// Format: commented header block with summary statistics, followed by a
// CSV table with one row per time-slice sample. Plextor/LiteOn rows identify
// the primary or verification pass and contain C1/C2/CU; Pioneer rows contain
// only the measured C1 and diagnostic E22.
// The header uses '#' prefixes so it's ignored by most CSV parsers but
// readable when opened in a text editor.
// ============================================================================
bool OpticalDrive::SaveQCheckLog(const QCheckResult& result, const std::wstring& filename) {
	std::ofstream log(std::filesystem::path(filename), std::ios::out | std::ios::trunc);
	if (!log) return false;
	// Pioneer E22 is a separate diagnostic column. Do not export placeholder
	// numeric-zero C2/CU fields: downstream tools could mistake them for clean
	// measurements even when the metadata says those counters were unavailable.
	const bool pioneerScan = IsPioneerScanMethod(result.scanMethod);
	const QCheckC2Stability c2Stability = ClassifyQCheckC2Stability(result);
	const auto c1Graph = BuildQCheckCounterGraph(result, &QCheckSample::c1);
	const auto c2Graph = BuildQCheckCounterGraph(result, &QCheckSample::c2);
	const auto cuGraph = BuildQCheckCounterGraph(result, &QCheckSample::cu);
	const auto e22Graph = BuildQCheckCounterGraph(result, &QCheckSample::pioneerE22);
	const auto recheckGraph = BuildQCheckCounterGraph(result, &QCheckSample::c2, 60, true);


	// ── Header block: summary statistics ─────────────────────
	// Written as '#'-prefixed comments so CSV parsers skip them but
	// humans can read the summary without importing into a spreadsheet.
	log << "# ==============================\n";
	log << "# CD Quality Scan Log\n";
	log << "# ==============================\n";
	log << BuildInfo::Current().csv;
	log << "#\n";
	if (!result.scanMethod.empty())
		log << "# Scan Method:           " << result.scanMethod << "\n";
	log << (pioneerScan && !result.pioneerCdCheckRun && !HasPioneerCdCheckLoss(result)
		? "# C1 Quality Rating:     " : "# Quality Rating:        ")
		<< result.qualityRating << "\n";
	if (pioneerScan) {
		log << "# Data-Loss Check:       " << PioneerCdCheckStatus(result) << "\n";
	}
	log << "# Prior Copy:            NOT VERIFIED BY THIS QUALITY SCAN\n";
    QualityAdvice(result, c2Stability).Print(log, "# ");
	log << "# Total Sectors:         " << result.totalSectors << "\n";
	log << "# Primary Samples:       " << result.samples.size() << "\n";
	PrintQCheckCoverage(log, result, "# ");
	if (result.c2RecheckAttempted)
		log << "# Verification Samples:  " << result.c2RecheckSamples.size() << "\n";
	log << "# Disc Length:           "
		<< (result.totalSeconds / 60) << ":"
		<< std::setfill('0') << std::setw(2) << (result.totalSeconds % 60)
		<< std::setfill(' ') << " (mm:ss)\n";
	log << "#\n";
	log << "# --- Primary C1 Observations ---\n";
	ScanQuality::PrintC1Summary(log, result.c1, result.totalSectors, "# ");
	ScanQuality::PrintC1Policy(log, "# ");
    log << "# Disc layout: " << result.discIdentity << "\n";
    PrintQualityEvidence(log,result,"# ",true);
    Diagnostics::PrintScanTelemetry(log,result.speed,result.throughput,"# ");
    log << "# Sample grid: 75 sectors, origin LBA " << result.graphStartLba << "\n"
        << "# Startup cache preparation: " << (result.startupCacheCleared?"completed before scan start":"UNVERIFIED") << "\n";
    Diagnostics::PrintQualityStartup(log,result.startup,pioneerScan?"E22":"C2",result.cuMeasured,true,"# ");
    if (result.c2RecheckAttempted) {
        log << "# Verification pass speed measurements:\n";
        Diagnostics::PrintScanTelemetry(log,result.recheckSpeed,result.recheckThroughput,"# ");
        log << "# Verification startup cache preparation: " << (result.recheckStartupCacheCleared?"completed":"UNVERIFIED") << "\n";
        Diagnostics::PrintQualityStartup(log,result.recheckStartup,"C2",result.cuMeasured,true,"# ");
    }
	log << "#\n";
	log << "# --- C2 Corrections ---\n";
	if (pioneerScan) {
		log << "# C2 corrections: Not measured by Pioneer Q-Check vendor scan\n";
	}
	else {
        result.verification.Print(log,"# ");
		log << "# Primary C2 corrections: " << result.totalC2 << "\n";
		ScanQuality::PrintCounterSummary(log, "Primary C2 correction", c2Graph, "# ");

		if (result.totalC2 > 0) {
			log << "# Primary Affected:      ";
			bool first = true;
			for (const auto& te : result.errorTracks) {
				if (te.c2Count == 0) continue;
				log << (first ? "" : ", ") << te.Label() << "(" << te.c2Count << ")";
				first = false;
			}
			if (first) log << "(none mapped)";
			log << "\n";
		}
		if (result.c2RecheckAttempted) {
			log << "# Verification Pass:     "
				<< (result.c2RecheckCompleted ? "COMPLETE" : "INCOMPLETE") << "\n";
			if (result.c2RecheckCompleted) {
				log << "# Verification Total C1: " << result.c2RecheckTotalC1 << "\n";
				log << "# Verification C2 corrections: " << result.c2RecheckTotal << "\n";
				log << "# Verification Total CU: " << (result.cuMeasured ? std::to_string(result.c2RecheckTotalCU) : "NOT MEASURED") << "\n";
				ScanQuality::PrintCounterSummary(log, "Verification C2 correction", recheckGraph, "# ");

				if (result.c2RecheckTotal > 0 || result.c2RecheckTotalCU > 0) {
					log << "# Verification Affected: ";
					bool first = true;
					for (const auto& te : result.c2RecheckErrorTracks) {
						if (te.c2Count == 0 && te.cuCount == 0) continue;
						log << (first ? "" : ", ") << te.Label() << "(";
						if (te.c2Count > 0) log << C2CorrectionCount(te.c2Count);
						if (te.c2Count > 0 && te.cuCount > 0) log << ", ";
						if (te.cuCount > 0) log << te.cuCount << " CU";
						log << ")";
						first = false;
					}
					if (first) log << "(none mapped)";
					log << "\n";
				}
			}
			else {
				log << "# Verification Partial C1: " << result.c2RecheckTotalC1 << "\n";
				log << "# Verification C2 corrections (partial): " << result.c2RecheckTotal << "\n";
				log << "# Verification Partial CU: " << (result.cuMeasured ? std::to_string(result.c2RecheckTotalCU) : "NOT MEASURED") << "\n";
				ScanQuality::PrintCounterSummary(log, "Verification partial C2 correction", recheckGraph, "# ");
				if (!result.c2RecheckErrorTracks.empty()) {
					log << "# Partial Pass Affected: ";
					bool first = true;
					for (const auto& te : result.c2RecheckErrorTracks) {
						if (te.c2Count == 0 && te.cuCount == 0) continue;
						log << (first ? "" : ", ") << te.Label() << "(";
						if (te.c2Count > 0) log << C2CorrectionCount(te.c2Count);
						if (te.c2Count > 0 && te.cuCount > 0) log << ", ";
						if (te.cuCount > 0) log << te.cuCount << " CU";
						log << ")";
						first = false;
					}
					log << "\n";
				}
			}
		}
		log << "# C2 Stability:          " << C2StabilityText(c2Stability, result) << "\n";
		if (c2Stability == QCheckC2Stability::RecheckUnverified)
			log << "# Cache eviction was not established; zero counters cannot establish a clean recheck.\n";
	}
	if (pioneerScan) {
		log << "#\n";
		log << "# --- Pioneer E22 Diagnostic (Not a copy trigger) ---\n";
		log << "# Meaning:               Raw Pioneer firmware counter; common at low levels\n";
		log << "# Rating:                " << result.pioneerE22Rating
			<< " (" << E22Assessment(result) << ")\n";
		log << "# Total E22:             " << result.totalPioneerE22 << "\n";
		ScanQuality::PrintCounterSummary(log, "E22", e22Graph, "# ");
	}
	log << "#\n";
	log << "# --- CU Statistics ---\n";
	if (!result.cuMeasured) {
		if (result.pioneerCdCheckRun || result.pioneerCdCheckPartial) {
			// Vendor scan has no per-slice CU, but the Pioneer CD Check (0xE6)
			// cross-check measured real uncorrectable data over the same range.
			log << "# CU Measured:           via Pioneer CD Check (0xE6) cross-check\n";
			log << "# CDCheck C1 uncorr:     " << result.pioneerCdCheckC1Frames << " frames (worst window)\n";
			log << "# CDCheck C2 uncorr:     " << result.pioneerCdCheckC2Bytes << " bytes (worst window)\n";
			log << "# Uncorrectable verdict: "
				<< PioneerCdCheckStatus(result)
				<< "\n";
			log << "#                        (no per-slice CU data is available)\n";
		}
		else {
			// Pioneer vendor scan: CU is not measured and is omitted from per-sample
			// CSV data rather than serialized as a misleading zero.
			log << (pioneerScan
				? "# CU Measured:           NO - Pioneer vendor scan reports C1/E22 only\n"
				: "# CU Measured:           NO - selected LiteOn protocol has no CU counter\n");
			log << "#                        (no per-slice CU column is exported)\n";
		}
	}
	if (result.cuMeasured) {
		log << "# Primary Total CU:      " << result.totalCU << "\n";
		log << "# Primary CU peak:       " << ScanQuality::CounterPeakText(cuGraph) << "\n";
		if (result.c2RecheckAttempted &&
			(!result.c2RecheckSamples.empty() || result.c2RecheckTotalCU > 0))
			log << "# Verification "
				<< (result.c2RecheckCompleted ? "Total CU: " : "Partial CU: ")
				<< result.c2RecheckTotalCU << "\n";
	}
	if (result.cuMeasured && result.totalCU > 0) {
		log << "# CU Affected Tracks:    ";
		bool first = true;
		for (const auto& te : result.errorTracks) {
			if (te.cuCount == 0) continue;
			log << (first ? "" : ", ") << te.Label() << "(" << te.cuCount << ")";
			first = false;
		}
		if (first) log << "(none mapped)";
		log << "\n";
	}
	log << "#\n";
	if (result.c1Unverified) {
		log << "#\n";
		log << "# *** WARNING: Zero C1 errors across entire disc.        ***\n";
		log << "# *** Quality scan results may be unreliable - the drive ***\n";
		log << "# *** may not actually populate CIRC error statistics.   ***\n";
	}
	log << "#\n";

	// ── Per-sample CSV data ──────────────────────────────────
	// One row per time slice.  "Time" is formatted as M:SS for human
	// readability; "Second" is the zero-based sample index for plotting.
	log << "# ==============================\n";
	log << (pioneerScan ? "# Per-Sample Pioneer C1/E22 Counts\n" : result.cuMeasured ? "# Per-Sample C1/C2/CU Counts\n" : "# Per-Sample C1/C2 Counts (CU not measured)\n");
	log << "# ==============================\n";
	log << (pioneerScan ? "Time,Second,LBA,C1,PioneerE22,C1CoveredSectors,C1PerSecond,ElapsedMilliseconds,Region\n"
		: result.cuMeasured ? "Pass,Time,Second,LBA,C1,C2,CU,C1CoveredSectors,C1PerSecond,ElapsedMilliseconds,Region\n"
		: "Pass,Time,Second,LBA,C1,C2,C1CoveredSectors,C1PerSecond,ElapsedMilliseconds,Region\n");

	for (size_t i = 0; i < result.samples.size(); i++) {
		const auto& s = result.samples[i];
		const DWORD elapsedSeconds = s.lba / 75;
		int minutes = static_cast<int>(elapsedSeconds / 60);
		int seconds = static_cast<int>(elapsedSeconds % 60);

		if (!pioneerScan) log << "Primary,";
		log << minutes << ":" << std::setfill('0') << std::setw(2) << seconds
			<< std::setfill(' ')
			<< "," << elapsedSeconds
			<< "," << s.lba
			<< "," << s.c1;
		if (pioneerScan) {
			log << "," << s.pioneerE22;
		}
		else {
			log << "," << s.c2;
			if (result.cuMeasured) log << "," << s.cu;
		}
		log << ",";
		if (s.measuredSectors > 0) log << s.measuredSectors;
		log << ",";
		if (result.c1.RateAvailable() && s.measuredSectors > 0)
			log << std::fixed << std::setprecision(4) << s.c1 * 75.0 / s.measuredSectors;
		log << "," << s.elapsedMs << "," << (result.startup.Contains(s.lba)?"Startup":"Main") << "\n";
	}

	if (!pioneerScan) {
		for (size_t i = 0; i < result.c2RecheckSamples.size(); i++) {
			const auto& s = result.c2RecheckSamples[i];
			const DWORD elapsedSeconds = s.lba / 75;
			int minutes = static_cast<int>(elapsedSeconds / 60);
			int seconds = static_cast<int>(elapsedSeconds % 60);
			log << "Verification," << minutes << ":" << std::setfill('0')
				<< std::setw(2) << seconds << std::setfill(' ')
				<< "," << elapsedSeconds << "," << s.lba << "," << s.c1 << ","
				<< s.c2;
			if (result.cuMeasured) log << "," << s.cu;
			log << ",";
			if (s.measuredSectors > 0) log << s.measuredSectors;
			log << ",";
			if (s.measuredSectors > 0 && result.recheckC1.RateAvailable())
				log << s.c1 * 75.0 / s.measuredSectors;
			log << "," << s.elapsedMs << "," << (result.recheckStartup.Contains(s.lba)?"Startup":"Main") << "\n";
		}
	}

	log.flush();
	return log.good();
}
