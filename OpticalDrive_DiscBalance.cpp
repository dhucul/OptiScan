#define NOMINMAX
#include "OpticalDrive.h"
#include "HardwareSweep.h"
#include "DiagnosticAssessment.h"
#include "DiscBalanceAssessment.h"
#include "BalanceMeasurements.h"
#include "ConsoleColor.h"
#include "InterruptHandler.h"
#include "PioneerVendor.h"
#include <iostream>
#include <iomanip>
#include <vector>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <set>


// ============================================================================
// Disc Balance Check - Compares read timing and stability across speed settings
// ============================================================================

bool OpticalDrive::CheckDiscBalance(DiscInfo& disc, int& balanceScore, std::string* savedReport, Diagnostics::History* output, BalanceMode scanMode) {
    Diagnostics::History local;
    auto& history=output ? *output : local;
    history={};
    history.layout=Diagnostics::ScanDiscIdentity(disc);
	if (savedReport) savedReport->clear();
	balanceScore = 0;
    Diagnostics::BalanceMeasurements observations;
    ScopedBalanceReads reads(m_drive,&observations.probe);
    auto invalidateDisc=[&] {
        history={};
        disc={};
        return "Disc changed or removed. Refresh the disc before scanning again.\n";
    };
	DriveDoorLockGuard doorLock(m_drive);

	// Pioneer PureRead interpolates/re-reads to hide errors after retries, which
	// would mask the per-sector C2 variance this balance check relies on to detect
	// wobble. Force it Off for the whole sweep (restored on scope exit); no-ops on
	// non-Pioneer drives. Consistent with the Q-Check, C2, BLER and Disc-Rot scans.
	// NOTE: unlike those scans we deliberately do NOT force Performance speed mode
	// here — this check sweeps read speed on purpose, so the drive's speed must
	// stay under our control.
	PioneerVendor pioneerProbe(m_drive);
	const bool isPioneerDrive = pioneerProbe.IsPioneerDrive();
	PioneerPureReadOffGuard pioneerPureReadGuard(m_drive, isPioneerDrive);
	PioneerCdCheckSummary balanceCdCheck;
	bool balanceCdCheckAttempted = false;

	const auto audioRanges=Diagnostics::QualityAudioRanges(disc);
	if (audioRanges.empty()) {
		std::cout<<"No valid audio ranges. Scan incomplete.\n";
		return false;
	}
	DriveCapabilities cacheCapabilities;
    // Reject impossible cache geometry without seeking or changing speed.
    const bool metadata=!observations.probe.mediumChanged && m_drive.ReadDriveMetadata(cacheCapabilities);
    if (observations.probe.mediumChanged) {
        const std::string reason=std::string("INCOMPLETE - ")+invalidateDisc();
        std::cout<<reason;
        if (savedReport) *savedReport=reason;
        return false;
    }
    if (!metadata || !m_drive.IsOpen() || cacheCapabilities.bufferSizeKB<=0) {
        const std::string reason="INCOMPLETE - drive buffer size unavailable. Cannot prepare independent timing reads.\n";
        std::cout<<reason;
        if (savedReport) *savedReport=reason;
        return false;
    }
    const bool gentle=scanMode==BalanceMode::Gentle;
    const std::string modeName=gentle ? "Gentle" : "Full";
    const std::vector<int> requests=gentle ? std::vector<int>{4,8,16,24,32} : std::vector<int>{4,8,16,24,32,40};
    const int capacity=static_cast<int>(requests.size());
    std::vector<int> speeds;
    std::ostringstream speedLog;
    speedLog<<"Disc Balance mode: "<<modeName<<" | local cache preparation\n";
    auto logSpeed=[&](const char* phase,const Diagnostics::BalanceSpeedCheck& check,const std::string& note="") {
        const auto& e=check.evidence;
        const auto rate=Diagnostics::BalanceReadbackRange(e.minimumKB,e.maximumKB);
        const int actual=check.Actual();
        speedLog<<"  "<<std::left<<std::setw(17)<<phase<<std::right
                <<std::setw(7)<<(std::to_string(check.requested)+"x")
                <<std::setw(9)<<(actual ? "~"+std::to_string(actual)+"x" : "--")
                <<std::setw(13)<<rate<<std::setw(8)<<e.readbacks;
        if (!actual) speedLog<<"  "<<check.Description();
        else if (actual!=check.requested) speedLog<<"  adjusted";
        speedLog<<note<<"\n";
    };

	DWORD totalSectors = CalculateTotalAudioSectors(disc);
	if (totalSectors == 0) return false;

	// Use an identical audio grid at each speed, with extra weight near the outer edge.
	std::vector<DWORD> sampleLBAs;
	const DWORD maxLBA=audioRanges.back().second;
    sampleLBAs=Diagnostics::BalanceGrid(audioRanges,gentle ? 24 : 50);
    const auto stopped=[&] {return observations.probe.mediumChanged || g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey();};
    const int bufferKB=cacheCapabilities.bufferSizeKB;
	if (sampleLBAs.empty()) return false;

    const int requestedSamples=static_cast<int>(sampleLBAs.size());
    const int minValidSamples=(std::min)(requestedSamples,(std::max)(2,(requestedSamples+1)/2));
    const auto feasible=std::count_if(sampleLBAs.begin(),sampleLBAs.end(),[&](DWORD at) {
        return bool(Diagnostics::PlanBalanceCache(at,at,audioRanges,bufferKB));
    });
    if (feasible<minValidSamples) {
        speedLog<<"INCOMPLETE - only "<<feasible<<" of "<<requestedSamples
                <<" addresses have enough safe audio for cache preparation and positioning. No sweep performed.\n";
        std::cout<<speedLog.str();
        if (savedReport) *savedReport=speedLog.str();
        return false;
    }
    if (stopped()) return false;
    // The GUI owns restoration if a maximum-speed reset was deferred.
    std::optional<ScopedDriveSpeed> restoreSpeed;
    if (!m_drive.BalanceRestorePending()) restoreSpeed.emplace(m_drive);
    const int limitX=requests.back();
    // Use the first timing setting for the preliminary media reads too.
    // Keep the failed row if the drive only accepts the 8x fallback.
    std::vector<Diagnostics::BalanceSpeedCheck> startup;
    std::vector<Diagnostics::HardwareSweepPass> hwPasses;
    auto abortWithEvidence=[&](const std::string& reason) {
        std::ostringstream evidence;
        evidence<<"INCOMPLETE - "<<reason<<"\n";
        observations.IncompleteWarnings(evidence);
        if (observations.probe.mediumChanged || balanceCdCheck.mediumChanged)
            evidence<<invalidateDisc();
        if (balanceCdCheck.worstC2Bytes>0)
            evidence<<"Pioneer uncorrectable bytes observed: "<<balanceCdCheck.worstC2Bytes<<"\n";
        for (size_t i=0;i<hwPasses.size();++i) {
            const auto& pass=hwPasses[i];
            if (!pass.attempted) continue;
            const int timing=pass.timingReadbacks ? pass.timingReadbacks->ActualSpeed() : 0;
            Diagnostics::PrintHardwareSweepEvidence(evidence,pass,speeds[i],timing,
                isPioneerDrive ? "E22" : "C2");
            if (pass.cuMeasured && pass.cuTotal+pass.startup.cu>0)
                evidence<<"[WARN] Hardware CU observed: "<<pass.cuTotal+pass.startup.cu<<"\n";
        }
        std::cout<<"\n"<<evidence.str();
        if (savedReport) *savedReport=evidence.str()+speedLog.str()+observations.commands.str()+observations.details.str();
        return false;
    };
    auto interrupted=[&] {
        if (observations.probe.mediumChanged) return abortWithEvidence("Media change during Disc Balance.");
        return false;
    };
    auto stopForSpeed=[&](const char* phase,const Diagnostics::BalanceSpeedCheck& check) {
        logSpeed(phase,check," - stopped");
        m_drive.SpinDown();
        return abortWithEvidence(std::string(phase)+": "+check.Description()+". Scan stopped.");
    };
    speedLog<<"  Phase            Request    Drive         kB/s  Checks  Notes\n";
    for (int setting : {4,8}) {
        auto& check=startup.emplace_back(limitX);
        const bool ready=check.Begin(m_drive,setting,stopped);
        if (stopped() || !m_drive.IsOpen()) return interrupted();
        if (check.OverLimit()) return stopForSpeed("Startup",check);
        logSpeed("Startup",check);
        std::cout<<"  Startup: "<<check.Description()<<"\n";
        if (ready) break;
    }
    auto& initial=startup.back();
    if (!initial.Actual())
        return abortWithEvidence("No verified startup speed at 4x or 8x. No audio reads performed.");

    // A vendor session can change the drive setting. Reconfirm it before
    // any further audio reads, retaining the original readings for timing.
    auto stillVerified=[&] {
        if (stopped() || !m_drive.IsOpen()) return interrupted();
        initial.Capture(m_drive);
        if (stopped() || !m_drive.IsOpen()) return interrupted();
        if (initial.OverLimit()) return stopForSpeed("Startup recheck",initial);
        if (initial.Actual()>0) return true;
        logSpeed("Startup recheck",initial);
        return abortWithEvidence("Startup speed no longer verified after preliminary reads.");
    };
	bool hasPioneerHwC1 = m_drive.SupportsPioneerScan(audioRanges);
	bool hasLiteOnHwC1 = !stopped() && !hasPioneerHwC1 && !isPioneerDrive &&
		m_drive.SupportsLiteOnScan(audioRanges.front().first,audioRanges.front().second,&observations.probe);
    if (!m_drive.IsOpen()) {
        if (restoreSpeed) restoreSpeed->Dismiss();
        return abortWithEvidence("Drive closed after scan cleanup failed. Reopen it.");
    }
	bool hasHwC1 = hasPioneerHwC1 || hasLiteOnHwC1;
    if (!stillVerified()) return false;
    const auto mode=m_drive.CheckBalanceC2Support(audioRanges.front().first,&observations.probe)
        ? m_drive.ActiveC2Mode() : C2Mode::NotSupported;
    if (stopped()) return interrupted();
    if (observations.probe.mediumErrors || observations.probe.pointers || observations.probe.blocks>0)
        observations.suspects.insert(observations.probe.lba);
    const bool hasReadCdC2=mode!=C2Mode::NotSupported;
    if (!m_drive.IsOpen()) return false;
    if (!hasReadCdC2 && !hasHwC1)
        return abortWithEvidence("Disc balance check requires READ CD C2 or a supported Pioneer/LiteOn hardware quality-scan backend.");
	if (!hasReadCdC2) {
		std::cout << "  NOTE: READ CD C2 is unavailable; the timing sweep will use\n"
			<< "        audio-only reads and the hardware quality scan.\n";
	}

    auto measure=[&](DWORD at,Diagnostics::BalanceSpeedCheck& check,bool& pendingWarmup,
                     const Diagnostics::HardwareSpeedEvidence* expected=nullptr) {
        auto verified=[&] {
            return check.Actual()>0 && (!expected || Diagnostics::BalanceSpeedsMatch(check.evidence,*expected));
        };
        const auto plan=Diagnostics::PlanBalanceCache(at,at,audioRanges,bufferKB);
        if (!plan) {
            ++observations.unavailable;
            if (!stopped()) check.Capture(m_drive);
            return Diagnostics::BalancePoint{};
        }
        auto evict=[&](DWORD) {
            if (!plan.local) ++observations.alternativePreparations;
            return plan.Execute([&](DWORD start,DWORD count,BYTE* data){
                return m_drive.ReadSectorsAudioOnly(start,count,data);
            },stopped);
        };
        std::function<bool()> settle;
        if (pendingWarmup) {
            pendingWarmup=false;
            settle=[&] {
                for (int i=0;i<4;++i) {
                    if (stopped()) return false;
                    Diagnostics::BalanceClock::Wait(50);
                }
                if (stopped()) return false;
                check.Capture(m_drive);
                return !stopped() && verified();
            };
        }
        auto point=observations.Measure(m_drive,at,audioRanges,hasReadCdC2,evict,stopped,[]{},gentle,settle);
        if (!stopped() && verified()) check.Capture(m_drive);
        // An unverified end speed invalidates this timing, never the raw read evidence.
        if (!verified()) point.timed={};
        return point;
    };
    history.method=modeName+" local cache / "+Diagnostics::ReadMethod(mode)+" / "+
        (hasPioneerHwC1 ? "Pioneer" : hasLiteOnHwC1 ? m_drive.LiteOnScanMethodName() : "no vendor")+
        " / buffer KiB "+std::to_string(cacheCapabilities.bufferSizeKB);
    if (!stillVerified()) return false;
    Diagnostics::FingerprintResult fingerprint;
    observations.probe.audioPhase=BalanceProbeEvidence::Phase::Fingerprint;
    Diagnostics::Identify(history,m_drive,cacheCapabilities,audioRanges,stopped,&fingerprint);
    observations.probe.audioPhase=BalanceProbeEvidence::Phase::Sweep;
    for (const auto& fault:observations.probe.faults) observations.suspects.insert(fault.at);
    observations.SetIdentification(fingerprint);
    if (!stillVerified()) return false;
    const int totalTests=capacity*requestedSamples;
    int completed=0;
    std::cout<<"\n"<<modeName<<" sweep: "<<requestedSamples<<" addresses, up to "<<capacity
             <<" settings, "<<(gentle ? "2-3" : "3")<<" reads each.\n";
	std::cout << "  (Press ESC or Ctrl+C to cancel)\n\n";

	ProgressIndicator progress(40);
	progress.SetLabel("  Balance");
	progress.SetShowTransferRate(false);
	progress.Start();

    std::vector<bool> problematic(capacity,false);
    std::map<DWORD,Diagnostics::BalanceReadRepeats> pairedBaseline;
    int baseline=-1;
    std::cout<<"  Reading nearby audio beyond the reported "<<cacheCapabilities.bufferSizeKB
             <<" KiB buffer before each timing. Unconfirmed preparations are excluded.\n";
	// The balance error signal combines READ CD C2 pointer counts (when
	// available) with explicit penalties for unstable or failed reads. Keep the
	// raw C2 rate separate so synthetic timing penalties are never presented as
	// measured C2 data.
	std::vector<double> avgReadErrorSignalPerSpeed(capacity, 0.0);
	std::vector<double> avgReadCdC2PerSpeed(capacity, 0.0);
	std::vector<long long> readCdC2Totals(capacity, 0);
	std::vector<int> successfulC2Reads(capacity, 0), c2PositiveReads(capacity, 0);
	std::vector<int> failedReadAttempts(capacity, 0);
	std::vector<double> jitterCoeffVar(capacity, 0.0);
	std::vector<double> avgReadTimeMs(capacity, 0.0);
	std::vector<double> avgStabilityRatio(capacity, 0.0);
	std::vector<bool> stabilityMeasured(capacity, false);
	std::vector<int> validReadSamplesPerSpeed(capacity, 0);
	// Actual read speed (x) the drive ran at each requested step, from the MODE
	// SENSE readback. Many drives clamp low requests to a floor (e.g. 4x/8x
	// both run at 10x); capturing the real value lets the report say so. 0 =
	// not captured.
    std::vector<int> actualSpeedX(capacity, 0);
    std::vector<Diagnostics::HardwareSpeedEvidence> timingChecks(capacity);
    auto usable=[&](int i) {
        return actualSpeedX[i]>0 && validReadSamplesPerSpeed[i]>=minValidSamples && avgReadTimeMs[i]>0.001;
    };

    for (size_t row=0;row<requests.size();++row) {
        const int setting=requests[row];
        if (stopped()) {progress.Finish(false);return interrupted();}
        Diagnostics::BalanceSpeedCheck check(limitX);
        if (row<startup.size()) check=startup[row];
        else check.Begin(m_drive,setting,stopped);
        if (check.OverLimit()) {progress.Finish(false);return stopForSpeed("Timing",check);}
        const bool ready=check.Actual()>0;
        if (stopped()) {progress.Finish(false);return interrupted();}
        const int s=static_cast<int>(speeds.size());
        bool duplicate=false;
        for (int i=0;ready && i<s;++i) {
            if (usable(i) && !Diagnostics::BalanceSpeedsDistinct(timingChecks[i],check.evidence)) {
                duplicate=true;
                break;
            }
        }
        if (!ready || duplicate) {
            std::cout<<"\n  Timing: "<<check.Description()<<(duplicate ? " - duplicate, skipped" : " - excluded")<<"\n";
            progress.SetLabel("  Timing");
            logSpeed("Timing",check,duplicate ? " - duplicate, skipped" : " - excluded before sampling");
            history.speeds+=std::to_string(setting)+"/"+(duplicate ? "duplicate"+std::to_string(check.Actual()) : "0")+" ";
            if (duplicate) history.RecordSpeed("duplicate",setting,check.evidence);
            else speeds.push_back(setting);
            progress.Update(completed+=requestedSamples,totalTests);
            continue;
        }
        if (check.Actual()!=setting && row>=startup.size())
            std::cout<<"\n  Timing: "<<check.Description()<<"\n";
        speeds.push_back(setting);
        std::map<DWORD,Diagnostics::BalanceReadRepeats> paired;
		double totalReadErrorSignal = 0;
		int tested = 0;
		std::vector<double> readTimesMs;
		std::vector<DWORD> successfulReadLBAs;
		readTimesMs.reserve(sampleLBAs.size());
		successfulReadLBAs.reserve(sampleLBAs.size());
		double stabilitySum = 0.0;
		int stabilityCount = 0;

        // Startup already performed media probes and fingerprint reads at this speed.
        bool pendingWarmup=row>=startup.size();
		for (DWORD lba : sampleLBAs) {
			if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
				std::cout << "\n\n*** Balance check cancelled by user ***\n";
				m_drive.SpinDown();
				progress.Finish(false);
				return false;
			}

            const auto point=measure(lba,check,pendingWarmup);
            observations.Record(point,lba,audioRanges,speeds[s],"primary",history,true,hasReadCdC2);
            if (stopped()) {progress.Finish(false);return interrupted();}
            if (point.FullyTimed()) paired.emplace(lba,point.timed);
            if (check.OverLimit()) {progress.Finish(false);return stopForSpeed("Timing",check);}
            progress.SetLabel("  Timing "+check.LiveSpeed());
            progress.Update(++completed,totalTests);
            if ((point.Flags()&~Diagnostics::Sampled) || point.unverifiedBlocks || !point.FullyTimed()) problematic[s]=true;
            const auto& repeats=point.raw;
            readCdC2Totals[s]+=repeats.c2Total;
            successfulC2Reads[s]+=repeats.successfulReads;
            c2PositiveReads[s]+=repeats.c2PositiveReads;
            totalReadErrorSignal+=repeats.AverageC2();
			failedReadAttempts[s] += repeats.failedReads;
			totalReadErrorSignal += repeats.FailurePenalty();
			if (point.timed.successfulReads >= 2) {
				const double bestMs = point.timed.bestMs, worstMs = point.timed.worstMs;
				readTimesMs.push_back(bestMs);
				successfulReadLBAs.push_back(lba);
				validReadSamplesPerSpeed[s]++;
				// Use worst/best ratio as a per-sector wobble indicator
				if (bestMs > 0.001 && worstMs / bestMs > 3.0)
					totalReadErrorSignal += 50;  // Synthetic balance penalty, not C2
				// Track per-sector read stability: worst/best ratio.
				// Wobble causes the same sector to read at wildly different
				// times on successive attempts due to servo hunting.
				if (repeats.successfulReads >= 2 && bestMs > 0.001) {
					stabilitySum += worstMs / bestMs;
					stabilityCount++;
				}
			}
            ++tested;
            if (!check.Actual()) break;
        }
        if (tested<requestedSamples) progress.Update(completed+=requestedSamples-tested,totalTests);
        actualSpeedX[s]=check.Actual();
        logSpeed("Timing",check,check.Actual() ? "" : " - excluded during sampling");
        if (!check.Actual()) std::cout<<"\n  Excluded: "<<check.Description()<<"\n";
        timingChecks[s]=check.evidence;
        history.RecordSpeed("primary",setting,check.evidence);
        history.speeds+=std::to_string(speeds[s])+"/"+std::to_string(actualSpeedX[s])+" ";
		avgReadErrorSignalPerSpeed[s] = (tested > 0)
			? static_cast<double>(totalReadErrorSignal) / tested : 0.0;
		avgReadCdC2PerSpeed[s] = (successfulC2Reads[s] > 0)
			? static_cast<double>(readCdC2Totals[s]) / successfulC2Reads[s] : 0.0;

		// Coefficient of variation = stddev / mean (dimensionless, comparable across speeds)
		// Trimmed mean + CV: drop top/bottom 10% to resist OS/USB outliers
		if (readTimesMs.size() >= 5) {
			std::vector<double> sorted = readTimesMs;
			std::sort(sorted.begin(), sorted.end());
			size_t trimCount = sorted.size() / 10;  // 10% from each tail
			if (trimCount == 0) trimCount = 1;       // always trim at least 1

			double trimSum = 0.0;
			size_t trimN = 0;
			for (size_t i = trimCount; i < sorted.size() - trimCount; i++) {
				trimSum += sorted[i];
				trimN++;
			}

			// Sample variance requires at least two retained timings.
			if (trimN >= 2) {
				const double trimMean = trimSum / trimN;
				double trimVarSum = 0.0;
				for (size_t i = trimCount; i < sorted.size() - trimCount; i++) {
					const double diff = sorted[i] - trimMean;
					trimVarSum += diff * diff;
				}
				const double trimStddev = std::sqrt(trimVarSum / (trimN - 1));
				jitterCoeffVar[s] = (trimMean > 0.001) ? (trimStddev / trimMean) : 0.0;
				avgReadTimeMs[s] = trimMean;
			}
		}
		else if (readTimesMs.size() >= 2) {
			// Too few samples to trim — fall back to raw stats
			double sum = 0.0;
			for (double t : readTimesMs) sum += t;
			double mean = sum / readTimesMs.size();
			double varSum = 0.0;
			for (double t : readTimesMs) {
				double diff = t - mean;
				varSum += diff * diff;
			}
			double stddev = std::sqrt(varSum / (readTimesMs.size() - 1));
			jitterCoeffVar[s] = (mean > 0.001) ? (stddev / mean) : 0.0;
			avgReadTimeMs[s] = mean;
		}

		// CAV detrend: at high speeds, remove the inner-to-outer gradient
		// so that normal CAV positional variance doesn't inflate jitter.
		// Successful LBA/time pairs remain aligned even when intervening reads fail.
		if (actualSpeedX[s] >= 16 && readTimesMs.size() >= 10) {
			// Build paired (LBA, time) and sort by time to trim outliers
			struct Sample { double lba; double ms; };
			std::vector<Sample> samples(readTimesMs.size());
			for (size_t i = 0; i < readTimesMs.size(); i++) {
				samples[i] = { static_cast<double>(successfulReadLBAs[i]), readTimesMs[i] };
			}
			std::sort(samples.begin(), samples.end(),
				[](const Sample& a, const Sample& b) { return a.ms < b.ms; });

			size_t trimN = samples.size() / 10;
			if (trimN == 0) trimN = 1;
			size_t lo = trimN, hi = samples.size() - trimN;

			// Linear regression on trimmed data, using LBA as X
			double sumX = 0, sumY = 0, sumXY = 0, sumX2 = 0;
			size_t n = hi - lo;
			for (size_t i = lo; i < hi; i++) {
				sumX += samples[i].lba;  sumY += samples[i].ms;
				sumXY += samples[i].lba * samples[i].ms;
				sumX2 += samples[i].lba * samples[i].lba;
			}
			double denom = n * sumX2 - sumX * sumX;
			if (n >= 5 && std::abs(denom) > 1e-12) {
				double slope = (n * sumXY - sumX * sumY) / denom;
				double intercept = (sumY - slope * sumX) / n;

				// Only detrend if slope is negative (outer = faster, i.e. CAV)
				if (slope < 0.0) {
					double mean = sumY / n;
					double residSqSum = 0.0;
					for (size_t i = lo; i < hi; i++) {
						double residual = samples[i].ms
							- (intercept + slope * samples[i].lba);
						residSqSum += residual * residual;
					}
					double residStddev = std::sqrt(residSqSum / (n - 1));
					double detrendedCV = (mean > 0.001)
						? (residStddev / mean) : 0.0;
					jitterCoeffVar[s] = std::min(jitterCoeffVar[s], detrendedCV);
				}
			}
		}

		// Average per-sector worst/best ratio: 1.0 = perfectly stable,
		// >2.0 = the same sector takes 2× longer on a bad read than a good one.
		if (stabilityCount > 0) {
			avgStabilityRatio[s] = stabilitySum / stabilityCount;
			stabilityMeasured[s] = true;
		}
        if (usable(s) && (baseline<0 || timingChecks[s].sumKB*timingChecks[baseline].readbacks < timingChecks[baseline].sumKB*timingChecks[s].readbacks)) {
            baseline=s;
            pairedBaseline=std::move(paired);
        }
	}

	// A relative score is meaningless without enough successful timing reads.
	// Require at least half the requested sectors (minimum two where possible)
    // at two distinct, verified speeds. Use the lowest usable speed even
    // on drives whose minimum is above the preferred 16x range.
    const int NUM_SPEEDS=static_cast<int>(speeds.size());
    auto incomplete=[&]() {
        std::ostringstream limited;
        limited<<"\nINCOMPLETE - balance score unavailable. Two distinct stable readbacks with sufficient "
            "cache-prepared timings are required.\n";
        observations.IncompleteWarnings(limited);
        observations.Summary(limited,true);
        std::cout<<limited.str();
        if (savedReport) *savedReport=limited.str()+speedLog.str()+observations.commands.str()+observations.details.str();
        return false;
    };
    if (stopped()) return interrupted();
    std::vector<int> qualified;
    for (int i=0;i<NUM_SPEEDS;++i) {
        if (!usable(i)) continue;
        const bool same=std::any_of(qualified.begin(),qualified.end(),[&](int prior) {
            return !Diagnostics::BalanceSpeedsDistinct(timingChecks[i],timingChecks[prior]);
        });
        if (!same) qualified.push_back(i);
    }
    if (baseline<0 || qualified.size()<2) {
        progress.Finish(false);
        return incomplete();
    }
    progress.Finish(true);
    // Keep the original timing telemetry intact. Each accepted phase must
    // fit the combined spread at this request, including earlier phases.
    auto matchedRanges=timingChecks;
    const bool higherBaseline=timingChecks[baseline].maximumKB>Diagnostics::BalanceSpeedLimitKB(16);
    if (higherBaseline) {
        const std::string note="Limited low-speed coverage: no qualified setting at or below 16x. Baseline ~"+
            std::to_string(actualSpeedX[baseline])+"x.\n";
        std::cout<<note;
        speedLog<<note;
    }

    // Retest the slowest usable setting with the original unrounded readings.
    std::vector<double> ratios;
    Diagnostics::BalanceSpeedCheck retest(limitX);
    const size_t n=(std::min)(size_t{10},sampleLBAs.size());
    const bool retestReady=retest.Begin(m_drive,speeds[baseline],stopped) &&
        Diagnostics::BalanceSpeedsMatch(retest.evidence,timingChecks[baseline]);
    if (retest.OverLimit()) return stopForSpeed("Retest",retest);
    if (retestReady) std::cout<<"\r  Retest "<<retest.LiveSpeed()<<std::flush;
    bool retestWarmup=true;
    if (retestReady) for (size_t i=0;i<n;++i) {
        const DWORD at=sampleLBAs[n==1 ? 0 : i*(sampleLBAs.size()-1)/(n-1)];
        if (stopped()) {std::cout<<"\n";return interrupted();}
        auto point=measure(at,retest,retestWarmup,&timingChecks[baseline]);
        observations.Record(point,at,audioRanges,speeds[baseline],"retest",history,false,hasReadCdC2,true);
        if (stopped()) {std::cout<<"\n";return interrupted();}
        if (retest.OverLimit()) return stopForSpeed("Retest",retest);
        if (!Diagnostics::BalanceSpeedsMatch(retest.evidence,timingChecks[baseline])) break;
        std::cout<<"\r  Retest "<<retest.LiveSpeed()<<"  "<<i+1<<"/"<<n<<"   "<<std::flush;
        const auto prior=pairedBaseline.find(at);
        if (point.FullyTimed() && prior!=pairedBaseline.end() && prior->second.bestMs>0.001 &&
            point.timed.successfulReads==prior->second.successfulReads)
            ratios.push_back(point.timed.bestMs/prior->second.bestMs);
    }
    if (retestReady) std::cout<<"\n";
    if (stopped()) return interrupted();
    const auto drift=Diagnostics::Drift(ratios,timingChecks[baseline],retest.evidence);
    Diagnostics::IncludeBalanceSpeed(matchedRanges[baseline],retest.evidence);
    std::string retestIssue;
    if (!drift) {
        if (!retest.Actual()) retestIssue=retest.Description();
        else if (!Diagnostics::BalanceSpeedsMatch(retest.evidence,timingChecks[baseline]))
            retestIssue="speed outside the baseline tolerance of 5%";
        else retestIssue=std::to_string(ratios.size())+" matched address pairs, "+
            std::to_string(Diagnostics::kMinBalanceRetestPairs)+" required";
        std::cout<<"  Retest excluded - "<<retestIssue<<"\n";
    }
    logSpeed("Retest",retest,drift ? "" : " - excluded");
    history.RecordSpeed("retest",speeds[baseline],retest.evidence);
    history.speeds+="retest "+std::to_string(speeds[baseline])+"/"+std::to_string(retest.Actual())+" ";

    // Reuse distinct settings that held their speed during the primary sweep.
    std::sort(qualified.begin(),qualified.end(),[&](int a,int b){return timingChecks[a].sumKB*timingChecks[b].readbacks <
        timingChecks[b].sumKB*timingChecks[a].readbacks;});
    auto follow=qualified;
    if (follow.size()>3) follow={follow.front(),follow[(follow.size()-1)/2],follow.back()};
    const auto extra=observations.Extras(audioRanges);
    std::vector<Diagnostics::HardwareSpeedEvidence> distinct;
    bool allReported=true;
    ProgressIndicator confirmation(40);
    confirmation.SetLabel("  Confirmation");
    confirmation.SetShowTransferRate(false);
    const int extraTests=static_cast<int>(extra.size()*follow.size());
    int extraDone=0;
    std::cout<<"Confirming "<<extra.size()<<" sampled addresses at "<<follow.size()<<" settings.\n";
    confirmation.Start();
    for (int row:follow) {
        const int setting=speeds[row],expected=actualSpeedX[row];
        if (stopped()) return interrupted();
        Diagnostics::BalanceSpeedCheck check(limitX);
        auto matches=[&]() {return Diagnostics::BalanceSpeedsMatch(check.evidence,matchedRanges[row]);};
        const bool ready=check.Begin(m_drive,setting,stopped) && matches();
        if (check.OverLimit()) {confirmation.Finish(false);return stopForSpeed("Confirmation",check);}
        confirmation.SetLabel("  Confirm");
        if (!ready) std::cout<<"\n  Confirmation: "<<check.Description()<<" - excluded\n";
        const int end=extraDone+static_cast<int>(extra.size());
        bool pendingWarmup=true;
        if (ready) for (DWORD at:extra) {
            const auto point=measure(at,check,pendingWarmup,&matchedRanges[row]);
            observations.Record(point,at,audioRanges,setting,"confirm",history,false,hasReadCdC2);
            if (stopped()) return interrupted();
            if (check.OverLimit()) {confirmation.Finish(false);return stopForSpeed("Confirmation",check);}
            confirmation.SetLabel("  Confirm "+check.LiveSpeed());
            confirmation.Update(++extraDone,extraTests);
            if (!matches()) break;
        }
        if (stopped()) return interrupted();
        const bool matched=ready && matches() && end==extraDone && std::none_of(distinct.begin(),distinct.end(),
            [&](const auto& prior){return !Diagnostics::BalanceSpeedsDistinct(prior,check.evidence);});
        if (matched) {
            distinct.push_back(check.evidence);
            Diagnostics::IncludeBalanceSpeed(matchedRanges[row],check.evidence);
        }
        else {
            allReported=false;
            if (ready) std::cout<<"\n  Confirmation: "<<check.Description()<<" - excluded\n";
        }
        if (extraDone<end) confirmation.Update(extraDone=end,extraTests);
        logSpeed("Confirmation",check,matched ? "" : " - excluded, expected ~"+std::to_string(expected)+"x");
        history.RecordSpeed("confirm",setting,check.evidence);
        history.speeds+=std::to_string(setting)+"/"+std::to_string(check.Actual())+" ";
    }
    confirmation.Finish(true);
    observations.FinishConfirmation(history,allReported && distinct.size()>=2 &&
        !observations.PreparationLimited());

	// ── Hardware C1 sweep (Pioneer or LiteOn/MediaTek) ──────────────────
	// If the drive supports a hardware quality scan, collect per-speed C1
	// error rates from the hardware ECC decoder. Pioneer supplies diagnostic
	// E22 here; LiteOn supplies C2. Normalize counts only from interval
	// lengths explicitly returned by the backend; poll count is not duration.
    hwPasses.resize(NUM_SPEEDS);
	std::vector<double> hwC1PerSpeed(NUM_SPEEDS, 0.0);
	std::vector<double> hwSecondStagePerSpeed(NUM_SPEEDS, 0.0);
	std::vector<int> hwSamplesPerSpeed(NUM_SPEEDS, 0);
	bool hwSweepFailed = false;
    bool hardwareMismatch=false, repeatedHardware=false;
	const char* hwSecondStageLabel = hasPioneerHwC1 ? "E22" : "C2";

	if (hasHwC1) {
		const auto window = Diagnostics::HardwareSweepRange(audioRanges,maxLBA*3/4,bufferKB);
		if (!window) {
			hwSweepFailed = true;
			for (auto& pass : hwPasses) pass.limitation = "no aligned scan window with room for cache preparation";
			std::cout << "Hardware sweep unavailable: need 25 seconds of aligned contiguous audio plus safe cache space.\n";
		}
		else {
            const DWORD scanFirst=window->first-Diagnostics::kQualityStartupSectors;
			std::cout << "\nRunning hardware C1/" << hwSecondStageLabel << " sweep over LBAs "
				<< window->first << "-" << window->second << ".\n"
				<< "Aligned 10-second startup: LBAs " << scanFirst << "-" << window->first-1 << ".\n"
                << "The scan continues into the target without restarting; all startup counts are retained.\n";
			const auto& cancelled = stopped;
			for (int step=0; step<NUM_SPEEDS; ++step) {
				if (cancelled()) return interrupted();
                Diagnostics::BalanceSpeedCheck check(limitX);
                if (!check.Begin(m_drive,speeds[step],cancelled)) {
                    if (cancelled()) return interrupted();
                    if (check.OverLimit()) return stopForSpeed("Hardware",check);
                    logSpeed("Hardware",check," - excluded before scan");
                    hwPasses[step].limitation=check.Description();
                    hwSweepFailed=true;
                    continue;
                }
                auto repeatsHardwareSpeed=[&](const Diagnostics::HardwareSpeedEvidence& speed) {
                    for (int i=0;i<step;++i) {
                        const auto& earlier=hwPasses[i];
                        if (usable(i) && earlier.ComparableAt(actualSpeedX[i]) &&
                            !Diagnostics::BalanceSpeedsDistinct(earlier.speed,speed)) return true;
                    }
                    return false;
                };
                if (repeatsHardwareSpeed(check.evidence)) {
                    logSpeed("Hardware",check," - duplicate, skipped");
                    hwPasses[step].limitation="hardware setting duplicates an earlier measured speed";
                    hardwareMismatch=true;
                    continue;
                }
				auto pass = Diagnostics::MeasureHardwareSweep(window->first,window->second,
					[&] {
                        observations.probe.audioPhase=BalanceProbeEvidence::Phase::Eviction;
                        const bool cleared=Diagnostics::PrepareBalanceCache(scanFirst,window->second,audioRanges,
                            cacheCapabilities.bufferSizeKB,
                            [&](DWORD start,DWORD count,BYTE* data) { return m_drive.ReadSectorsAudioOnly(start,count,data); },
                            cancelled);
                        observations.probe.audioPhase=BalanceProbeEvidence::Phase::Sweep;
                        return cleared;
					},
					[&](DWORD first,DWORD last) {
						return hasPioneerHwC1 ? m_drive.PioneerScanStart(first,last) : m_drive.LiteOnScanStart(first,last,/*callerOwnsStop=*/true);
					},
					[&](Diagnostics::HardwareSweepSample& sample) {
						auto poll = [&] {
							return hasPioneerHwC1
								? m_drive.PioneerScanPoll(sample.c1,sample.secondStage,sample.cu,sample.lba,sample.done,&sample.valid,&sample.sectors)
								: m_drive.LiteOnScanPoll(sample.c1,sample.secondStage,sample.cu,sample.lba,sample.done,&sample.sectors,&sample.valid);
						};
	                    sample.valid=false;
                    bool ok=poll();
                    sample.resetFailed=!ok && hasLiteOnHwC1 && sample.valid;
						if (!ok && hasPioneerHwC1 && !cancelled()) {
							std::this_thread::sleep_for(std::chrono::milliseconds(200));
							if (cancelled()) return false;
							sample={}; ok=poll();
						}
						return ok;
					},
					[&] { return hasPioneerHwC1 ? m_drive.PioneerScanStop() : m_drive.LiteOnScanStop(); },
					[&](WORD& read) {
                        const bool ok=check.Capture(m_drive);
                        read=check.latestKB;
                        return ok;
                    },
					cancelled,
					[] { return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now().time_since_epoch()).count()); },
                    [&](const Diagnostics::HardwareSweepPass& live) {
                        std::cout << "\r  Hardware " << check.LiveSpeed() << " | throughput " << Diagnostics::ScanSpeedText(live.throughput.CurrentX())
                            << " | startup " << live.startup.samples << "/10 | target " << live.intervals.size() << "/15   " << std::flush;
                    },Diagnostics::kQualityStartupSectors,hasLiteOnHwC1 && m_drive.LiteOnScanMeasuresCu(),limitX,hasPioneerHwC1);
                std::cout << "\n";
                if (pass.complete && !check.Actual()) {
                    pass.c1=ScanQuality::SummarizeC1(pass.intervals,false);
                    pass.limitation="speed unavailable or changed after scan start";
                }
                pass.timingReadbacks=matchedRanges[step];
                pass.allReadbacks=check.evidence;
                history.RecordSpeed("hardware",speeds[step],check.evidence);
                if (actualSpeedX[step] && pass.ActualSpeed() && !Diagnostics::IncludeBalanceSpeed(matchedRanges[step],check.evidence))
                    hardwareMismatch=true;
                // A drive can settle at an earlier speed after entering vendor mode.
                // Keep the measured counters and absolute warnings, but exclude
                // this pass from relative scoring and compatible history.
                if (usable(step) && pass.Qualified() && pass.MatchesTiming(actualSpeedX[step]) &&
                    repeatsHardwareSpeed(pass.speed)) {
                    pass.repeatedSpeed=true;
                    repeatedHardware=true;
                }
                hwPasses[step] = std::move(pass);
				const auto& observed = hwPasses[step];
                if (observed.cleanupFailed) {
                    if (restoreSpeed) restoreSpeed->Dismiss();
                    m_drive.CloseAfterScanFailure();
                    return abortWithEvidence("Hardware scan cleanup failed. Drive closed. Reopen it.");
                }
				if (observed.cancelled || cancelled()) return interrupted();
                if (check.OverLimit()) return stopForSpeed("Hardware",check);
                logSpeed("Hardware",check,check.Actual() ? "" : " - speed unverified");
				if (observed.Qualified()) {
					hwC1PerSpeed[step]=observed.c1.average;
					hwSecondStagePerSpeed[step]=observed.secondStageTotal/observed.c1.MeasuredSeconds();
					hwSamplesPerSpeed[step]=static_cast<int>(observed.intervals.size());
				}
				if (!observed.complete) {
					hwSweepFailed=true;
					std::cout << "Hardware pass incomplete at requested " << speeds[step] << "x: " << observed.limitation << "\n";
					// A gap does not invalidate other independent speed settings.
					// Stop the sweep after a failed command or session.
					if (!observed.acquisitionFinished) break;
				}
			}
		}
	}

	// Pioneer E22 is diagnostic-only. Add the utility's quick radial CD Check so
	// Disc Balance reports genuine uncorrectable bytes with the same lifecycle
	// and unmeasured-vs-clean rules as Q-Check, BLER, C2, and Disc Rot. This is a
	// data-loss cross-check only; it does not alter the mechanical balance score.
	if (isPioneerDrive) {
		balanceCdCheckAttempted = true;
        Diagnostics::BalanceSpeedCheck cdSpeed(limitX);
        const auto baselineMatches=[&] {
            return cdSpeed.Actual()>0 &&
                Diagnostics::BalanceSpeedsMatch(cdSpeed.evidence,matchedRanges[baseline]);
        };
        if (cdSpeed.Begin(m_drive,speeds[baseline],stopped) && baselineMatches()) {
            RunPioneerCdCheckMeasurement(disc, PioneerCdCheckScanMode::Quick,
                balanceCdCheck, "  CD Check", [&] {
                    if (stopped()) return false;
                    cdSpeed.Capture(m_drive);
                    return !stopped() && baselineMatches();
                });
        } else balanceCdCheck.failureReason="could not match the verified baseline speed";
        if (balanceCdCheck.cleanupFailed) {
            logSpeed("CD Check",cdSpeed," - cleanup failed");
            if (restoreSpeed) restoreSpeed->Dismiss();
            m_drive.CloseAfterScanFailure();
            return abortWithEvidence("Pioneer CD Check cleanup failed. Drive closed. Reopen it. "+
                balanceCdCheck.failureReason);
        }
        if (balanceCdCheck.mediumChanged || observations.probe.mediumChanged)
            return abortWithEvidence("Media change during Pioneer CD Check. "+balanceCdCheck.failureReason);
        if (cdSpeed.OverLimit()) return stopForSpeed("CD Check",cdSpeed);
        logSpeed("CD Check",cdSpeed,baselineMatches() ? "" : " - baseline speed mismatch");
        if (!baselineMatches()) hardwareMismatch=true;
        else history.RecordSpeed("radial",speeds[baseline],cdSpeed.evidence);
		if (balanceCdCheck.cancelled ||
			InterruptHandler::Instance().IsInterrupted()) {
			m_drive.SpinDown();
			std::cout << "\n*** Balance check cancelled during CD Check cross-check ***\n";
			return false;
		}
	}

	m_drive.SpinDown();
    if (stopped()) return interrupted();

	// ── Scoring: combine error signal, jitter, and scaling ──────────────

	std::vector<Diagnostics::BalanceSpeedSample> measurements;
	for (int s=0; s<NUM_SPEEDS; ++s) {
		measurements.push_back({speeds[s], actualSpeedX[s], validReadSamplesPerSpeed[s],
			avgReadTimeMs[s], jitterCoeffVar[s], avgStabilityRatio[s], stabilityMeasured[s],
			avgReadErrorSignalPerSpeed[s], hwC1PerSpeed[s], hwSecondStagePerSpeed[s], hwSamplesPerSpeed[s],
			hwPasses[s].ActualSpeed(),hwPasses[s].Qualified(),hwPasses[s].ComparableAt(actualSpeedX[s]),timingChecks[s],
            hwPasses[s].allReadbacks ? hwPasses[s].allReadbacks->maximumKB : hwPasses[s].speed.maximumKB});
	}
    Diagnostics::BalanceReadEvidence readEvidence;
    readEvidence.hardwareCuTotal=observations.probe.liteOnCu;
    readEvidence.startupC2Total=observations.probe.liteOnC2;
    readEvidence.failedReads = observations.probe.mediumErrors + static_cast<int>(observations.probe.faults.size())
        + std::accumulate(failedReadAttempts.begin(),failedReadAttempts.end(),observations.extraFailures);
    if (hasReadCdC2)
        readEvidence.readCdC2Total = std::accumulate(readCdC2Totals.begin(),readCdC2Totals.end(),observations.extraC2);
    for (const auto& pass:hwPasses)
        Diagnostics::AccumulateBalanceHardwareEvidence(readEvidence,pass,hasLiteOnHwC1);
    if (balanceCdCheck.validSamples>0)
        readEvidence.pioneerUncorrectableBytes=balanceCdCheck.worstC2Bytes;
	auto assessment = Diagnostics::AssessBalance(measurements, requestedSamples,
		minValidSamples, hasHwC1, hasPioneerHwC1,readEvidence);
    if (!assessment.available) return incomplete();
    if (mode==C2Mode::ErrorPointers) history.method+=" / raw MMC pointer evidence v2";
    if (observations.fallbackReads) history.method+=" / ErrorBlock retries";
    if (observations.counterConflicts || observations.blockOnlyReads) history.method+=" / conflicting counters";
    history.method+=assessment.usingHwEcc ? " / hardware scoring" : " / read scoring";
    history.balancePlan+=assessment.PrimaryErrorPlan(hasReadCdC2);
    if (assessment.usingHwEcc) {
        history.speeds+=" hardware";
        for (const auto& pass:hwPasses)
            history.speeds+=" "+std::to_string(pass.Qualified() ? pass.ActualSpeed() : 0);
    }
    const bool drifted=Diagnostics::ExcessiveDrift(drift);
    const bool timingLimited=drifted || fingerprint.ReadProblem() || observations.TransportLimited() ||
        higherBaseline || assessment.partial || observations.PreparationLimited() ||
        !observations.confirmedSpeeds || !drift || !observations.comparisons;
    const bool radialFault=balanceCdCheckAttempted && (!balanceCdCheck.commandFault.empty() ||
        (!balanceCdCheck.reliable && !balanceCdCheck.NativeUnavailable()));
    const bool hardwareLimited=radialFault || observations.probe.HardwareWarning() || hwSweepFailed || hardwareMismatch || repeatedHardware || (isPioneerDrive && !hasPioneerHwC1) ||
        (hasHwC1 && std::any_of(hwPasses.begin(),hwPasses.end(),[](const auto& pass){return !pass.Qualified();}));
    const bool limited=timingLimited || hardwareLimited;
    int stable=0;
    bool suggestedStable=false;
    for (int s=0;s<NUM_SPEEDS;++s) if (assessment.StableRow(s,problematic[s]))
    {
        stable=std::max(stable,actualSpeedX[s]);
        if (assessment.suggestedRow==s) suggestedStable=true;
    }
    if (limited || observations.anyDifference || observations.extraProblems || !suggestedStable) {
        if (assessment.recommendationAvailable)
            assessment.recommendationLimitation=fingerprint.ReadProblem() ? "fingerprint read failure or audio difference" :
                observations.probe.ReadWarning() ? "preliminary C2 evidence needs confirmation" :
                observations.TransportLimited() ? "read retries or conflicting C2 evidence" :
                repeatedHardware ? "hardware speed is not distinct from an earlier pass" :
                hardwareMismatch ? "hardware and timing speeds differ" :
                radialFault ? "Pioneer CD Check requires independent verification" :
                hardwareLimited ? "hardware coverage or counter confidence limited" :
                higherBaseline ? "no verified baseline at or below 16x" :
                assessment.partial ? "timing speed or coverage unverified" :
                observations.anyDifference ? "audio bytes differed" :
                !observations.confirmedSpeeds ? "distinct confirmation speeds unavailable" :
                observations.PreparationLimited() ? "read preparation incomplete" :
                observations.extraProblems ? "additional reads showed instability or incomplete coverage" :
                !drift ? "matched timing retest unavailable" :
                !suggestedStable ? "suggested setting was unstable" : "large timing change on retest";
        assessment.WithholdRecommendation();
    }
    history.score=assessment.score;
    history.comparable=!limited;
	balanceScore = assessment.score;
	const int balanceScoreFull = assessment.fullScore;
	const int errorScore = assessment.errorScore, errorScoreFull = assessment.fullErrorScore;
	const int jitterScore = assessment.jitterScore, stabilityScore = assessment.stabilityScore;
	const int scalingScore = assessment.scalingScore, safeSpeed = assessment.suggestedSpeed;
	const bool stabilityAvailable = assessment.stabilityAvailable, usingHwEcc = assessment.usingHwEcc;
	const auto& speedFellBack = assessment.speedFellBack;
	const auto& eccFellBack = assessment.eccFellBack;

	// ── Report ──────────────────────────────────────────────────────────

	std::ostringstream report;
	report << "\nDisc layout: " << Diagnostics::ScanDiscIdentity(disc) << "\n";
    const int primaryAttempts=std::accumulate(successfulC2Reads.begin(),successfulC2Reads.end(),0)
        +std::accumulate(failedReadAttempts.begin(),failedReadAttempts.end(),0);
    report<<"  Primary sweep: "<<requestedSamples<<" planned addresses per setting, "
          <<primaryAttempts<<" total read attempts.\n";
    if (hasHwC1) report << "Sample grid: 75 sectors, origin LBA " << audioRanges.front().first << "; ten seconds of startup audio before each target.\n";
	if (hasHwC1) report << "Hardware scan method: " << (hasPioneerHwC1 ? "Pioneer (0x3B/0x3C)" : m_drive.LiteOnScanMethodName()) << "\n";

    // Lead the file with the result and leave it visible after the on-screen tables.
    std::ostringstream summary;
    const auto coverage=Diagnostics::ScoreCoverage(assessment,measurements,hasHwC1,hasReadCdC2);
    const bool showWider=assessment.haveFullScore && coverage.WiderVerified();
    auto listSpeeds=[&](const std::set<int>& values) {
        for (int speed:values) summary<<(speed==*values.begin() ? "" : ", ")<<speed<<"x";
    };
    summary<<"  Drive speeds compared: ";
    listSpeeds(coverage.timing);
    summary<<"  |  "<<modeName<<"\n";
    if (coverage.timing.size()<qualified.size()) {
        summary<<"  Distinct timing ranges (kB/s, rounded labels overlap):";
        for (int row:qualified)
            summary<<" "<<Diagnostics::BalanceReadbackRange(timingChecks[row].minimumKB,timingChecks[row].maximumKB);
        summary<<"\n";
    }
    if (!coverage.missingHardware.empty()) {
        summary<<"  Hardware error coverage incomplete at timing speeds: ";
        listSpeeds(coverage.missingHardware);
        summary<<"\n";
    }
    const char* primarySource=usingHwEcc ? "hardware" : hasReadCdC2 ? "READ CD" : "timing and read failures";
    if (showWider) {
        summary<<"  Both scores use the same timing measurements. ";
        if (assessment.widerLimitedByPrimary)
            summary<<"The wider "<<(assessment.fullUsingHwEcc ? "hardware" : "READ CD")
                   <<" error sub-score is capped by the primary "<<primarySource<<" result.\n";
        else if (assessment.usingHwEcc==assessment.fullUsingHwEcc)
            summary<<"Only the error range changes.\n";
        else summary<<"The wider range uses "<<(assessment.fullUsingHwEcc ? "hardware" : "READ CD")<<" errors.\n";
    }
    if (radialFault)
        summary<<"  [WARN] Pioneer CD Check: "<<(balanceCdCheck.commandFault.empty() ?
            balanceCdCheck.failureReason : balanceCdCheck.commandFault)<<". Verify independently.\n";
    if (assessment.jitterScore==0)
        summary<<"  [WARN] Severe read-time variation between addresses limits speed advice.\n";
    if (assessment.partial) summary<<"  PARTIAL SPEED COVERAGE - unverified or insufficient timing rows are excluded.\n";
    report<<"\n"<<std::string(60,'=')<<"\n";
    observations.Summary(report,limited);
    summary<<"  Timing confidence: "<<(timingLimited?"LIMITED":"HIGH")
          <<" | Hardware confidence: "<<(hardwareLimited?"LIMITED":hasHwC1?"HIGH":"NOT MEASURED")<<"\n";
    const auto repeated=std::count_if(history.sites.begin(),history.sites.end(),
        [](const auto& item){return (item.second&Diagnostics::Persistent)!=0;});
    report<<"  Primary faults repeated in confirmation: "
          <<(observations.confirmedSpeeds ? std::to_string(repeated)+" addresses" : "unconfirmed")<<"\n";
    report<<"  Highest stable primary readback: "<<(stable ? std::to_string(stable)+"x" : "unconfirmed")
          <<"\n  Additional confirmation: "<<extra.size()<<" addresses | "<<distinct.size()<<" distinct readbacks"
          <<" | "<<observations.extraFailures<<" failed attempts including baseline retest\n";
    if (observations.confirmedSpeeds && repeated)
        report<<"  Repeated at a matched setting: "<<observations.repeatedAtSetting.size()
              <<" | repeated only across settings: "<<repeated-observations.repeatedAtSetting.size()<<"\n";
    observations.ReadWarnings(summary);
    observations.FollowUpSummary(summary);
    if (observations.anyDifference) summary<<"  Audio bytes differed. Use secure extraction and independent verification.\n";
    else summary << "  Audio extraction: " << Diagnostics::BalanceExtractionGuidance(assessment) << "\n";
    Diagnostics::PrintBalanceRipRecommendation(summary,assessment);
    report << "\n  Scores describe sampled read performance at the measured speeds.\n"
        << "  They do not establish physical wobble or verify extraction accuracy.\n\n";
    if (hasHwC1)
        report << "  Each hardware pass requests the same 15-second target. Gaps exclude a pass from scoring.\n"
            << "  Startup counts are separate. Errors elsewhere on the disc can be missed.\n\n";
	if (balanceCdCheckAttempted) {
		report << "--- Pioneer CD Check Data-Loss Cross-Check ---\n";
		if (balanceCdCheck.reliable) {
			report << "  Coverage: Quick radial sampling (0.05 mm), "
				<< balanceCdCheck.validSamples << " / "
				<< balanceCdCheck.plannedSamples << " samples\n";
			report << "  Worst C1 uncorrectable: "
				<< balanceCdCheck.worstC1Frames << " frames\n";
			report << "  Worst C2 uncorrectable: "
				<< balanceCdCheck.worstC2Bytes << " bytes";
			if (balanceCdCheck.worstC2Bytes == 0)
				report << "  (none in sampled windows)\n";
			else
				report << "  ** DATA LOSS DETECTED **\n";
			report << "  This sampled result is reported separately and does not change\n"
				<< "  the mechanical Balance Score; uncorrectable data overrides extraction advice.\n\n";
		}
		else {
            if (readEvidence.pioneerUncorrectableBytes>0)
                report << "  DATA LOSS OBSERVED: " << readEvidence.pioneerUncorrectableBytes << " uncorrectable bytes in a valid partial sample.\n";
			report << "  Full cross-check status: UNMEASURED ("
				<< (balanceCdCheck.failureReason.empty()
					? "no complete valid measurement" : balanceCdCheck.failureReason)
				<< ")\n"
				<< "  A missing measurement is not reported as a clean zero.\n\n";
		}
	}
	auto PrintReadSignalReport = [&]() {
        report << "--- READ CD observations (all successful repeats) ---\n"
            << "  Request  Readback   C2 total  Positive/successful  C2/read  Failed  Balance signal\n";
        for (int s=0;s<NUM_SPEEDS;++s) {
            report << std::right << std::setw(8) << (std::to_string(speeds[s])+"x")
                << std::setw(10) << (actualSpeedX[s]>0 ? "~"+std::to_string(actualSpeedX[s])+"x" : "--");
            if (hasReadCdC2 && successfulC2Reads[s]>0) {
                report << std::setw(11) << readCdC2Totals[s] << std::setw(21)
                    << (std::to_string(c2PositiveReads[s])+"/"+std::to_string(successfulC2Reads[s]))
                    << std::fixed << std::setprecision(2) << std::setw(9) << avgReadCdC2PerSpeed[s];
            }
            else report << std::setw(11) << "--" << std::setw(21) << "--" << std::setw(9) << "--";
            if (successfulC2Reads[s]+failedReadAttempts[s])
                report << std::setw(8) << failedReadAttempts[s]
                    << std::fixed << std::setprecision(2) << std::setw(16) << avgReadErrorSignalPerSpeed[s];
            else report << std::setw(8) << "--" << std::setw(16) << "--";
            if (!assessment.compared[s]) report << " (excluded)";
            report << '\n';
        }
        if (hasReadCdC2) {
            report << "  Failed reads are not clean zeros.\n"
                << "  Totals count repeated observations, not unique damaged bytes.\n"
                << "  Confirmation and retest C2: " << observations.extraC2 << " across "
                    << observations.extraPositive << " positive reads.\n"
                << "  READ CD pointers and hardware decoder counters are separate measurements.\n";
        }
        report << "  Balance signal also includes timing/read-failure penalties; it is not a C2 count.\n";
    };
    std::vector<Diagnostics::HardwareSweepReportRow> hardwareRows;

	if (hasHwC1) {
		report << "--- Hardware observations (target totals by pass) ---\n";
		for (int s=0; s<NUM_SPEEDS; ++s)
			hardwareRows.push_back({hwPasses[s],speeds[s],actualSpeedX[s],assessment.compared[s],
				assessment.primaryCompared[s] && (!assessment.primaryWithinAudioRange || measurements[s].HardwareInAudioRange()),
                speedFellBack[s] || eccFellBack[s]});
		Diagnostics::PrintHardwareSweepSummary(report,hardwareRows,hwSecondStageLabel);

		if (hasPioneerHwC1) {
			report << "  NOTE: Pioneer E22 is a raw diagnostic counter, not verified C2/E32\n"
				<< "        or CU. It is reported here but does not affect the Balance Score\n"
				<< "        or suggested rip setting and is not a copy-integrity trigger.\n";
		}
        report << "  C1: lower rates are preferable under comparable scan conditions.\n"
            << "  C1/sec = total C1 / measured audio seconds; longer scans can accumulate more errors.\n"
            << "  Bands: EXCELLENT <5; GOOD 5-<50; FAIR 50-<220; POOR >=220/sec.\n"
            << "  These are OptiScan's descriptive bands for this target, not whole-disc grades.\n";
		if (hwSweepFailed) {
			report << "  ** NOTE: Some hardware speed buckets were incomplete. Only completed\n"
				<< "     buckets at qualified measured speeds can contribute to scoring. **\n";
		}
		if (!usingHwEcc) {
            report<<"  Score basis: "<<(hasReadCdC2 ? "READ CD/read stability and timing" : "timing and read failures only")
                  <<". Hardware rates do not determine the primary score.\n";
        }
		if (!usingHwEcc) {
			report << "\n";
			PrintReadSignalReport();
		}
	}
	else {
		PrintReadSignalReport();
	}

	report << "\n--- Read timing ---\n"
        << "  Request  Readback   Mean(ms)   Jitter(CV)  Stability  Sectors read  Failed attempts\n";
    for (int s=0;s<NUM_SPEEDS;++s) {
        report << std::right << std::setw(8) << (std::to_string(speeds[s])+"x")
            << std::setw(10) << (actualSpeedX[s]>0 ? "~"+std::to_string(actualSpeedX[s])+"x" : "--");
        if (validReadSamplesPerSpeed[s]>=2)
            report << std::fixed << std::setprecision(1) << std::setw(11) << avgReadTimeMs[s]
                << std::setprecision(3) << std::setw(13) << jitterCoeffVar[s];
        else report << std::setw(11) << "--" << std::setw(13) << "--";
        if (stabilityMeasured[s]) report << std::setprecision(2) << std::setw(11) << avgStabilityRatio[s];
        else report << std::setw(11) << "--";
        report << std::setw(14) << (std::to_string(validReadSamplesPerSpeed[s])+"/"+std::to_string(requestedSamples));
        report << std::setw(17) << failedReadAttempts[s];
        if (!assessment.compared[s]) report << " (excluded)";
        else if (assessment.timingPenalty[s]>0) report << " *";
        report << '\n';
    }
    report << "  Read times use the fastest successful repeat, then a trimmed mean.\n"
        << "  Scored timings require successful cache preparation and head positioning.\n"
        << "  * Limited speed gain or timing variation; the cause is not determined.\n";

	report << "\n  Error Sub-Score:     ";
    if (usingHwEcc || hasReadCdC2) report << errorScore << " / 100";
    else report << "N/A";
	if (usingHwEcc && hasPioneerHwC1)
		report << "  (hardware C1; Pioneer E22 diagnostic-only)";
	else if (usingHwEcc)
		report << "  (hardware C1/C2)";
	else if (hasReadCdC2 && hasHwC1 && !usingHwEcc)
		report << "  (READ CD/read-stability signal; hardware ECC ignored)";
	else if (hasReadCdC2)
		report << "  (READ CD/read-stability signal)";
	else
		report << "  (timing/read-failure signal; C2 unavailable)";
	report << "\n";
    if (showWider)
        report<<"  Error Sub-Score*:    "<<errorScoreFull<<" / 100  (* wider range)"
              <<(assessment.widerLimitedByPrimary ? std::string(" capped by primary ")+primarySource : "")<<"\n";
    else if (assessment.haveFullScore)
        report<<"  Error Sub-Score*:    N/A (no wider error coverage)\n";
	report << "  Jitter Sub-Score:    " << jitterScore << " / 100\n";
	if (stabilityAvailable)
		report << "  Stability Sub-Score: " << stabilityScore << " / 100  (per-sector read consistency)\n";
	else
		report << "  Stability Sub-Score: N/A (insufficient repeated reads)\n";
	report << "  Scaling Sub-Score:   " << scalingScore << " / 100\n";
	if (scalingScore < 100) {
		report << "  Scaling reflects limited speed gain or timing variation. Drive limits\n"
            << "  and command overhead can contribute; this test does not determine the cause.\n";
	}

    if (drift) report<<"  Matched timing retest: "<<ratios.size()<<" paired LBAs, "
        <<std::fixed<<std::setprecision(1)<<(*drift-1)*100<<"% median change"
        <<(drifted ? " (large variation, cause unconfirmed)" : "")<<'\n';

    if (readEvidence.HasUncorrectable()) {
        report << "\n  Uncorrectable data takes priority over the mechanical score.\n"
            << "  A clean reread cannot verify an earlier rip; verify recovered audio independently.\n";
    }

	else if (balanceScore < 75) {
		report << "\n  Recommendation:\n";
		if (balanceScore < 50) {
			if (assessment.recommendationAvailable)
				report << "    - For extraction, request " << safeSpeed << "x with Secure or Paranoid mode; see the drive speed above.\n";
			else
				report << "    - Use Secure or Paranoid extraction and verify independently; no maximum speed is established.\n";
			report << "    - Re-check previous faster rips if they lack independent\n"
				<< "      checksum verification.\n";
			report << "    - Verify against AccurateRip; the balance test itself cannot\n"
				<< "      determine whether a rip is bit-perfect.\n";
		}
		else {
			if (assessment.recommendationAvailable)
				report << "    - Request " << safeSpeed << "x with Secure mode; see the drive speed above.\n";
			else
				report << "    - Use Secure extraction and verify independently; no maximum speed is established.\n";
			report << "    - Verify faster rips with AccurateRip or another independent\n"
				<< "      checksum source; Disc Balance is not a copy-integrity test.\n";
		}
	}

    if (savedReport && hasHwC1)
        report << "\n  Detailed hardware observations and raw samples follow in the saved report.\n";
	report << std::string(60, '=') << "\n";
    std::cout<<report.str();
    // Use the active theme on screen. Keep the same rows in plain text for the file.
    std::string scoreRows;
    auto printScore=[&](const char* range,int score,const std::set<int>& measured,bool available,bool hardware,bool capped=false) {
        std::ostringstream row;
        row<<"  "<<std::left<<std::setw(30)<<(std::string("Balance Score (")+range+"):")<<std::right;
        auto color=Console::Color::Yellow;
        if (!available) {
            row<<"N/A  |  no wider error coverage";
        } else {
            const char* grade=score>=75 ? "GOOD" : score>=50 ? "FAIR" : "POOR";
            color=score>=75 ? Console::Color::Green : score>=50 ? Console::Color::Yellow : Console::Color::Red;
            row<<std::setw(3)<<score<<" / 100 ("<<grade<<")  |  ";
            if (measured.empty()) row<<"timing and read failures only";
            else {
                row<<(hardware ? "hardware" : "READ CD");
                if (measured.size()==1 && coverage.timing.size()<qualified.size()) row<<" errors near "<<*measured.begin()<<"x (rounded)";
                else if (measured.size()==1) row<<" errors at "<<*measured.begin()<<"x only";
                else row<<" errors through "<<*measured.rbegin()<<"x";
                if (capped) row<<", capped by primary "<<primarySource;
            }
        }
        row<<"\n";
        const auto text=row.str();
        Console::SetColor(color);
        std::cout<<text;
        Console::Reset();
        scoreRows+=text;
    };
    printScore(assessment.primaryWithinAudioRange ? "audio speeds" : "lower speeds",
        balanceScore,coverage.primaryErrors,true,usingHwEcc);
    if (assessment.haveFullScore)
        printScore("wider range",balanceScoreFull,coverage.allErrors,showWider,assessment.fullUsingHwEcc,assessment.widerLimitedByPrimary);
    std::cout<<summary.str();
    if (savedReport) {
        report<<"\n--- Drive speed checks ---\n"<<speedLog.str();
        if (hasHwC1) {
            report << "\n--- Detailed hardware observations ---\n";
            Diagnostics::PrintHardwareSweepGroups(report,hardwareRows,hwSecondStageLabel);
        }
        report << "\nRaw hardware samples (one row per observation):\n";
        report << "Pass,RequestedX,DriveReportedX,Region,ScanSample,LBA,CoveredSectors,C1," << hwSecondStageLabel
            << ",CU,ElapsedMilliseconds\n";
        for (int step=0;step<NUM_SPEEDS;++step) {
            const auto& pass=hwPasses[step];
            for (size_t i=0;i<pass.observations.size();++i) {
                const auto& sample=pass.observations[i];
                report << step+1 << ',' << speeds[step] << ',';
                if (pass.ActualSpeed()>0) report << pass.ActualSpeed();
                report << ',' << (pass.startup.Contains(sample.lba)?"Startup":"Target") << ',' << i+1 << ',' << sample.lba << ',';
                if (sample.sectors>0) report << sample.sectors;
                report << ',' << sample.c1 << ',' << sample.secondStage << ',';
                if (hasLiteOnHwC1 && m_drive.LiteOnScanMeasuresCu()) report << sample.cu;
                report << ',' << pass.elapsedMs[i] << '\n';
            }
        }
        if (observations.commandFailures || observations.retries || observations.blockOnlyReads)
            report<<"\n--- Read command evidence ---\n"<<observations.commands.str();
        report<<"\n# Primary, retest and adaptive samples. Blank C2 means unavailable.\n"<<observations.details.str();
        if (!retestIssue.empty()) summary<<"  Retest excluded - "<<retestIssue<<"\n";
        *savedReport=scoreRows+summary.str()+report.str();
    }
	return true;
}
