#define NOMINMAX
#include "OpticalDrive.h"
#include "RecoveryRipWorkflow.h"
#include "C2Sampling.h"
#include "QualityScanPreparation.h"
#include "InterruptHandler.h"
#include "MenuHelpers.h"
#include <iostream>
#include <iomanip>
#include <chrono>
#include <algorithm>
#include <map>
#include <cstring>
#include <unordered_map>
#include <limits>

// ============================================================================
// Secure Rip Mode
// ============================================================================

bool OpticalDrive::ReadDiscSecure(DiscInfo& disc, const SecureRipConfig& config,
	SecureRipResult& result, std::function<void(int, int)> progress, const DiscInfo* cacheLayout) {

	// Lock the tray for the duration of the secure rip (auto-unlocked on return).
	disc.readLog.clear();
	RecoverySource source(m_drive, disc);
	DriveDoorLockGuard doorLock(m_drive);
	auto stopped = [&] { return source.Stopped() || g_interrupt.CheckEscapeKey(); };
	if (!source.Current()) return false;

	SecureRipConfig effectiveConfig = config;
	const bool singlePass = config.mode == SecureRipMode::Disabled &&
		config.maxPasses == 1 && config.requiredMatches == 1;
	effectiveConfig.cacheDefeat = config.mode > SecureRipMode::Disabled || disc.enableCacheDefeat;
	if (!disc.enableC2Detection) effectiveConfig.useC2 = false;

	// Apply the configured speed cap — higher speeds degrade read accuracy
	ScopedDriveSpeed restoreSpeed(m_drive);
	if (effectiveConfig.maxSpeed > 0) {
		m_drive.SetSpeed(effectiveConfig.maxSpeed);
	}

	// EXPERIMENTAL (opt-in via OPTISCAN_DRIVE_READ_RETRY): cap the drive's internal
	// read-retry count so it surfaces read errors/C2 to the host quickly instead of
	// grinding through firmware re-reads — letting this engine's multi-pass and
	// byte-consensus recovery do the work. Snapshotted and restored on return.
	const bool tuneRetry = (effectiveConfig.driveReadRetryOverride >= 0);
	ReadErrorRecoveryGuard errRecoveryGuard(m_drive, effectiveConfig.driveReadRetryOverride,
		tuneRetry);
	if (tuneRetry) {
		if (errRecoveryGuard.honored()) {
			if (errRecoveryGuard.originalRetry() == effectiveConfig.driveReadRetryOverride)
				std::cout << "  [experimental] Drive read-retry count already "
					<< effectiveConfig.driveReadRetryOverride << ".\n";
			else
				std::cout << "  [experimental] Drive read-retry count set to "
					<< effectiveConfig.driveReadRetryOverride
					<< " (was " << errRecoveryGuard.originalRetry()
					<< "); will be restored after the rip.\n";
		}
		else if (errRecoveryGuard.applied()) {
			std::cout << "  [experimental] Requested drive read-retry "
				<< effectiveConfig.driveReadRetryOverride
				<< ", but the drive reports " << errRecoveryGuard.effectiveRetry()
				<< " (clamped/ignored).\n";
		}
		else {
			std::cout << "  [experimental] Drive did not accept a read-retry override "
				<< "(Read Error Recovery page 0x01 unavailable on this drive).\n";
		}
	}

	uint64_t total64 = 0;
	for (size_t i = 0; i < disc.tracks.size(); i++) {
		if (disc.selectedSession > 0 && disc.tracks[i].session != disc.selectedSession) continue;
		DWORD start = (disc.pregapMode == PregapMode::Skip) ? disc.tracks[i].startLBA : disc.tracks[i].pregapLBA;
		if (disc.tracks[i].endLBA < start) {
			std::cerr << "Error: Invalid track read range for track "
				<< disc.tracks[i].trackNumber << "\n";
			return false;
		}
		uint64_t count = static_cast<uint64_t>(disc.tracks[i].endLBA) - start + 1;
		if (count > std::numeric_limits<DWORD>::max() - total64) {
			std::cerr << "Error: Disc read range is too large\n";
			return false;
		}
		total64 += count;
	}
	if (!total64 || total64 > INT_MAX) return false;
	DWORD total = static_cast<DWORD>(total64);
	long long verifiedPassTotal = 0;
	int verifiedPassCount = 0;

	result = SecureRipResult{};
	result.totalSectors = static_cast<int>(total);

	try {
		disc.rawSectors.clear();
		disc.rawSectors.reserve(total);
	}
	catch (const std::bad_alloc&) {
		std::cerr << "Error: Not enough memory\n";
		return false;
	}

	disc.errorCount = 0;
	disc.badSectors.clear();
	disc.missingSubchannelSectors = 0;

	// Initialize log with configuration
	auto& log = result.log;
	log.modeName = (effectiveConfig.mode == SecureRipMode::Fast) ? "Fast" :
		(effectiveConfig.mode == SecureRipMode::Standard) ? "Standard" :
		(effectiveConfig.mode == SecureRipMode::Paranoid) ? "Paranoid" : "Custom";
	log.minPasses = effectiveConfig.minPasses;
	log.maxPasses = effectiveConfig.maxPasses;
	log.requiredMatches = effectiveConfig.requiredMatches;
	log.useC2 = effectiveConfig.useC2;
	log.cacheDefeat = effectiveConfig.cacheDefeat;
	log.totalSectors = static_cast<int>(total);

	bool logToFile = (disc.loggingOutput == LogOutput::File || disc.loggingOutput == LogOutput::Both);
	if (logToFile) {
		disc.readLog.reserve(total);
		log.entries.reserve(total);
	}

	if (singlePass) std::cout << "  Single pass with retry on error\n";
	else std::cout << "  Secure rip: " << effectiveConfig.minPasses << "-" << effectiveConfig.maxPasses
		<< " passes, require " << effectiveConfig.requiredMatches << " matches\n";
	std::cout << "  Cache defeat: " << (effectiveConfig.cacheDefeat ? "ENABLED" : "DISABLED") << "\n";
	std::cout << "  C2-guided: " << (effectiveConfig.useC2 ? "YES" : "NO") << "\n";
	std::cout << "  (Press ESC or Ctrl+C to cancel)\n" << std::flush;

	if (progress) progress(0, total);

	auto overallStart = std::chrono::steady_clock::now();

	// ========================================================================
	// PHASE 1: Fast first pass — read everything, hash each sector
	// ========================================================================
	struct SectorState {
		size_t index;
		int sectorSize;
		uint32_t hash;
		int matchCount;
		bool isAudio;
		int track;
		bool captured; // complete transport, including P-W if requested
	};

	std::vector<DWORD> rereadLBAs;
	std::map<DWORD, SectorState> sectorStates;

	auto phase1Start = std::chrono::steady_clock::now();
	SecureRipPhaseStats phase1Stats{ 1, 0, 0, 0, 0.0, 0.0 };
	double phase1TotalReadTime = 0.0;

	DWORD cur = 0;
	for (size_t i = 0; i < disc.tracks.size(); i++) {
		auto& t = disc.tracks[i];
		if (disc.selectedSession > 0 && t.session != disc.selectedSession) continue;
		DWORD start = (disc.pregapMode == PregapMode::Skip) ? t.startLBA : t.pregapLBA;
		int sectorSize = disc.includeSubchannel ? RAW_SECTOR_SIZE : AUDIO_SECTOR_SIZE;

		for (DWORD lba = start;; lba++) {
			if (stopped() || (cur % 256 == 0 && !source.Current())) {
				return false;
			}

			std::vector<BYTE> sec(sectorSize, 0);
			int c2Errors = 0;
			bool ok = false;

			auto sectorStart = std::chrono::steady_clock::now();

			if (t.isAudio && effectiveConfig.useC2) {
				BYTE* subPtr = (sectorSize > AUDIO_SECTOR_SIZE) ? sec.data() + AUDIO_SECTOR_SIZE : nullptr;
				ok = m_drive.ReadCheckedC2(lba, sec.data(), subPtr, c2Errors);
			}
			else if (t.isAudio) {
				if (sectorSize > AUDIO_SECTOR_SIZE)
					ok = m_drive.ReadSector(lba, sec.data(), sec.data() + AUDIO_SECTOR_SIZE);
				else
					ok = m_drive.ReadSectorAudioOnly(lba, sec.data());
			}
			else {
				ok = disc.includeSubchannel
					? m_drive.ReadDataSectorWithSubchannel(
						lba, sec.data(), sec.data() + AUDIO_SECTOR_SIZE)
					: m_drive.ReadDataSector(lba, sec.data());
			}

			double readTimeMs = std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - sectorStart).count();
			if (source.Stopped()) return false;
			if (!ok) std::fill(sec.begin(), sec.end(), BYTE{});
			phase1TotalReadTime += readTimeMs;

			size_t idx = disc.rawSectors.size();
			uint32_t hash = ok ? HashSector(sec.data(), AUDIO_SECTOR_SIZE) : 0;
			disc.rawSectors.push_back(std::move(sec));

			const bool phase1Trusted = ok && !c2Errors &&
				(t.isAudio || ValidateRawDataSector(disc.rawSectors[idx].data(), lba).valid);
			sectorStates[lba] = { idx, sectorSize, hash, phase1Trusted ? 1 : 0,
				t.isAudio, t.trackNumber, ok };

			phase1Stats.sectorsProcessed++;

			bool verified = false;
			if (!phase1Trusted) {
				rereadLBAs.push_back(lba);
				log.totalC2Errors += c2Errors;
			}
			else if (!t.isAudio) {
				result.secureSectors++;
				result.singlePassSectors++;
				phase1Stats.sectorsVerified++;
				verified = true;
				verifiedPassTotal++;
				verifiedPassCount++;
			}
			else if (singlePass) {
				++result.singlePassSectors; // accepted without independent verification
			}
			else {
				rereadLBAs.push_back(lba);
			}

			if (logToFile) {
				disc.readLog.emplace_back(lba, t.trackNumber, readTimeMs);
				log.entries.push_back({ lba, t.trackNumber, 1, 1, phase1Trusted ? 1 : 0,
					c2Errors, readTimeMs, verified, hash });
			}

			cur++;
			if (progress) progress(cur, total);
			if (lba == t.endLBA) break;
		}
	}

	phase1Stats.durationSeconds = std::chrono::duration<double>(
		std::chrono::steady_clock::now() - phase1Start).count();
	phase1Stats.avgReadTimeMs = phase1Stats.sectorsProcessed > 0
		? phase1TotalReadTime / phase1Stats.sectorsProcessed : 0.0;
	phase1Stats.sectorsFailed = static_cast<int>(rereadLBAs.size());
	log.phaseStats.push_back(phase1Stats);

	if (!source.Current()) return false;
	if (rereadLBAs.empty()) {
		log.totalVerified = result.secureSectors;
		log.totalDurationSeconds = phase1Stats.durationSeconds;
		result.securityConfidence = 100.0 * result.secureSectors / total;
		result.qualityAssessment = singlePass ? "Single pass" : "Excellent";
		std::cout << (singlePass ? "\n  Single pass complete.\n" : "\n  All sectors verified.\n");
		return true;
	}

	std::sort(rereadLBAs.begin(), rereadLBAs.end());

	// PHASE 2: prepare disjoint audio outside each batch before counting
	// another vote. Accurate Stream describes positioning, not caching.
	DiscRot::AudioRanges programs;
	const bool needCache = effectiveConfig.cacheDefeat && std::any_of(rereadLBAs.begin(),
		rereadLBAs.end(), [&](DWORD at) { return sectorStates.at(at).isAudio; });
	const int bufferKB = needCache ? Diagnostics::QualityScanBufferKB(m_drive) : 0;
	const bool canPrepare = bufferKB > 0 && C2Sampling::Programs(cacheLayout ? *cacheLayout : disc, programs) && !programs.empty();
	auto readBlock = [&](DWORD at, DWORD count, BYTE* bytes) {
		C2ReadTrace trace;
		return !stopped() && m_drive.ReadSectorsAudioOnly(at, count, bytes, &trace) &&
			(!trace.attempts || trace.Usable(0)) && !stopped();
	};
	if (needCache && !canPrepare)
		std::cout << "  Cache preparation unavailable. Audio cannot be independently confirmed.\n";
	// ========================================================================
	std::vector<DWORD> stillUnverified;
	int maxSweeps = effectiveConfig.maxPasses - 1;
	int totalPhase2Verified = 0;
	auto phase2Start = std::chrono::steady_clock::now();
	double phase2TotalReadTime = 0.0;
	int phase2TotalProcessed = 0;
	int unprepared = 0;

	// A later disagreement starts a new streak, but a single outlier
	// must not replace multiple earlier matches if recovery then fails.
	// Allocate a second sector only for actual disagreements.
	struct EarlierRead {
		int matches = 0;
		std::vector<BYTE> bytes;
	};
	std::map<DWORD, EarlierRead> earlier;
	auto restoreStronger = [&](DWORD lba, SectorState& state) {
		auto prior = earlier.find(lba);
		if (prior == earlier.end()) return;
		if (prior->second.matches > state.matchCount) {
			auto& bytes = disc.rawSectors[state.index];
			bytes.swap(prior->second.bytes);
			state.matchCount = prior->second.matches;
			state.hash = HashSector(bytes.data(), AUDIO_SECTOR_SIZE);
		}
		earlier.erase(prior);
	};

	// Track consecutive C2 failures per sector to fast-track unrecoverable ones
	std::unordered_map<DWORD, int> consecutiveC2Failures;
	std::vector<DWORD> phase3Pending;  // Fast-tracked sectors waiting for Phase 3

	for (int sweep = 0; sweep < maxSweeps && !rereadLBAs.empty(); sweep++) {
		std::cout << "\n  Phase 2 sweep " << (sweep + 1) << "/" << maxSweeps << ": "
			<< rereadLBAs.size() << " sectors\n";

		ProgressIndicator sweepProgress;
		sweepProgress.SetLabel("  Verify");
		sweepProgress.Start();

		int sweepTotal = static_cast<int>(rereadLBAs.size());
		int sweepCur = 0;
		stillUnverified.clear();

		// Reusable read buffer — avoids per-sector heap allocation
		std::vector<BYTE> buf;

		size_t batchEnd = 0;
		bool ready = false;
		for (size_t pos = 0; pos < rereadLBAs.size(); ++pos) {
			const DWORD lba = rereadLBAs[pos];
			if (stopped() || (pos % 256 == 0 && !source.Current())) {
				sweepProgress.Finish(false, sweepTotal);
				return false;
			}

			auto& state = sectorStates[lba];
			if (state.isAudio && needCache) {
				if (pos >= batchEnd) {
					DiscRot::RereadBatch batch(rereadLBAs, pos, programs, bufferKB, 16384);
					batchEnd = pos + batch.count;
					ready = canPrepare && batch.Prepare(readBlock, stopped);
					if (!source.Current()) return false;
				}
				if (!ready) {
					// Do not flood per-sector rescue with clean audio that just
					// lacks independent evidence. Still retry damaged transfers.
					if (!state.matchCount) {
						phase3Pending.push_back(lba);
					} else {
						restoreStronger(lba, state);
						SecureSectorResult pending{};
						pending.lba = lba;
						pending.matchingPasses = state.matchCount;
						pending.totalPasses = sweep + 1;
						pending.finalHash = state.hash;
						result.problemSectors.push_back(pending);
						++result.unsecureSectors;
						++unprepared;
					}
					sweepProgress.Update(++sweepCur, sweepTotal);
					continue;
				}
			}
			buf.assign(state.sectorSize, 0);

			bool ok = false;
			int c2Errors = 0;

			auto sectorStart = std::chrono::steady_clock::now();

			if (state.isAudio && effectiveConfig.useC2) {
				BYTE* subPtr = (state.sectorSize > AUDIO_SECTOR_SIZE) ? buf.data() + AUDIO_SECTOR_SIZE : nullptr;
				ok = m_drive.ReadCheckedC2(lba, buf.data(), subPtr, c2Errors);
			}
			else if (state.isAudio) {
				if (state.sectorSize > AUDIO_SECTOR_SIZE)
					ok = m_drive.ReadSector(lba, buf.data(), buf.data() + AUDIO_SECTOR_SIZE);
				else
					ok = m_drive.ReadSectorAudioOnly(lba, buf.data());
			}
			else {
				ok = disc.includeSubchannel
					? m_drive.ReadDataSectorWithSubchannel(
						lba, buf.data(), buf.data() + AUDIO_SECTOR_SIZE)
					: m_drive.ReadDataSector(lba, buf.data());
			}

			double readTimeMs = std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - sectorStart).count();
			phase2TotalReadTime += readTimeMs;
			phase2TotalProcessed++;

			if (source.Stopped()) return false;
			const bool cleanRead = ok && !c2Errors && (state.isAudio ||
				ValidateRawDataSector(buf.data(), lba).valid);
			if (!cleanRead) {
				consecutiveC2Failures[lba]++;
			}
			else {
				consecutiveC2Failures[lba] = 0;
			}

			if (c2Errors > 0) log.totalC2Errors += c2Errors;

			bool verified = false;
			if (cleanRead) {
				uint32_t sweepHash = HashSector(buf.data(), AUDIO_SECTOR_SIZE);
				if (sweepHash == state.hash && state.matchCount &&
					std::memcmp(buf.data(), disc.rawSectors[state.index].data(), AUDIO_SECTOR_SIZE) == 0) {
					state.matchCount++;
				}
				else {
					if (state.matchCount > 1) {
						auto& prior = earlier[lba];
						if (state.matchCount > prior.matches)
							prior = {state.matchCount, disc.rawSectors[state.index]};
					}
					// First clean read (or a changed value) becomes the baseline.
					state.hash = sweepHash;
					state.captured = true;
					state.matchCount = 1;
					memcpy(disc.rawSectors[state.index].data(), buf.data(), state.sectorSize);
				}

				int totalPasses = sweep + 2;
				if (!state.isAudio || (state.matchCount >= std::max(2, effectiveConfig.requiredMatches) &&
					totalPasses >= effectiveConfig.minPasses)) {
					result.secureSectors++;
					result.multiPassSectors++;
					earlier.erase(lba);
					totalPhase2Verified++;
					verified = true;
					verifiedPassTotal += totalPasses;
					verifiedPassCount++;
					if (totalPasses > result.maxPassesRequired)
						result.maxPassesRequired = totalPasses;
				}
				else {
					stillUnverified.push_back(lba);
				}
			}
			else {
				// Retain only complete transfers. A dirty read never contributes a vote.
				if (ok && !state.captured) {
					memcpy(disc.rawSectors[state.index].data(), buf.data(), state.sectorSize);
					state.hash = HashSector(buf.data(), AUDIO_SECTOR_SIZE);
					state.captured = true;
				}
				stillUnverified.push_back(lba);
			}

			if (logToFile) {
				log.entries.push_back({ lba, state.track, 2, sweep + 2,
					state.matchCount, c2Errors, readTimeMs, verified, state.hash });
			}

			sweepProgress.Update(++sweepCur, sweepTotal);
		}

		sweepProgress.Finish(true, sweepTotal);
		if (!source.Current()) return false;
		rereadLBAs = std::move(stillUnverified);

		// Remove sectors that have failed on every sweep so far —
		// they will never verify in Phase 2 and should go straight
		// to Phase 3 per-sector rescue instead of wasting more sweeps.
		constexpr int MAX_CONSECUTIVE_SWEEP_FAILURES = 3;
		if (sweep >= MAX_CONSECUTIVE_SWEEP_FAILURES - 1) {
			std::vector<DWORD> worthRetrying;
			for (DWORD lba : rereadLBAs) {
				if (consecutiveC2Failures[lba] >= MAX_CONSECUTIVE_SWEEP_FAILURES) {
					phase3Pending.push_back(lba);
				}
				else {
					worthRetrying.push_back(lba);
				}
			}
			if (!phase3Pending.empty() && worthRetrying.size() < rereadLBAs.size()) {
				int skipped = static_cast<int>(rereadLBAs.size() - worthRetrying.size());
				std::cout << "  " << skipped << " sector(s) fast-tracked to Phase 3 (persistent C2 errors)\n";
			}
			rereadLBAs = std::move(worthRetrying);
			// If nothing is worth retrying, stop sweeping
			if (rereadLBAs.empty()) break;
		}
	}
	if (unprepared)
		std::cout << "  " << unprepared << " sector(s) unconfirmed because cache preparation failed.\n";
	SecureRipPhaseStats phase2Stats{ 2, phase2TotalProcessed,
		totalPhase2Verified,
		static_cast<int>(rereadLBAs.size() + phase3Pending.size()) + unprepared,
		std::chrono::duration<double>(std::chrono::steady_clock::now() - phase2Start).count(),
		phase2TotalProcessed > 0 ? phase2TotalReadTime / phase2TotalProcessed : 0.0 };
	log.phaseStats.push_back(phase2Stats);

	// Merge fast-tracked sectors back for Phase 3
	rereadLBAs.insert(rereadLBAs.end(), phase3Pending.begin(), phase3Pending.end());
	std::sort(rereadLBAs.begin(), rereadLBAs.end());

	// ========================================================================
	// PHASE 3: Per-sector rescue for truly stubborn sectors
	// ========================================================================
	if (!rereadLBAs.empty()) {
		std::cout << "\n  Phase 3: " << rereadLBAs.size()
			<< " stubborn sectors - per-sector verification\n";

		// ── Byte-level consensus rescue setup ───────────────────────────────
		// The residue that whole-sector hash consensus could not secure is
		// handed to the recovery-rip engine (RescueSectorConsensus): aligned
		// per-byte majority voting with the drive's C2 bitmap as a tie-break.
		// This is the only path that performs true byte-level C2-guided repair.
		RecoveryRipConfig recCfg;
		recCfg.maxPasses        = std::max(effectiveConfig.maxPasses, 8);
		recCfg.quorum           = std::max(2, effectiveConfig.requiredMatches);
		recCfg.maxJitterSamples = 16;
		recCfg.useC2TieBreak    = effectiveConfig.useC2 && effectiveConfig.c2Guided;
		recCfg.cacheDefeat = effectiveConfig.cacheDefeat;
		recCfg.maxSpeed         = effectiveConfig.maxSpeed;

		// Skip the (expensive) windowed rescue when the stubborn set is so large
		// that the cause is systemic — a rejected read form or a digitally-silent
		// disc — rather than localized media damage, where re-reads cannot help.
		bool escalateToConsensus = !singlePass && (rereadLBAs.size() * 2 < total);
		if (!singlePass && !escalateToConsensus) {
			std::cout << "  (Byte-level rescue skipped - too many stubborn sectors; "
				"likely a read-form/silence issue, not media damage)\n";
		}

		bool c2TieBreak = false;
		if (escalateToConsensus && recCfg.useC2TieBreak &&
			std::any_of(rereadLBAs.begin(), rereadLBAs.end(),
				[&](DWORD at) { return sectorStates.at(at).isAudio; })) {
			const auto check = ValidateC2Accuracy(disc, true);
			if (check.status == C2Validation::Status::Aborted || g_interrupt.IsInterrupted()) return false;
			c2TieBreak = check.advisory;
			std::cout << (c2TieBreak ? "  C2 used for tied votes only.\n" : "  Using pure consensus.\n");
		}

		ProgressIndicator phase3Progress;
		phase3Progress.SetLabel("  Rescue");
		phase3Progress.Start();

		auto phase3Start = std::chrono::steady_clock::now();
		SecureRipPhaseStats phase3Stats{ 3, 0, 0, 0, 0.0, 0.0 };
		double phase3TotalReadTime = 0.0;

		int phase3Total = static_cast<int>(rereadLBAs.size());
		int phase3Cur = 0;

		for (DWORD lba : rereadLBAs) {
			if (stopped() || (phase3Cur % 64 == 0 && !source.Current())) {
				phase3Progress.Finish(false, phase3Total);
				return false;
			}

			auto& state = sectorStates[lba];

			auto sectorStart = std::chrono::steady_clock::now();

			restoreStronger(lba, state);
			auto& retained = disc.rawSectors[state.index];
			auto prepare = [&] {
				return canPrepare && DiscRot::EvictAudioCache(lba, programs, bufferKB, readBlock, stopped);
			};
			SecureSectorResult secResult{};
			secResult.lba = lba;
			// One clean earlier read is still usable when every retry fails.
			// Keep its P-W even if audio-only consensus later wins.
			{
				std::vector<BYTE> candidate(state.sectorSize);
				const bool captured = ReadSectorSecure(lba, candidate.data(), state.sectorSize,
					state.isAudio, effectiveConfig, secResult, prepare);
				if (source.Stopped()) return false;
				if (captured && (secResult.isSecure || !state.captured ||
					secResult.matchingPasses > state.matchCount)) {
					retained.swap(candidate);
					state.captured = true;
					state.matchCount = secResult.matchingPasses;
				}
			}
			secResult.matchingPasses = state.matchCount;
			++phase3Stats.sectorsProcessed;
			if (disc.includeSubchannel && !state.captured) ++disc.missingSubchannelSectors;
			bool ok = state.captured && (state.isAudio || secResult.isSecure);

			bool rescuedFull = false, rescuedPartial = false;
			int rescuePasses = 0;
			if (escalateToConsensus && state.isAudio && !secResult.isSecure) {
				std::array<BYTE, AUDIO_SECTOR_SIZE> candidate{};
				RecoverySectorResult rr{};
				rr.lba = lba;
				rr.track = state.track;
				RescueSectorConsensus(lba, candidate.data(), recCfg, disc.leadOutLBA,
					c2TieBreak, rr, 0, prepare);
				if (source.Stopped()) return false;
				rescuePasses = rr.passesUsed;
				secResult.bytesTotal = rr.totalBytes;
				result.maxPassesRequired = std::max(result.maxPassesRequired, rescuePasses);
				rescuedFull = rr.status == RecoverySectorStatus::Recovered;
				rescuedPartial = rr.status == RecoverySectorStatus::Partial &&
					(!ok || (rr.confirmedBytes > 0 && rr.passesUsed > state.matchCount));
				if (rescuedFull || rescuedPartial) {
					std::copy(candidate.begin(), candidate.end(), retained.begin());
					ok = true;
					secResult.isSecure = rescuedFull;
					secResult.bytesConfirmed = rr.confirmedBytes;
					secResult.c2DisputedBytes = rr.c2FlaggedBytes;
					if (rr.c2FlaggedBytes > 0) {
						result.c2DisputedBytes += rr.c2FlaggedBytes;
						++result.c2DisputedSectors;
					}
					if (rescuedPartial) result.unconfirmedBytes += rr.totalBytes - rr.confirmedBytes;
				}
			}
			// Only whole-sector votes for the selected bytes count as matches.
			if (rescuedFull || rescuedPartial) secResult.matchingPasses = 0;
			secResult.finalHash = HashSector(retained.data(), AUDIO_SECTOR_SIZE);

			double readTimeMs = std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - sectorStart).count();
			phase3TotalReadTime += readTimeMs;

			if (secResult.isSecure) {
				result.secureSectors++;
				result.multiPassSectors++;
				phase3Stats.sectorsVerified++;
				verifiedPassTotal += secResult.totalPasses + rescuePasses;
				verifiedPassCount++;
				if (rescuedFull) result.byteRecoveredSectors++;
			}
			else {
				result.unsecureSectors++;
				result.problemSectors.push_back(secResult);
				phase3Stats.sectorsFailed++;
				if (rescuedPartial) result.partialSectors++;
			}

			if (!ok) {
				disc.errorCount++;
				disc.badSectors.push_back(lba);
			}

			if (secResult.passesRequired > result.maxPassesRequired)
				result.maxPassesRequired = secResult.passesRequired;

			if (logToFile) {
				SecureRipLogEntry entry{ lba, state.track, 3, secResult.totalPasses,
					secResult.matchingPasses, secResult.c2ErrorPasses,
					readTimeMs, secResult.isSecure, secResult.finalHash };
				entry.rescuePasses = rescuePasses;
				entry.bytesConfirmed = secResult.bytesConfirmed;
				entry.c2DisputedBytes = secResult.c2DisputedBytes;
				log.entries.push_back(entry);
			}

			phase3Progress.Update(++phase3Cur, phase3Total);
		}

		phase3Stats.durationSeconds = std::chrono::duration<double>(
			std::chrono::steady_clock::now() - phase3Start).count();
		phase3Stats.avgReadTimeMs = phase3Stats.sectorsProcessed > 0
			? phase3TotalReadTime / phase3Stats.sectorsProcessed : 0.0;
		log.phaseStats.push_back(phase3Stats);

		phase3Progress.Finish(true, phase3Total);
	}

	log.totalVerified = result.secureSectors;
	log.totalUnsecure = result.unsecureSectors;
	log.totalDurationSeconds = std::chrono::duration<double>(
		std::chrono::steady_clock::now() - overallStart).count();

	result.securityConfidence = total > 0 ? static_cast<double>(result.secureSectors) / total * 100.0 : 0;

	result.averagePassesRequired = verifiedPassCount > 0
		? static_cast<int>(std::round(static_cast<double>(verifiedPassTotal) / verifiedPassCount))
		: 1;

	result.qualityAssessment = singlePass ? "Single pass" :
		result.securityConfidence >= 99.9 ? "Excellent" :
		result.securityConfidence >= 99.0 ? "Good" :
		result.securityConfidence >= 95.0 ? "Acceptable" : "Poor";

	if (!singlePass)
		std::cout << "\n  Secure: " << result.secureSectors << "/" << result.totalSectors
			<< " (" << std::fixed << std::setprecision(1) << result.securityConfidence << "%)\n";

	if (result.byteRecoveredSectors > 0 || result.partialSectors > 0) {
		std::cout << "  Byte-level rescue: " << result.byteRecoveredSectors
			<< " recovered, " << result.partialSectors << " partial";
		if (result.c2DisputedBytes > 0)
			std::cout << " (" << result.c2DisputedBytes << " C2-disputed byte(s) kept)";
		std::cout << "\n";
	}

	return source.Current();
}
