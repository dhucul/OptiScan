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

static DiscAdvice::Recommendation BalanceAdvice(const Diagnostics::BalanceReadEvidence& reads,
    const Diagnostics::BalanceMeasurements& observations, const Diagnostics::History& history,
    const std::vector<Diagnostics::HardwareSweepPass>& passes, bool secondStageIsC2) {
    if (reads.HasUncorrectable()) return DiscAdvice::Uncorrectable;
    // Even one correction merits a check below the rip-speed warning
    // threshold. Pioneer E22 is a separate diagnostic counter.
    bool hardwareC2 = false;
    if (secondStageIsC2) {
        for (const auto& pass : passes) {
            if (pass.recheck.reproducible) return DiscAdvice::RepeatedC2;
            hardwareC2 |= pass.secondStageTotal > 0 || pass.recheck.c2 > 0;
        }
    }

    // A repeated timing outlier can lower the mechanical score without
    // establishing an audio problem. Require the same fault at the same LBA.
    if (observations.confirmedSpeeds && !observations.TransportLimited()) {
        for (const auto& [at, faults] : observations.confirmationFaults) {
            const auto primary = history.sites.find(at);
            if (primary == history.sites.end()) continue;
            const auto repeated = primary->second & faults;
            if (repeated & Diagnostics::Failure) return DiscAdvice::ReadFailures;
            if (repeated & Diagnostics::Different) return DiscAdvice::AudioDisagreement;
            if (repeated & Diagnostics::C2) return DiscAdvice::RepeatedC2;
        }
    }
    if (reads.failedReads || reads.mismatchSites) return DiscAdvice::CheckAudio;
    if (hardwareC2 || reads.readCdC2Total || reads.probePointers || reads.startupC2Total)
        return DiscAdvice::CheckC2;
    return {};
}

bool OpticalDrive::CheckDiscBalance(DiscInfo& disc, int& balanceScore, std::string* savedReport, Diagnostics::History* output) {
    Diagnostics::History local;
    auto& history=output ? *output : local;
    history={};
    history.layout=Diagnostics::ScanDiscIdentity(disc);
	if (savedReport) savedReport->clear();
	balanceScore = 0;
    Diagnostics::BalanceMeasurements observations;
    observations.locations=Diagnostics::BalanceLocations(disc);
    ScopedBalanceReads reads(m_drive,&observations.probe,/*isolateMode=*/true);
    Diagnostics::QualityMedium medium{disc.mediaIdentity};
    auto invalidateDisc=[&] {
        history={};
        disc={};
        return "Disc changed or removed. Refresh the disc before scanning again.\n";
    };
    std::optional<DriveDoorLockGuard> doorLock(std::in_place,m_drive);
    if (g_interrupt.IsInterrupted() || !medium.Check(m_drive,observations.probe)) {
        if (observations.probe.mediumChanged) std::cout<<invalidateDisc();
        return false;
    }

	// Pioneer PureRead interpolates/re-reads to hide errors after retries, which
	// would mask the per-sector C2 variance this balance check relies on to detect
	// wobble. Force it Off for the whole sweep (restored on scope exit); no-ops on
	// non-Pioneer drives. Consistent with the Q-Check, C2, BLER and Disc-Rot scans.
	// NOTE: unlike those scans we deliberately do NOT force Performance speed mode
	// here — this check sweeps read speed on purpose, so the drive's speed must
	// stay under our control.
	PioneerVendor pioneerProbe(m_drive);
	const bool isPioneerDrive = pioneerProbe.IsPioneerDrive();
	std::optional<PioneerPureReadOffGuard> pioneerPureReadGuard(std::in_place,m_drive,isPioneerDrive);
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
    constexpr auto& requests=Diagnostics::kBalanceRequests;
    const int capacity=static_cast<int>(requests.size());
    std::vector<int> speeds;
    std::ostringstream speedLog;
    speedLog<<"Full scan, drive buffer "<<cacheCapabilities.bufferSizeKB<<" KiB\n";
    auto logSpeed=[&](const char* phase,const Diagnostics::BalanceSpeedCheck& check,const std::string& note="",bool localWindow=false) {
        const auto& e=check.evidence;
        const auto rate=Diagnostics::BalanceReadbackRange(e.minimumKB,e.maximumKB);
        const auto& compared=localWindow ? check.radial.Outer() : check.Rates();
        const int actual=localWindow ? compared.ActualSpeed() : check.Actual();
        speedLog<<"  "<<std::left<<std::setw(17)<<phase<<std::right
                <<std::setw(7)<<(std::to_string(check.requested)+"x")
                <<std::setw(9)<<(actual ? "~"+std::to_string(actual)+"x" : "--")
                <<std::setw(13)<<rate<<std::setw(8)<<e.readbacks;
        if (!actual) speedLog<<"  "<<check.Description();
        else if (actual!=check.requested) speedLog<<"  adjusted";
        if (localWindow || check.Radial()) {
            speedLog<<"  local CAV, outer equivalent "
                <<Diagnostics::BalanceReadbackRange(compared.minimumKB,compared.maximumKB)<<" kB/s";
            const auto bandPeak=check.radial.BandPeak(e);
            if (compared.maximumKB>Diagnostics::BalanceSpeedLimitKB(16) &&
                bandPeak<=Diagnostics::BalanceSpeedLimitKB(16))
                speedLog<<" (16x band after rounding allowance, peak "<<bandPeak<<" kB/s)";
        }
        speedLog<<note<<"\n";
    };

	DWORD totalSectors = CalculateTotalAudioSectors(disc);
	if (totalSectors == 0) return false;

	// Use an identical audio grid at each speed, evenly spaced by estimated radius.
    const auto sampleLBAs=Diagnostics::BalanceGrid(audioRanges);
    const DWORD maxLBA=audioRanges.back().second;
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
            pass.recheck.report.Print(evidence,"    ",speeds[i]);
            if (pass.cuMeasured && pass.cuTotal+pass.startup.cu+pass.recheck.cu>0)
                evidence<<"[WARN] Hardware CU observed: "<<pass.cuTotal+pass.startup.cu+pass.recheck.cu<<"\n";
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
    speedLog<<"  Phase            Request    Speed     Raw kB/s  Checks  Notes\n";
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
    auto stillVerified=[&](std::optional<DWORD> at,bool hasVendorProbe) {
        if (stopped() || !m_drive.IsOpen()) return interrupted();
        if (at) initial.CaptureAt(m_drive,*at,audioRanges,false);
        else initial.Capture(m_drive);
        if (stopped() || !m_drive.IsOpen()) return interrupted();
        if (initial.OverLimit()) return stopForSpeed("Startup recheck",initial);
        // A vendor capability probe can seek without exposing a final LBA.
        // Postpone classification until the first located reading. Keep
        // hard limits and the raw evidence for every unlocated poll.
        if (initial.CanContinue() || (!at && hasVendorProbe && initial.AwaitPosition(audioRanges))) return true;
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
    if (!stillVerified(std::nullopt,hasHwC1)) return false;
    if (!medium.Check(m_drive,observations.probe)) return abortWithEvidence("Cannot verify the original disc after discovery.");
    const auto mode=m_drive.CheckBalanceC2Support(audioRanges.front().first,&observations.probe)
        ? m_drive.ActiveC2Mode() : C2Mode::NotSupported;
    if (stopped()) return interrupted();
    if (observations.probe.mediumErrors || observations.probe.pointers || observations.probe.blocks>0 || observations.probe.mmc.Mismatch())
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
                     const Diagnostics::HardwareSpeedEvidence* expected=nullptr,bool expectLocal=false) {
        auto verified=[&] {
            return check.CanContinue(expected,expectLocal);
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
                check.CaptureAt(m_drive,at,audioRanges,false);
                return !stopped() && verified();
            };
        }
        const WORD priorKB=check.latestKB;
        const bool outward=!check.radial.sites.empty() && *check.radial.sites.rbegin()<at;
        auto point=observations.Measure(m_drive,at,audioRanges,hasReadCdC2,evict,stopped,[]{},settle);
        if (!stopped() && verified() && check.CaptureAt(m_drive,at,audioRanges) && check.latestKB!=CD_SPEED_MAX)
            point.endKB=check.latestKB;
        // An unverified end speed invalidates this timing, never the raw read evidence.
        if (!verified()) {
            point.timed={};
            // Report drops outside the three scored primary requests too.
            // Require two located polls, never a startup or missing reading.
            if ((expected || check.requested<=16) && outward && !check.evidence.missing &&
                point.raw.successfulReads && point.endKB && point.endKB<priorKB &&
                !Diagnostics::WithinSpeedTolerance(point.endKB,priorKB))
                point.unscoredDropFromKB=priorKB;
        }
        return point;
    };
    history.method="Full local cache / "+Diagnostics::ReadMethod(mode)+" / "+
        (hasPioneerHwC1 ? "Pioneer" : hasLiteOnHwC1 ? m_drive.LiteOnScanMethodName() : "no vendor")+
        " / buffer KiB "+std::to_string(cacheCapabilities.bufferSizeKB);
    if (!stillVerified(hasReadCdC2 ? std::optional<DWORD>(audioRanges.front().first) : std::nullopt,hasHwC1)) return false;
    Diagnostics::FingerprintResult fingerprint;
    observations.probe.audioPhase=BalanceProbeEvidence::Phase::Fingerprint;
    Diagnostics::Identify(history,m_drive,cacheCapabilities,audioRanges,stopped,&fingerprint,&observations.pendingAudio);
    observations.probe.audioPhase=BalanceProbeEvidence::Phase::Sweep;
    for (const auto& fault:observations.probe.faults) observations.suspects.insert(fault.at);
    observations.SetIdentification(fingerprint);
    const bool located=fingerprint.status==Diagnostics::FingerprintStatus::Identified ||
        fingerprint.status==Diagnostics::FingerprintStatus::Silent || fingerprint.status==Diagnostics::FingerprintStatus::Different;
    if (!stillVerified(located ? std::optional<DWORD>(fingerprint.at) : std::nullopt,false)) return false;
    const int totalTests=capacity*requestedSamples;
    int completed=0;
    std::cout<<"  "<<requestedSamples<<" locations per speed, three reads each. Esc cancels.\n";
	ProgressIndicator progress(40);
	progress.SetLabel("  Balance");
	progress.SetShowTransferRate(false);
	progress.Start();

    Diagnostics::BalanceReadEvidence readEvidence;
    std::map<int,std::string> dropDescriptions;
    std::vector<bool> sampled(capacity,false);
    std::vector<bool> problematic(capacity,false);
    std::map<DWORD,Diagnostics::BalanceReadRepeats> pairedBaseline;
    int baseline=-1;
	// The balance error signal combines READ CD C2 pointer counts (when
	// available) with explicit penalties for unstable reads. Keep the
	// raw C2 rate separate so synthetic timing penalties are never presented as
	// measured C2 data.
	std::vector<double> avgReadErrorSignalPerSpeed(capacity, 0.0);
	std::vector<double> avgReadCdC2PerSpeed(capacity, 0.0);
	std::vector<long long> readCdC2Totals(capacity, 0);
	std::vector<int> successfulC2Reads(capacity, 0), c2PositiveReads(capacity, 0);
	std::vector<int> failedReadAttempts(capacity, 0);
    std::vector<Diagnostics::BalanceTiming> profiles(capacity);
    std::vector<bool> localRate(capacity,false),redundant(capacity,false);
    std::vector<int> geometry(capacity,0),timingPeak(capacity,0),hardwarePeak(capacity,0);
    const bool canVaryByPosition=Diagnostics::BalanceLocalRates::Fraction(audioRanges,
        Diagnostics::BalanceLocalRates::candidates-1)*1.05<1;
	std::vector<Diagnostics::BalanceStability> stability(capacity);
	std::vector<int> validReadSamplesPerSpeed(capacity, 0);
	// Actual read speed (x) the drive ran at each requested step, from the MODE
	// SENSE readback. Many drives clamp low requests to a floor (e.g. 4x/8x
	// both run at 10x); capturing the real value lets the report say so. 0 =
	// not captured.
    std::vector<int> actualSpeedX(capacity, 0);
    std::vector<Diagnostics::HardwareSpeedEvidence> timingChecks(capacity);
    auto usable=[&](int i) {
        return actualSpeedX[i]>0 && validReadSamplesPerSpeed[i]>=minValidSamples && profiles[i].scoredMs>0.001;
    };

    for (size_t row=0;row<requests.size();++row) {
        const int setting=requests[row];
        if (stopped()) {progress.Finish(false);return interrupted();}
        Diagnostics::BalanceSpeedCheck check(limitX);
        if (row<startup.size()) check=startup[row];
        else check.Begin(m_drive,setting,stopped);
        if (check.OverLimit()) {progress.Finish(false);return stopForSpeed("Timing",check);}
        const bool ready=check.CanContinue();
        if (stopped()) {progress.Finish(false);return interrupted();}
        const int s=static_cast<int>(speeds.size());
        bool duplicate=false;
        // If the head could be reporting a local CAV speed, these two
        // unlocated polls cannot prove that a request duplicates another.
        for (int i=0;ready && !canVaryByPosition && i<s;++i) {
            if (usable(i) && check.Actual() &&
                !Diagnostics::BalanceSpeedsDistinct(timingChecks[i],check.evidence)) {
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
        sampled[s]=true;
        std::map<DWORD,Diagnostics::BalanceReadRepeats> paired;
		double totalReadErrorSignal = 0;
		int tested = 0;
        std::vector<Diagnostics::BalanceTimingPoint> readings;
        readings.reserve(sampleLBAs.size());

        // Startup already performed media probes and fingerprint reads at this speed.
        bool pendingWarmup=row>=startup.size();
        WORD previousKB=0;
        DWORD previousLBA=0;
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
            if ((point.Flags()&~Diagnostics::Sampled) || point.UnverifiedC2() || !point.FullyTimed()) problematic[s]=true;
            const auto& repeats=point.raw;
            readCdC2Totals[s]+=repeats.c2Total;
            successfulC2Reads[s]+=repeats.successfulReads;
            c2PositiveReads[s]+=repeats.c2PositiveReads;
            totalReadErrorSignal+=repeats.AverageC2();
			failedReadAttempts[s] += repeats.failedReads;
			if (point.timed.successfulReads >= 2) {
                readings.push_back({lba,point.timed.bestMs});
				validReadSamplesPerSpeed[s]++;
				if (point.Unstable())
					totalReadErrorSignal += 50;  // Synthetic balance penalty, not C2
				stability[s].Record(point.timed);
			}
            ++tested;
            if (!check.CanContinue()) {
                // CanContinue already allows stable settings and all plausible
                // local CAV models. Keep an observed step even on an excluded row.
                if (!check.evidence.missing && point.raw.successfulReads)
                    readEvidence.RecordSpeedDrop(setting,previousLBA,lba,previousKB,point.endKB);
                break;
            }
            previousKB=point.raw.successfulReads ? point.endKB : 0;
            previousLBA=lba;
        }
        readEvidence.RecordPass("primary",setting,
            {failedReadAttempts[s],failedReadAttempts[s]+successfulC2Reads[s],readCdC2Totals[s]});
        if (tested<requestedSamples) progress.Update(completed+=requestedSamples-tested,totalTests);
        actualSpeedX[s]=check.Actual();
        localRate[s]=check.Radial();
        if (localRate[s]) geometry[s]=check.radial.selected;
        timingChecks[s]=check.Rates();
        timingPeak[s]=check.BandPeak();
        profiles[s]=Diagnostics::AnalyzeBalanceTiming(std::move(readings),audioRanges,localRate[s],
            Diagnostics::BalanceLocalRates::Velocity(geometry[s]));
        // Keep all raw read/error evidence. A proven repeat contributes
        // no second speed and needs no second hardware scan.
        if (usable(s)) for (int i=0;i<s;++i) {
            if (usable(i) && !redundant[i] && Diagnostics::BalanceSpeedsMatch(timingChecks[i],timingChecks[s])) {
                redundant[s]=true;
                break;
            }
        }
        std::string exclusion;
        if (!check.Actual()) {
            exclusion=" - excluded during sampling";
            std::cout<<"\n  Excluded: "<<check.Description();
            if (!readEvidence.speedDrops.empty() && readEvidence.speedDrops.back().request==setting) {
                const auto& drop=readEvidence.speedDrops.back();
                const auto where=observations.locations(drop.at);
                exclusion+=" at "+where;
                std::cout<<" at "<<where;
                dropDescriptions[setting]="speed dropped ~"+std::to_string(std::lround(double(drop.beforeKB)/CD_SPEED_1X))
                    +"x to ~"+std::to_string(std::lround(double(drop.afterKB)/CD_SPEED_1X))+"x at "+where;
            }
            std::cout<<"\n";
        }
        logSpeed("Timing",check,redundant[s] ? " - duplicate after sampling" : exclusion);
        history.RecordSpeed(redundant[s] ? "repeat" : localRate[s] ? "primaryCAV" : "primary",setting,check.Rates());
        history.speeds+=std::to_string(speeds[s])+"/"+std::to_string(actualSpeedX[s])+" ";
		avgReadErrorSignalPerSpeed[s] = (tested > 0)
			? static_cast<double>(totalReadErrorSignal) / tested : 0.0;
		avgReadCdC2PerSpeed[s] = (successfulC2Reads[s] > 0)
			? static_cast<double>(readCdC2Totals[s]) / successfulC2Reads[s] : 0.0;

        if (usable(s) && !redundant[s] && (baseline<0 || timingChecks[s].sumKB*timingChecks[baseline].readbacks < timingChecks[baseline].sumKB*timingChecks[s].readbacks)) {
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
        if (!usable(i) || redundant[i]) continue;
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
    const bool higherBaseline=timingPeak[baseline]>Diagnostics::BalanceSpeedLimitKB(16);
    if (higherBaseline) {
        const std::string note="Limited low-speed coverage: no qualified setting at or below 16x. Baseline ~"+
            std::to_string(actualSpeedX[baseline])+"x.\n";
        std::cout<<note;
        speedLog<<note;
    }

    // Retest the slowest usable setting on the same rate basis as its primary pass.
    std::vector<double> ratios;
    Diagnostics::BalanceSpeedCheck retest(limitX);
    const size_t n=(std::min)(size_t{10},sampleLBAs.size());
    const bool startedRetest=retest.Begin(m_drive,speeds[baseline],stopped);
    if (localRate[baseline]) retest.radial.Lock(geometry[baseline]);
    const bool retestReady=startedRetest &&
        retest.CanStart(timingChecks[baseline],localRate[baseline],audioRanges);
    if (retest.OverLimit()) return stopForSpeed("Retest",retest);
    if (retestReady) std::cout<<"\r  Retest "<<retest.LiveSpeed()<<std::flush;
    bool retestWarmup=true;
    Diagnostics::BalanceReadPass retestReads;
    if (retestReady) for (size_t i=0;i<n;++i) {
        const DWORD at=sampleLBAs[n==1 ? 0 : i*(sampleLBAs.size()-1)/(n-1)];
        if (stopped()) {std::cout<<"\n";return interrupted();}
        auto point=measure(at,retest,retestWarmup,&timingChecks[baseline],localRate[baseline]);
        retestReads.Add(point.raw);
        observations.Record(point,at,audioRanges,speeds[baseline],"retest",history,false,hasReadCdC2,true);
        if (stopped()) {std::cout<<"\n";return interrupted();}
        if (retest.OverLimit()) return stopForSpeed("Retest",retest);
        if (!retest.CanContinue(&timingChecks[baseline],localRate[baseline])) break;
        std::cout<<"\r  Retest "<<retest.LiveSpeed()<<"  "<<i+1<<"/"<<n<<"   "<<std::flush;
        const auto prior=pairedBaseline.find(at);
        if (point.FullyTimed() && prior!=pairedBaseline.end() && prior->second.bestMs>0.001 &&
            point.timed.successfulReads==prior->second.successfulReads)
            ratios.push_back(point.timed.bestMs/prior->second.bestMs);
    }
    readEvidence.RecordPass("retest",speeds[baseline],retestReads);
    if (retestReady) std::cout<<"\n";
    if (stopped()) return interrupted();
    const bool matchedRetest=retest.Matches(timingChecks[baseline],localRate[baseline]);
    const auto drift=matchedRetest ? Diagnostics::Drift(ratios,timingChecks[baseline],retest.Rates()) : std::nullopt;
    if (matchedRetest) Diagnostics::IncludeBalanceSpeed(matchedRanges[baseline],retest.Rates());
    std::string retestIssue;
    if (!drift) {
        if (!retest.Actual()) retestIssue=retest.Description();
        else if (!matchedRetest)
            retestIssue="speed outside the baseline tolerance of 5%";
        else retestIssue=std::to_string(ratios.size())+" matched address pairs, "+
            std::to_string(Diagnostics::kMinBalanceRetestPairs)+" required";
        std::cout<<"  Retest excluded - "<<retestIssue<<"\n";
    }
    logSpeed("Retest",retest,drift ? "" : " - excluded");
    history.RecordSpeed("retest",speeds[baseline],retest.Rates());
    history.speeds+="retest "+std::to_string(speeds[baseline])+"/"+std::to_string(retest.Actual())+" ";

    // Reuse distinct settings that held their speed during the primary sweep.
    std::sort(qualified.begin(),qualified.end(),[&](int a,int b){return timingChecks[a].sumKB*timingChecks[b].readbacks <
        timingChecks[b].sumKB*timingChecks[a].readbacks;});
    auto follow=qualified;
    if (follow.size()>3) follow={follow.front(),follow[(follow.size()-1)/2],follow.back()};
    const auto routine=Diagnostics::BalanceGrid(audioRanges,8,true);
    const auto extra=observations.Extras(audioRanges,routine);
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
        auto matches=[&]() {return check.CanContinue(&matchedRanges[row],localRate[row]);};
        const bool started=check.Begin(m_drive,setting,stopped);
        if (localRate[row]) check.radial.Lock(geometry[row]);
        const bool ready=started && check.CanStart(matchedRanges[row],localRate[row],audioRanges);
        if (check.OverLimit()) {confirmation.Finish(false);return stopForSpeed("Confirmation",check);}
        confirmation.SetLabel("  Confirm");
        if (!ready) std::cout<<"\n  Confirmation: "<<check.Description()<<" - excluded\n";
        const int end=extraDone+static_cast<int>(extra.size());
        bool pendingWarmup=true;
        Diagnostics::BalanceReadPass confirmationReads;
        if (ready) for (DWORD at:extra) {
            const auto point=measure(at,check,pendingWarmup,&matchedRanges[row],localRate[row]);
            confirmationReads.Add(point.raw);
            observations.Record(point,at,audioRanges,setting,"confirm",history,false,hasReadCdC2);
            if (stopped()) return interrupted();
            if (check.OverLimit()) {confirmation.Finish(false);return stopForSpeed("Confirmation",check);}
            confirmation.SetLabel("  Confirm "+check.LiveSpeed());
            confirmation.Update(++extraDone,extraTests);
            if (!matches()) break;
        }
        if (stopped()) return interrupted();
        readEvidence.RecordConfirmation(setting,confirmationReads,static_cast<int>(routine.size()));
        const bool matched=ready && check.Matches(matchedRanges[row],localRate[row]) &&
            end==extraDone && std::none_of(distinct.begin(),distinct.end(),
            [&](const auto& prior){return !Diagnostics::BalanceSpeedsDistinct(prior,check.Rates());});
        if (matched) {
            distinct.push_back(check.Rates());
            Diagnostics::IncludeBalanceSpeed(matchedRanges[row],check.Rates());
        }
        else {
            allReported=false;
            if (ready) std::cout<<"\n  Confirmation: "<<check.Description()<<" - excluded\n";
        }
        if (extraDone<end) confirmation.Update(extraDone=end,extraTests);
        logSpeed("Confirmation",check,matched ? "" : " - excluded, expected ~"+std::to_string(expected)+"x");
        history.RecordSpeed("confirm",setting,check.Rates());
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
            std::cout<<"\nChecking hardware counters (C1/"<<hwSecondStageLabel<<")\n";
            speedLog<<"Hardware startup LBAs "<<scanFirst<<"-"<<window->first-1
                    <<", target "<<window->first<<"-"<<window->second<<"\n";
			const auto& cancelled = stopped;
			for (int step=0; step<NUM_SPEEDS; ++step) {
				if (cancelled()) return interrupted();
                if (redundant[step]) continue;
                Diagnostics::BalanceSpeedCheck check(limitX);
                if (!check.Begin(m_drive,speeds[step],cancelled)) {
                    if (cancelled()) return interrupted();
                    if (check.OverLimit()) return stopForSpeed("Hardware",check);
                    logSpeed("Hardware",check," - excluded before scan");
                    hwPasses[step].limitation=check.Description();
                    hwSweepFailed=true;
                    continue;
                }
                if (localRate[step]) check.radial.Lock(geometry[step]);
                auto repeatsHardwareSpeed=[&](const Diagnostics::HardwareSpeedEvidence& speed) {
                    for (int i=0;i<step;++i) {
                        const auto& earlier=hwPasses[i];
                        if (usable(i) && earlier.ComparableAt(actualSpeedX[i]) &&
                            !Diagnostics::BalanceSpeedsDistinct(earlier.speed,speed)) return true;
                    }
                    return false;
                };
                if (!localRate[step] && repeatsHardwareSpeed(check.evidence)) {
                    logSpeed("Hardware",check," - duplicate, skipped");
                    hwPasses[step].limitation="hardware setting duplicates an earlier measured speed";
                    hardwareMismatch=true;
                    continue;
                }
                DWORD hardwareAt=scanFirst;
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
								: m_drive.LiteOnScanPoll(sample.c1,sample.secondStage,sample.cu,sample.lba,sample.done,&sample.sectors,&sample.valid,&sample.requestedSectors);
						};
	                    sample.valid=false;
                    bool ok=poll();
                    sample.resetFailed=!ok && hasLiteOnHwC1 && sample.valid;
						if (!ok && hasPioneerHwC1 && !cancelled()) {
							std::this_thread::sleep_for(std::chrono::milliseconds(200));
							if (cancelled()) return false;
							sample={}; ok=poll();
						}
                        if (ok) hardwareAt=sample.lba;
                        return ok;
                    },
					[&] { return hasPioneerHwC1 ? m_drive.PioneerScanStop() : m_drive.LiteOnScanStop(); },
					[&](WORD& read) {
                        const bool ok=localRate[step] ? check.CaptureAt(m_drive,hardwareAt,audioRanges,false)
                                                      : check.Capture(m_drive);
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
                // A short vendor window cannot establish a rotation profile.
                // Only reuse one proven across the primary disc sweep, and
                // still require a stable raw rate throughout the vendor scan.
                const bool localWindow=localRate[step] && pass.complete && pass.speed.Stable() &&
                    check.radial.Possible(check.evidence) &&
                    Diagnostics::BalanceSpeedsMatch(matchedRanges[step],check.radial.Outer());
                if (pass.complete && !check.Actual() && !localWindow) {
                    pass.c1=ScanQuality::SummarizeC1(pass.intervals,false);
                    pass.limitation="speed unavailable or changed after scan start";
                }
                const auto& comparison=localWindow ? check.radial.Outer() : check.evidence;
                hardwarePeak[step]=localWindow ? check.radial.BandPeak(check.evidence) : check.evidence.maximumKB;
                pass.timingReadbacks=matchedRanges[step];
                pass.allReadbacks=comparison;
                history.RecordSpeed(localWindow ? "hardwareCAV" : "hardware",speeds[step],comparison);
                if (actualSpeedX[step] && pass.ActualSpeed() && !Diagnostics::IncludeBalanceSpeed(matchedRanges[step],comparison))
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
				auto& observed = hwPasses[step];
                // Hardware counters cover intervals. Identify the start without
                // attributing every count to a particular sector.
                for (const auto& sample:observed.observations) {
                    if (!sample.secondStage && !(observed.cuMeasured && sample.cu)) continue;
                    auto& issue=observations.siteIssues[sample.lba];
                    issue<<" | hardware "<<speeds[step]<<"x "
                         <<(observed.startup.Contains(sample.lba) ? "startup" : "target")<<" interval start";
                    if (sample.secondStage) issue<<' '<<hwSecondStageLabel<<' '<<sample.secondStage;
                    if (observed.cuMeasured && sample.cu) issue<<" CU "<<sample.cu;
                }
                if (observed.cleanupFailed) {
                    if (restoreSpeed) restoreSpeed->Dismiss();
                    m_drive.CloseAfterScanFailure();
                    return abortWithEvidence("Hardware scan cleanup failed. Drive closed. Reopen it.");
                }
				if (observed.cancelled || cancelled()) return interrupted();
                if (check.OverLimit()) return stopForSpeed("Hardware",check);
                logSpeed("Hardware",check,localWindow ? " - matched at local CAV rate" :
                    check.Actual() ? "" : " - speed unverified",localWindow);
				if (observed.Qualified()) {
					hwC1PerSpeed[step]=observed.c1.average;
					hwSecondStagePerSpeed[step]=observed.secondStageTotal/observed.c1.MeasuredSeconds();
					hwSamplesPerSpeed[step]=static_cast<int>(observed.intervals.size());
				}
                if (hasLiteOnHwC1 && observed.acquisitionFinished &&
                    (observed.startup.secondStage || observed.secondStageTotal)) {
                    // Verify each speed independently, including the startup region.
                    // The original 25-second sweep remains the sole rate baseline.
                    QCheckResult scan;
                    scan.audioRanges={{scanFirst,window->second}};
                    scan.totalSectors=window->second-scanFirst+1;
                    scan.speed=observed.speed;
                    scan.startupCacheCleared=observed.cacheCleared;
                    scan.cuMeasured=observed.cuMeasured;
                    scan.probe.Capture(observations.probe);
                    for (const auto& row:observed.observations) {
                        scan.samples.push_back({row.lba,row.c1,row.secondStage,row.cu,0,row.sectors,0,row.requestedSectors});
                        scan.totalC2+=row.secondStage;
                        scan.totalCU+=row.cu;
                    }
                    const bool ok=RecheckC2(scan,bufferKB,medium,observations.probe,audioRanges,
                        static_cast<int>(Diagnostics::BalanceSpeedLimitKB(limitX)));
                    observed.recheck.Capture(scan,observations.locations);
                    if (!ok) {
                        if (!m_drive.IsOpen()) {
                            if (restoreSpeed) restoreSpeed->Dismiss();
                            return abortWithEvidence("C2 verification cleanup failed. Reopen the drive.");
                        }
                        if (scan.recheckSpeedStopped) {
                            m_drive.SpinDown();
                            return abortWithEvidence("C2 verification speed unavailable or above the mode limit.");
                        }
                        return abortWithEvidence("C2 verification interrupted or disc unavailable.");
                    }
                    if (observed.recheck.limited) hwSweepFailed=true;
                    // Do not restart vendor scans after an incomplete bounded recheck.
                    if (scan.c2RecheckAttempted && !scan.c2RecheckCompleted && !scan.unlocatedC2Windows) break;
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
            return cdSpeed.Actual()>0 && Diagnostics::BalanceSpeedsMatch(cdSpeed.Rates(),matchedRanges[baseline]);
        };
        int previousSamples=0;
        const bool started=cdSpeed.Begin(m_drive,speeds[baseline],stopped);
        if (localRate[baseline]) cdSpeed.radial.Lock(geometry[baseline]);
        if (started && cdSpeed.CanStart(matchedRanges[baseline],localRate[baseline],audioRanges)) {
            RunPioneerCdCheckMeasurement(disc, PioneerCdCheckScanMode::Quick,
                balanceCdCheck, "  CD Check", [&] {
                    if (stopped()) return false;
                    // Quick CD Check polls before the next window and after
                    // the final one. Only a completed window locates the head.
                    constexpr DWORD frameOffset=150;
                    if (localRate[baseline] && balanceCdCheck.validSamples>previousSamples &&
                        balanceCdCheck.lastFrame>=frameOffset) {
                        previousSamples=balanceCdCheck.validSamples;
                        cdSpeed.CaptureAt(m_drive,balanceCdCheck.lastFrame-frameOffset,audioRanges);
                    } else cdSpeed.Capture(m_drive);
                    if (stopped() || cdSpeed.OverLimit()) return false;
                    if (!localRate[baseline]) return baselineMatches();
                    if (!previousSamples) return cdSpeed.CanStart(matchedRanges[baseline],true,audioRanges);
                    return baselineMatches() || cdSpeed.CanContinue(&matchedRanges[baseline],true);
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
        else history.RecordSpeed("radial",speeds[baseline],cdSpeed.Rates());
		if (balanceCdCheck.cancelled ||
			InterruptHandler::Instance().IsInterrupted()) {
			m_drive.SpinDown();
			std::cout << "\n*** Balance check cancelled during CD Check cross-check ***\n";
			return false;
		}
	}

    restoreSpeed.reset();
    pioneerPureReadGuard.reset();
    doorLock.reset();
    if (!medium.Check(m_drive,observations.probe)) return abortWithEvidence("Cannot verify the original disc after measurement.");
    m_drive.SpinDown();
    if (stopped()) return interrupted();

	// ── Scoring: combine error signal, jitter, and scaling ──────────────

	std::vector<Diagnostics::BalanceSpeedSample> measurements;
	for (int s=0; s<NUM_SPEEDS; ++s) {
		measurements.push_back({speeds[s], actualSpeedX[s], validReadSamplesPerSpeed[s],
			profiles[s].scoredMs, profiles[s].jitterCV, stability[s].MeanRatio(), stability[s].count > 0,
			avgReadErrorSignalPerSpeed[s], hwC1PerSpeed[s], hwSecondStagePerSpeed[s], hwSamplesPerSpeed[s],
			hwPasses[s].ActualSpeed(),hwPasses[s].Qualified(),hwPasses[s].ComparableAt(actualSpeedX[s]),timingChecks[s],
            hardwarePeak[s],stability[s].SustainedDelay(),timingPeak[s],redundant[s]});
	}
    readEvidence.probePointers=observations.probe.pointers;
    readEvidence.hardwareCuTotal=observations.probe.liteOnCu;
    readEvidence.startupC2Total=observations.probe.liteOnC2;
    readEvidence.failedReads+=observations.PreparationFailures();
    readEvidence.mismatchSites=static_cast<int>(observations.mismatchSites.size());
    if (readEvidence.probePointers) observations.pointerSites.insert(observations.probe.lba);
    readEvidence.pointerSites=static_cast<int>(observations.pointerSites.size());
    for (const auto& pass:hwPasses)
        Diagnostics::AccumulateBalanceHardwareEvidence(readEvidence,pass,hasLiteOnHwC1);
    if (balanceCdCheck.validSamples>0)
        readEvidence.pioneerUncorrectableBytes=balanceCdCheck.worstC2Bytes;
	auto assessment = Diagnostics::AssessBalance(measurements, requestedSamples,
		minValidSamples, hasHwC1, hasPioneerHwC1,readEvidence);
    if (!assessment.available) return incomplete();
    if (mode==C2Mode::ErrorPointers) history.method+=" / MMC summary + pad + 294-byte bitmap";
    if (mode==C2Mode::ErrorBlock) history.method+=" / MMC 294-byte bitmap";
    if (observations.fallbackReads) history.method+=" / ErrorBlock retries";
    if (observations.summaryConflicts || observations.counterConflicts || observations.blockOnlyReads) history.method+=" / conflicting counters";
    history.method+=assessment.usingHwEcc ? " / hardware scoring" : " / read scoring";
    history.method+=" / balance scoring v8";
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
    if (hasHwC1) for (int i=0;i<NUM_SPEEDS;++i)
        if (!redundant[i] && !hwPasses[i].Qualified()) hwSweepFailed=true;
    const bool hardwareLimited=radialFault || observations.probe.HardwareWarning() || hwSweepFailed || hardwareMismatch || repeatedHardware || (isPioneerDrive && !hasPioneerHwC1);
    const bool limited=timingLimited || hardwareLimited;
    int stable=0;
    bool suggestedStable=false;
    for (int s=0;s<NUM_SPEEDS;++s) if (assessment.StableRow(s,problematic[s]))
    {
        stable=std::max(stable,actualSpeedX[s]);
        if (assessment.suggestedRow==s) suggestedStable=true;
    }
    if (limited || readEvidence.mismatchSites || observations.extraProblems || !suggestedStable) {
        if (assessment.recommendationAvailable)
            assessment.recommendationLimitation=fingerprint.ReadProblem() ? "fingerprint read failure or audio difference" :
                observations.probe.ReadWarning() ? "preliminary C2 evidence needs confirmation" :
                observations.TransportLimited() ? "read retries or conflicting C2 evidence" :
                hardwareMismatch ? "hardware and timing speeds differ" :
                radialFault ? "Pioneer CD Check requires independent verification" :
                hardwareLimited ? "hardware coverage or counter confidence limited" :
                higherBaseline ? "no verified baseline at or below 16x" :
                assessment.partial ? "timing speed or coverage unverified" :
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
	const int jitterScore = assessment.jitterScore, stabilityScore = assessment.stabilityScore;
	const int scalingScore = assessment.scalingScore;
	const bool stabilityAvailable = assessment.stabilityAvailable, usingHwEcc = assessment.usingHwEcc;
	const auto& speedFellBack = assessment.speedFellBack;
	const auto& eccFellBack = assessment.eccFellBack;

	// ── Report ──────────────────────────────────────────────────────────

	std::ostringstream report;
	report << "Disc layout: " << Diagnostics::ScanDiscIdentity(disc) << "\n";
    const int primaryFailures=std::accumulate(failedReadAttempts.begin(),failedReadAttempts.end(),0);
    const int primaryAttempts=std::accumulate(successfulC2Reads.begin(),successfulC2Reads.end(),primaryFailures);
    report<<"  Primary sweep: "<<requestedSamples<<" planned addresses per setting, "
          <<primaryAttempts<<" total read attempts.\n";
    if (hasHwC1) report << "Sample grid: 75 sectors, origin LBA " << audioRanges.front().first << "; ten seconds of startup audio before each target.\n";
	if (hasHwC1) report << "Hardware scan method: " << (hasPioneerHwC1 ? "Pioneer (0x3B/0x3C)" : m_drive.LiteOnScanMethodName()) << "\n";

    // The screen and the top of the saved report share the same concise result.
    std::ostringstream summary;
    const auto coverage=Diagnostics::ScoreCoverage(assessment,measurements,hasHwC1,hasReadCdC2);
    const bool showWider=assessment.haveFullScore && coverage.WiderVerified();
    auto listSpeeds=[&](const std::set<int>& values) {
        for (int speed:values) summary<<(speed==*values.begin() ? "" : ", ")<<speed<<"x";
    };
    summary<<"  Timing speeds: ";
    listSpeeds(coverage.timing);
    // The denominator includes every started pass, even when no timing
    // survived. Skipped duplicates and rejected requests had no sample grid.
    int validLocations=0,plannedLocations=0;
    for (int i=0;i<NUM_SPEEDS;++i) if (sampled[i]) {
        if (actualSpeedX[i]>0) validLocations+=validReadSamplesPerSpeed[i];
        plannedLocations+=requestedSamples;
    }
    summary<<"  |  "<<requestedSamples<<" sites per pass, spaced by radius"
           <<"\n  Timed site/speed pairs: "<<validLocations<<"/"<<plannedLocations;
    if (std::any_of(localRate.begin(),localRate.end(),[](bool value){return value;}))
        summary<<"  |  CAV speeds at outer audio radius";
    if (primaryFailures) summary<<"  |  Primary read failures: "<<primaryFailures<<"/"<<primaryAttempts;
    summary<<"\n";
    for (int i=0;i<NUM_SPEEDS;++i) if (!assessment.compared[i] && !redundant[i]) {
        summary<<"  Excluded "<<speeds[i]<<"x request: ";
        if (const auto drop=dropDescriptions.find(speeds[i]);drop!=dropDescriptions.end())
            summary<<drop->second<<" | "<<validReadSamplesPerSpeed[i]<<"/"<<requestedSamples<<" timed before drop";
        else if (!sampled[i]) summary<<"no pass started";
        else if (!actualSpeedX[i]) summary<<"speed unverified, 0/"<<requestedSamples<<" usable";
        else summary<<validReadSamplesPerSpeed[i]<<"/"<<requestedSamples<<" timed at ~"<<actualSpeedX[i]<<"x";
        summary<<"\n";
    }
    if (!readEvidence.speedDrops.empty())
        summary<<"  High-speed slowdowns: timing score "<<assessment.timingBase<<" -> "<<assessment.adjustedTiming<<"\n";
    summary<<"  Stability ";
    if (stabilityAvailable) summary<<stabilityScore;
    else summary<<"N/A";
    summary<<"   Scaling "<<scalingScore<<"   Jitter "<<jitterScore<<"   Limit before read deductions "<<assessment.primaryCap;
    if (showWider && assessment.widerCap!=assessment.primaryCap)
        summary<<" (wider "<<assessment.widerCap<<")";
    summary<<"\n";
    if (assessment.targetKeep<100) {
        const auto& pass=readEvidence.worstPass;
        summary<<"  Worst pass: "<<pass.failed<<"/"<<pass.attempted
               <<" reads failed ("<<readEvidence.worstPhase<<", request "<<readEvidence.worstRequest<<"x)";
        if (pass.failureBasis) summary<<" | scored against "<<pass.failureBasis<<" planned reads";
        summary<<"\n";
    }
    Diagnostics::PrintBalanceReadDeductions(summary,assessment,"Primary",assessment.primaryCap);
    if (showWider && assessment.widerCap!=assessment.primaryCap)
        Diagnostics::PrintBalanceReadDeductions(summary,assessment,"Wider",assessment.widerCap);
    int peak=-1;
    for (int i=0;i<NUM_SPEEDS;++i)
        if (assessment.compared[i] && stability[i].count>1 &&
            (peak<0 || measurements[i].sustainedDelay>measurements[peak].sustainedDelay)) peak=i;
    if (peak>=0 && measurements[peak].sustainedDelay>=0.005)
        summary<<"  Peak repeat delay (RMS): "<<std::fixed<<std::setprecision(1)
               <<100*measurements[peak].sustainedDelay<<"% at ~"<<actualSpeedX[peak]<<"x\n";
    summary<<"  Prepared audio comparisons: ";
    if (observations.comparisons)
        summary<<observations.comparisons-observations.differences<<"/"<<observations.comparisons<<" matched";
    else summary<<"unavailable";
    summary<<"  |  Sample C2 pointers: ";
    if (hasReadCdC2) summary<<readEvidence.readCdC2Total;
    else summary<<"unavailable";
    if (readEvidence.probePointers>0) summary<<"  |  Probe C2 pointers: "<<readEvidence.probePointers;
    summary<<"\n";
    const auto rawOnly=observations.mismatchSites.size()-observations.preparedMismatchSites.size();
    if (rawOnly)
        summary<<"  Audio differed outside prepared comparisons at "<<rawOnly
               <<(rawOnly==1 ? " additional LBA" : " additional LBAs")
               <<" (fingerprint, warm-up or unqualified reads).\n";
    if (readEvidence.readCdC2Total>0) {
        const auto& affected=readEvidence.worstPointers;
        summary<<"  C2 addresses: "<<readEvidence.pointerSites<<" distinct";
        if (affected.pointers) summary<<"  |  Peak "<<std::fixed<<std::setprecision(2)
            <<affected.PointersPerRead()<<" pointers/read at "<<readEvidence.pointerRequest<<"x requested";
        summary<<"  |  C2 limit "<<assessment.pointerCap<<"\n";
    }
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
    for (int i=0;i<NUM_SPEEDS;++i) {
        const auto& pass=hwPasses[i];
        pass.recheck.report.Print(summary,"  ",speeds[i]);
        if (pass.coverage.requested && !pass.coverage.Complete())
            summary<<"  [WARN] Hardware at request "<<speeds[i]<<"x: "<<pass.coverage.covered
                   <<"/"<<pass.coverage.requested<<" sectors confirmed.\n";
        if (hasLiteOnHwC1 && pass.Qualified() && pass.secondStageTotal>0)
            summary<<"  Hardware C2 corrections at ~"<<pass.ActualSpeed()<<"x: "<<pass.secondStageTotal
                   <<" in the target window.\n";
    }
    if (repeatedHardware)
        summary<<"  [WARN] A hardware speed is not distinct from an earlier pass. Its trend was excluded.\n";
    if (assessment.highestPoorC1>0)
        summary<<"  [WARN] High target C1: "<<std::fixed<<std::setprecision(2)<<assessment.highestPoorC1
               <<"/s at ~"<<assessment.poorC1Speed<<"x. Score limited to "<<assessment.poorC1Cap
               <<".\n";
    const char* primarySource=usingHwEcc ? "hardware" : hasReadCdC2 ? "READ CD" : "timing and read failures";
    if (radialFault)
        summary<<"  [WARN] Pioneer CD Check: "<<(balanceCdCheck.commandFault.empty() ?
            balanceCdCheck.failureReason : balanceCdCheck.commandFault)<<". Verify independently.\n";
    if (assessment.jitterScore==0)
        summary<<"  [WARN] Severe read-time variation between addresses limits speed advice.\n";
    if (assessment.partial) summary<<"  PARTIAL SPEED COVERAGE - excluded passes still count for observed slowdowns and read errors.\n";
    observations.Summary(report,limited);
    summary<<"  Timing checks: "<<(timingLimited?"LIMITED":"COMPLETE")
          <<"  |  Hardware checks: "<<(hardwareLimited?"LIMITED":hasHwC1?"COMPLETE":"NOT MEASURED")<<"\n";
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
    if (readEvidence.mismatchSites) summary<<"  [WARN] Audio bytes differed. Verify the rip independently.\n";
    if (observations.confirmedSpeeds && repeated)
        summary<<"  [WARN] Locations with repeated issues: "<<repeated<<"\n";
    if (drifted) summary<<"  [WARN] Retest changed by "<<std::fixed<<std::setprecision(1)
                       <<(*drift-1)*100<<"%. Timing may be unreliable.\n";
    if (balanceCdCheckAttempted && balanceCdCheck.reliable && !readEvidence.pioneerUncorrectableBytes)
        summary<<"  Pioneer CD Check: no uncorrectable bytes in "<<balanceCdCheck.validSamples<<" samples.\n";
    if (balanceCdCheckAttempted && !balanceCdCheck.reliable && !radialFault)
        summary<<"  Pioneer CD Check: unmeasured\n";
    Diagnostics::PrintBalanceRipRecommendation(summary,assessment,
        assessment.suggestedRow>=0 && localRate[assessment.suggestedRow]);
    if (balanceScore<75 && assessment.recommendationAvailable)
        summary<<"  Use secure extraction and verify the recovered audio.\n";
    summary<<"  Physical balance and rip accuracy remain unverified.\n";
    auto advice = BalanceAdvice(readEvidence, observations, history, hwPasses, hasLiteOnHwC1);
    if (advice.action == DiscAdvice::Action::None) {
        if (assessment.highestPoorC1 > 0) advice = DiscAdvice::CheckQuality;
        else if (limited || balanceScore < 75 || !assessment.recommendationAvailable)
            advice = DiscAdvice::Test("The balance scan could not establish reliable extraction conditions.");
        else advice = DiscAdvice::Clean;
    }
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
            if (redundant[s]) report << " (duplicate)";
            else if (!assessment.compared[s]) report << " (excluded)";
            report << '\n';
        }
        if (hasReadCdC2) {
            report << "  Failed reads are not clean zeros.\n"
                << "  Totals count repeated observations, not unique damaged bytes.\n"
                << "  Confirmation and retest C2 pointers: " << observations.extraC2 << " across "
                    << observations.extraPositive << " positive reads.\n"
                << "  READ CD pointers and hardware decoder counters are separate measurements.\n";
        }
        report << "  Balance signal includes timing penalties. Failed reads and audio mismatches reduce the score separately.\n";
    };
    std::vector<Diagnostics::HardwareSweepReportRow> hardwareRows;

	if (hasHwC1) {
		report << "--- Hardware observations (target totals by pass) ---\n";
		for (int s=0; s<NUM_SPEEDS; ++s) if (!redundant[s])
			hardwareRows.push_back({hwPasses[s],speeds[s],actualSpeedX[s],assessment.compared[s],
				assessment.primaryCompared[s] && (!assessment.primaryWithinAudioRange || measurements[s].HardwareInAudioRange()),
                speedFellBack[s] || eccFellBack[s]});
		Diagnostics::PrintHardwareSweepSummary(report,hardwareRows,hwSecondStageLabel);

        if (hasPioneerHwC1)
            report<<"  Pioneer E22 is diagnostic only. It does not affect scoring or advice.\n";
        if (!usingHwEcc)
            report<<"  Score basis: "<<(hasReadCdC2 ? "READ CD" : "timing and read failures only")<<"\n";
        report<<"\n";
    }
    PrintReadSignalReport();

    std::ostringstream timing;
    timing << "\n--- Read timing ---\n"
        << "  Request  Readback   Mean(ms)   Jitter(CV)  Stability  Delay(%)  Timed/plan    Failed\n";
    for (int s=0;s<NUM_SPEEDS;++s) {
        timing << std::right << std::setw(8) << (std::to_string(speeds[s])+"x")
            << std::setw(10) << (actualSpeedX[s]>0 ? "~"+std::to_string(actualSpeedX[s])+"x" : "--");
        if (validReadSamplesPerSpeed[s]>=2)
            timing << std::fixed << std::setprecision(1) << std::setw(11) << profiles[s].meanMs
                << std::setprecision(3) << std::setw(13) << profiles[s].jitterCV;
        else timing << std::setw(11) << "--" << std::setw(13) << "--";
        if (stability[s].count) timing << std::setprecision(2) << std::setw(11) << measurements[s].stabilityRatio;
        else timing << std::setw(11) << "--";
        if (stability[s].count > 1) timing << std::setprecision(1) << std::setw(10) << 100 * measurements[s].sustainedDelay;
        else timing << std::setw(10) << "--";
        timing << std::setw(12) << (std::to_string(validReadSamplesPerSpeed[s])+"/"+std::to_string(requestedSamples));
        timing << std::setw(10) << failedReadAttempts[s];
        if (redundant[s]) timing << " (duplicate)";
        else if (!assessment.compared[s]) timing << " (excluded)";
        else if (assessment.timingPenalty[s]>0) timing << " *";
        timing << '\n';
    }
    timing<<"  Mean uses raw trimmed fastest times. Stability averages slowest / fastest.\n"
          <<"  Delay is the RMS of 1 - fastest / slowest, omitting the largest per speed.\n";
    if (std::any_of(assessment.timingPenalty.begin(),assessment.timingPenalty.end(),[](int p){return p>0;}))
        timing<<"  * Limited speed gain or timing variation.\n";

    timing<<"\n--- Rotation and timing (estimated radius, not measured RPM) ---\n"
          <<"  RadiusMm estimates the head position. EndKBps is the raw readback after each site.\n"
          <<"  Grid radii are nominal. Timing correction rises smoothly from 80% to 85% explained variation.\n"
          <<"  Applied (%) controls how much of the fitted change is removed from mean time and jitter.\n"
          <<"  Request   Rate basis      Time profile    Raw CV   Scored CV   Scored ms   Fit (%)  Applied (%)  Model m/s\n";
    for (int s=0;s<NUM_SPEEDS;++s) if (validReadSamplesPerSpeed[s]>=2) {
        const auto& fit=profiles[s];
        timing<<std::right<<std::setw(8)<<(std::to_string(speeds[s])+"x")
              <<std::setw(15)<<(localRate[s] ? "CAV outer" : actualSpeedX[s] ? "Reported" : "Unverified")
              <<std::setw(18)<<fit.profile<<std::fixed<<std::setprecision(4)
              <<std::setw(10)<<fit.rawCV<<std::setw(12)<<fit.jitterCV<<std::setw(12)<<fit.scoredMs;
        if (fit.explained>0) timing<<std::setw(10)<<std::setprecision(1)<<100*fit.explained;
        else timing<<std::setw(10)<<"--";
        timing<<std::setw(13)<<std::setprecision(1)<<100*fit.correction;
        if (localRate[s]) timing<<std::setw(11)<<std::setprecision(2)
            <<Diagnostics::BalanceLocalRates::Velocity(geometry[s]);
        else timing<<std::setw(11)<<"--";
        if (redundant[s]) timing<<" (duplicate)";
        else if (!assessment.compared[s]) timing<<" (excluded)";
        timing<<"\n";
    }
    if (drift) timing<<"  Baseline retest: "<<ratios.size()<<" paired locations, "
        <<std::fixed<<std::setprecision(1)<<(*drift-1)*100<<"% median change\n";
    if (!retestIssue.empty()) timing<<"  Retest excluded - "<<retestIssue<<"\n";
    if (scalingScore<100)
        timing<<"  Drive limits and command overhead can reduce the speed gain.\n";

    // Keep grade colors out of the saved file. A strong timing score never
    // overrides problems with the audio or missing evidence.
    std::cout<<"\n  DISC BALANCE  |  Sampled read performance\n";
    const bool caution=limited || readEvidence.mismatchSites || observations.extraProblems ||
        !assessment.recommendationAvailable || assessment.firstC2WarningSpeed;
    std::string scoreRows;
    auto printScore=[&](const char* range,int score,const std::set<int>& measured,bool available,bool hardware,bool capped=false) {
        std::ostringstream row;
        row<<"  "<<std::left<<std::setw(17)<<range<<std::right;
        auto color=Console::Color::Yellow;
        if (!available) {
            row<<"N/A  |  no wider error coverage";
        } else {
            const char* grade=score>=75 ? (caution ? "REVIEW" : "GOOD") : score>=50 ? "FAIR" : "POOR";
            color=score<50 ? Console::Color::Red : (score<75 || caution) ? Console::Color::Yellow : Console::Color::Green;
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
    printScore(assessment.primaryWithinAudioRange ? "Primary score" : "Lower speeds",
        balanceScore,coverage.primaryErrors,true,usingHwEcc);
    if (assessment.haveFullScore)
        printScore("Wider range",balanceScoreFull,coverage.allErrors,showWider,assessment.fullUsingHwEcc,assessment.widerLimitedByPrimary);
    std::cout<<summary.str();
    advice.Print(std::cout, "  ");
    if (savedReport) {
        advice.Print(summary, "  ");
        std::ostringstream calculation;
        Diagnostics::PrintBalanceCalculation(calculation,assessment,showWider,observations.locations);
        report<<"\n--- Drive speed checks ---\n"<<speedLog.str();
        if (hasHwC1) {
            report << "\n--- Detailed hardware observations ---\n";
            Diagnostics::PrintHardwareSweepGroups(report,hardwareRows,hwSecondStageLabel);
            report << "\nRaw hardware samples (one row per observation):\n";
            report << "Pass,RequestedX,DriveReportedX,Region,ScanSample,LBA,CoveredSectors,C1," << hwSecondStageLabel
                << ",CU,ElapsedMilliseconds,Track,TrackTime\n";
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
                    report << ',' << pass.elapsedMs[i];
                    observations.locations.AppendCsv(report,sample.lba);
                    report << '\n';
                }
                for (size_t i=0;i<pass.recheck.samples.size();++i) {
                    const auto& sample=pass.recheck.samples[i];
                    report << step+1 << ',' << speeds[step] << ',';
                    if (pass.recheck.speedX) report << pass.recheck.speedX;
                    report << ",Verification," << i+1 << ',' << sample.lba << ',';
                    if (sample.measuredSectors) report << sample.measuredSectors;
                    report << ',' << sample.c1 << ',' << sample.c2 << ',' << sample.cu << ',' << sample.elapsedMs;
                    observations.locations.AppendCsv(report,sample.lba);
                    report << '\n';
                }
            }
        }
        if (!observations.commands.view().empty())
            report<<"\n--- Read command evidence ---\n"<<observations.commands.str();
        report<<"\n# Primary, retest and adaptive samples. Blank C2 means unavailable.\n"<<observations.details.str();
        *savedReport=scoreRows+summary.str()+calculation.str()+timing.str()+
            "\n--- Technical evidence ---\n"+report.str();
    }
	return true;
}
