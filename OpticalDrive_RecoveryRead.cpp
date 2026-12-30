// ============================================================================
// OpticalDrive_RecoveryRead.cpp - Drive-independent C2 recovery rip
//
// A separate read engine from the secure rip. It does not trust the drive's
// C2 pointers as ground truth; instead it rebuilds each hard sector from the
// statistical agreement of many re-reads:
//
//   Phase 0  Check for evidence supporting advisory C2 tie-breaking.
//   Phase 1  Verify baseline audio against independent sequential sweeps.
//   Phase 2  Consensus rescue     — per problem sector: read an overlapping
//                                 window many times, align each window against
//                                 a reference frame to defeat re-read jitter,
//                                 then majority-vote every byte position.
//
// See RecoveryTypes.h for the rationale and the hard limit (a sample that is
// stably misread on every pass cannot be recovered from audio reads alone).
// ============================================================================
#define NOMINMAX
#include "OpticalDrive.h"
#include "BuildInfo.h"
#include "CopyQRecovery.h"
#include "C2Sampling.h"
#include "RecoveryRipWorkflow.h"
#include "QualityScanPreparation.h"
#include "RecoveryCheckpoint.h"
#include "InterruptHandler.h"
#include "MenuHelpers.h"
#include "WorkflowChecks.h"
#include <iostream>
#include <fstream>
#include <filesystem>
#include <iomanip>
#include <chrono>
#include <algorithm>
#include <array>
#include <map>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace {

constexpr int kFrameBytes = 4;   // one stereo 16-bit sample pair

// Sum-of-absolute-differences alignment. Returns the byte delta (a multiple of
// kFrameBytes) within [-shiftNeg, +shiftPos] that best lines up the candidate
// window slice (window + centerOffset + delta, A bytes) with `reference`.
// A lower SAD means a better match; the early-out keeps the search cheap.
//
// Shifts are tried center-outward (0, ±4, ±8, …) and ties are kept by the
// strict "<" below, so the SMALLEST shift wins when several score equally. That
// matters for silent/periodic audio (pregaps, fades) where every shift matches
// perfectly — without it the search would lock onto the largest offset and both
// inflate the jitter stat and misalign the sparse real samples.
int BestAlignDelta(const BYTE* window, int centerOffset, const BYTE* reference,
	int A, int shiftNeg, int shiftPos) {
	long bestScore = LONG_MAX;
	int bestDelta = 0;
	const int maxMag = std::max(shiftNeg, shiftPos);

	auto eval = [&](int d) {
		if (d < -shiftNeg || d > shiftPos) return;
		const BYTE* p = window + centerOffset + d;
		long score = 0;
		for (int k = 0; k < A; k++) {
			int diff = static_cast<int>(p[k]) - static_cast<int>(reference[k]);
			score += (diff < 0) ? -diff : diff;
			if (score >= bestScore) return;   // cannot win — abandon this shift
		}
		if (score < bestScore) {
			bestScore = score;
			bestDelta = d;
		}
	};

	eval(0);
	for (int mag = kFrameBytes; mag <= maxMag; mag += kFrameBytes) {
		eval(-mag);
		eval(mag);
	}
	return bestDelta;
}

// One translated audio sector occupies one or two physical sectors. Keep
// only the required extent for fingerprint probes, then add optional margins
// when reading jitter windows. A large offset may move the whole extent.
struct AudioExtent {
	DWORD first;
	DWORD count;
	int within;
};

std::optional<AudioExtent> TranslatedSector(DWORD lba, int samples, DWORD start, DWORD end) {
	constexpr int A = AUDIO_SECTOR_SIZE;
	const int64_t byte = int64_t{lba} * A + int64_t{samples} * kFrameBytes;
	if (byte < int64_t{start} * A || byte + A > (int64_t{end} + 1) * A) return {};
	const int within = static_cast<int>(byte % A);
	return AudioExtent{static_cast<DWORD>(byte / A), within ? 2u : 1u, within};
}

bool ReadCanonicalAudioFingerprintSample(ScsiDrive& drive,
	const TrackInfo& track, int driveOffsetSamples,
	DWORD probeLba, std::vector<BYTE>& sample) {
	const auto extent = TranslatedSector(probeLba, driveOffsetSamples, track.startLBA, track.endLBA);
	if (!extent) return false;
	std::array<BYTE, AUDIO_SECTOR_SIZE * 2> window{};
	auto read = [&] {
		return !drive.MonitoredReadStopped() &&
			drive.ReadSectorsAudioOnly(extent->first, extent->count, window.data()) &&
			!drive.MonitoredReadStopped();
	};
	if (!read()) return false;
	const auto begin = window.begin() + extent->within;
	sample.assign(begin, begin + AUDIO_SECTOR_SIZE);
	return read() && std::equal(sample.begin(), sample.end(), begin);
}

bool CalculateRecoveryContentFingerprint(ScsiDrive& drive,
	const DiscInfo& disc, uint64_t expected, uint64_t& fingerprint) {
	// Keep the original midpoint scheme first. Try reproducible alternate
	// positions when a sample is damaged. Revisit those same plans on resume
	// even when a different drive can now read the original midpoint.
	int best = 0;
	for (unsigned quarter : {2u, 1u, 3u}) {
		uint64_t hash = 1469598103934665603ull;
		auto mixByte = [&](BYTE value) {
			hash ^= value;
			hash *= 1099511628211ull;
		};
		auto mixValue = [&](uint64_t value) {
			for (int i = 0; i < 8; ++i)
				mixByte(static_cast<BYTE>((value >> (i * 8)) & 0xFF));
		};

		bool missed = false;
		int sampled = 0;
		for (const auto& track : disc.tracks) {
			if (disc.selectedSession > 0 &&
				track.session != disc.selectedSession) continue;
			if (sampled >= 3) break;

			if (drive.MonitoredReadStopped()) return false;
			if (track.endLBA < track.startLBA) continue;
			const DWORD probeLba = track.startLBA + static_cast<DWORD>(
				uint64_t{track.endLBA - track.startLBA} * quarter / 4);
			std::vector<BYTE> sample;
			if (track.isAudio) {
				if (!ReadCanonicalAudioFingerprintSample(
					drive, track, disc.driveOffset, probeLba, sample)) {
					missed = true;
					continue;
				}
			} else {
				sample.resize(AUDIO_SECTOR_SIZE);
				std::vector<BYTE> other(AUDIO_SECTOR_SIZE);
				if (!drive.ReadDataSector(probeLba, sample.data()) || drive.MonitoredReadStopped() ||
					!drive.ReadDataSector(probeLba, other.data()) || sample != other) {
					missed = true;
					continue;
				}
			}

			mixValue(static_cast<uint64_t>(track.trackNumber));
			mixValue(probeLba);
			for (BYTE value : sample) mixByte(value);
			sampled++;
		}

		if (!sampled) continue;
		mixValue(static_cast<uint64_t>(sampled));
		if (sampled > best || hash == expected) {
			fingerprint = hash;
			best = sampled;
		}
		if (hash == expected || (!expected && (!missed || sampled == 3))) break;
	}
	return best > 0 && !drive.MonitoredReadStopped();
}

}  // namespace

// ── Per-sector consensus rescue ─────────────────────────────────────────────
bool OpticalDrive::RescueSectorConsensus(DWORD lba, BYTE* audioOut,
	const RecoveryRipConfig& cfg, DWORD maxLBA, bool c2TieBreak,
	RecoverySectorResult& sr, int coordinateOffsetSamples, const std::function<bool()>& prepareReread) {

	const int A = AUDIO_SECTOR_SIZE;
	const int maxShift = std::clamp(cfg.maxJitterSamples, 0, 2 * A / kFrameBytes) * kFrameBytes;

	// Translate the target before adding optional jitter margins. Never trim
	// a sector containing required samples when an unrelated neighbour fails.
	const auto extent = TranslatedSector(lba, coordinateOffsetSamples, 0, maxLBA ? maxLBA - 1 : MAXDWORD);
	if (!extent) {
		sr.status = RecoverySectorStatus::Unrecovered;
		return false;
	}
	const auto [first, required, within] = *extent;
	const DWORD before = std::min<DWORD>(first, 2);
	const DWORD after = maxLBA ? std::min<DWORD>(maxLBA - first - required, 2) : 2;
	std::vector<BYTE> window((before + required + after) * A);
	struct Pass {
		std::vector<BYTE> bytes;
		int left, right;
		const BYTE* Center() const { return bytes.data() + left; }
		std::array<BYTE, C2_ERROR_SIZE> flags{};
		bool c2Opinion = false;
	};
	struct Votes {
		std::map<BYTE, int> tally, cleanTally;
		int c2Opinions = 0, c2Bad = 0;
	};
	std::vector<Votes> votes(A);
	std::vector<BYTE> reference;
	std::vector<Pass> initial;
	int passesUsed = 0;
	int maxJit = 0;
	auto align = [&](const Pass& p, const BYTE* target) {
		return BestAlignDelta(p.bytes.data(), p.left, target, A, p.left, p.right);
	};
	auto vote = [&](const Pass& p) {
		const int delta = align(p, reference.data());
		maxJit = std::max(maxJit, std::abs(delta));
		const BYTE* aligned = p.Center() + delta;
		// Vote each byte. Consensus is PRIMARY: the value with the most agreeing
		// reads across ALL passes wins. C2 only breaks a tie between values that
		// are equally agreed — among those it prefers the one more reads
		// considered clean. A byte is confirmed once its winning value reaches
		// the quorum of agreeing reads. Stop early once every byte is confirmed.
		int confirmed = 0;
		int c2Flagged = 0;
		for (int i = 0; i < A; i++) {
			auto& v = votes[i];
			auto& tally = v.tally;
			auto& cleanTally = v.cleanTally;
			++tally[aligned[i]];
			if (!delta && p.c2Opinion) {
				++v.c2Opinions;
				if (!C2Sampling::Flagged(p.flags.data(), i)) ++cleanTally[aligned[i]];
				else ++v.c2Bad;
			}
			const int c2Opinions = v.c2Opinions, c2Bad = v.c2Bad;

			int topCount = 0;
			for (const auto& kv : tally)
				topCount = std::max(topCount, kv.second);

			// Among values tied at topCount, prefer the highest C2-clean count
			// (ties beyond that fall to the lowest byte value, deterministically).
			BYTE topVal = 0;
			int bestClean = -1;
			for (const auto& kv : tally) {
				if (kv.second != topCount) continue;
				auto it = cleanTally.find(kv.first);
				int cleanCnt = (it != cleanTally.end()) ? it->second : 0;
				if (cleanCnt > bestClean) { bestClean = cleanCnt; topVal = kv.first; }
			}

			audioOut[i] = topVal;
			bool isConfirmed = WorkflowChecks::HasUniqueQuorum(tally, std::max(2, cfg.quorum));
			if (isConfirmed) confirmed++;
			// Annotate: consensus accepted this byte, but C2 flagged it bad on a
			// majority of its verdicts. The drive disputes a value we kept.
			if (isConfirmed && c2Opinions > 0 && c2Bad * 2 > c2Opinions)
				c2Flagged++;
		}

		sr.confirmedBytes = confirmed;
		sr.c2FlaggedBytes = c2Flagged;
	};

	auto startVoting = [&] {
		// The most central of the first three observations is robust to a
		// single mis-seek. Score nominal centers before shifting any votes.
		int best = INT_MAX;
		for (const auto& candidate : initial) {
			int distance = 0;
			for (const auto& p : initial)
				distance += std::abs(align(p, candidate.Center()));
			if (distance < best) {
				best = distance;
				reference.assign(candidate.Center(), candidate.Center() + A);
			}
		}
		for (const auto& p : initial) vote(p);
		initial.clear();
	};

	for (int pass = 0; pass < cfg.maxPasses; ++pass) {
		if (m_drive.MonitoredReadStopped() || g_interrupt.CheckEscapeKey()) break;
		if (cfg.cacheDefeat && passesUsed &&
			!(prepareReread ? prepareReread() : DefeatDriveCache(lba, maxLBA))) break;

		// Retain whichever side still supplies a usable margin. The final
		// attempt is exactly the physical extent of the translated sector.
		bool read = false;
		Pass p{};
		for (DWORD trim = 0; trim <= before + after && !read; ++trim) {
			for (DWORD leftTrim = 0; leftTrim <= std::min(trim, before); ++leftTrim) {
				if (trim - leftTrim > after) continue;
				if (m_drive.MonitoredReadStopped()) return false;
				const DWORD left = before - leftTrim;
				const DWORD count = before + required + after - trim;
				if (!m_drive.ReadSectorsAudioOnly(first - left, count, window.data())) continue;
				const int center = static_cast<int>(left) * A + within;
				p.left = std::min(maxShift, center);
				p.right = std::min(maxShift, static_cast<int>(count) * A - center - A);
				p.bytes.assign(window.begin() + center - p.left, window.begin() + center + A + p.right);
				read = true;
				break;
			}
		}
		if (!read) continue;
		++passesUsed;
		// Only an identical nominal transfer may provide a C2 opinion.
		// The vote above discards that opinion if alignment shifts the bytes.
		if (c2TieBreak && !coordinateOffsetSamples && !m_drive.MonitoredReadStopped()) {
			std::array<BYTE, AUDIO_SECTOR_SIZE> tmp{};
			int errors = 0;
			p.c2Opinion = m_drive.ReadCheckedC2(lba, tmp.data(), nullptr, errors, p.flags.data()) &&
				std::equal(tmp.begin(), tmp.end(), p.Center());
		}
		if (reference.empty()) {
			initial.push_back(std::move(p));
			if (initial.size() < 3) continue;
			startVoting();
		} else vote(p);
		if (sr.confirmedBytes == A) break;
	}
	if (!initial.empty()) startVoting();

	sr.lba = lba;
	sr.passesUsed = passesUsed;
	sr.totalBytes = A;
	sr.maxJitterSamples = maxJit / kFrameBytes;

	if (!passesUsed) {
		sr.confirmedBytes = 0;
		sr.status = RecoverySectorStatus::Unrecovered;
		std::memset(audioOut, 0, A);   // nothing readable — leave silence
		return false;
	}
	sr.status = (sr.confirmedBytes == A)
		? RecoverySectorStatus::Recovered
		: RecoverySectorStatus::Partial;
	return true;
}

// ── Whole-disc recovery rip ─────────────────────────────────────────────────
bool OpticalDrive::ReadDiscRecovery(DiscInfo& disc, const RecoveryRipConfig& config,
	RecoveryRipResult& result, std::function<void(int, int)> progress,
	const std::wstring& checkpointBasePath, RecoveryCheckpoint* retainedCheckpoint) {

	// Lock the tray for the duration of the recovery rip (auto-unlocked on return).
	RecoverySource source(m_drive, disc);
	DriveDoorLockGuard doorLock(m_drive);
	auto stopped = [&] { return source.Stopped(); };
	if (!source.Current()) return false;
	ScopedDriveSpeed restoreSpeed(m_drive);

	if (config.maxSpeed > 0) m_drive.SetSpeed(config.maxSpeed);

	uint64_t total64 = 0;
	uint64_t audioSectors = 0;
	for (const auto& t : disc.tracks) {
		if (disc.selectedSession > 0 && t.session != disc.selectedSession) continue;
		DWORD start = (disc.pregapMode == PregapMode::Skip) ? t.startLBA : t.pregapLBA;
		if (t.endLBA < start) {
			std::cerr << "Error: Invalid track read range for track "
				<< t.trackNumber << "\n";
			return false;
		}
		uint64_t count = static_cast<uint64_t>(t.endLBA) - start + 1;
		if (count > std::numeric_limits<DWORD>::max() - total64) {
			std::cerr << "Error: Disc read range is too large\n";
			return false;
		}
		total64 += count;
		if (t.isAudio) audioSectors += count;
	}
    if (total64 == 0 || total64 > INT_MAX) {
        std::cerr << "Error: No representable recovery range selected\n";
        return false;
    }
    DWORD total = static_cast<DWORD>(total64);

	result = RecoveryRipResult{};
	result.totalSectors = static_cast<int>(total);

	try {
		disc.rawSectors.clear();
		disc.rawSectors.resize(total);
	}
	catch (const std::bad_alloc&) {
		std::cerr << "Error: Not enough memory\n";
		return false;
	}
	disc.errorCount = 0;
	disc.badSectors.clear();
	disc.missingSubchannelSectors = 0;

    // The workflow keeps the same checkpoint open through Q recovery.
    RecoveryCheckpoint localCheckpoint;
    auto& checkpoint = retainedCheckpoint ? *retainedCheckpoint : localCheckpoint;
	int coordinateOffsetSamples = 0;
	if (!checkpointBasePath.empty()) {
		uint64_t contentFingerprint = 0;
		std::cout << "  Establishing content identity for safe resume... "
			<< std::flush;
		const auto expected = RecoveryCheckpoint::ExpectedFingerprint(checkpointBasePath, disc, total);
		if (!CalculateRecoveryContentFingerprint(m_drive, disc, expected, contentFingerprint) ||
			!source.Current()) {
			std::cout << "failed\n";
			std::cerr << "Error: Could not read a stable content sample; "
				"automatic checkpoint resume is unsafe\n";
			return false;
		}
		std::cout << "done\n";

		std::string vendor, model;
		m_drive.GetDriveInfo(vendor, model);
		std::string currentDrive = vendor;
		if (!currentDrive.empty() && !model.empty()) currentDrive += " ";
		currentDrive += model;
		if (!source.Current() || !checkpoint.Open(checkpointBasePath, disc, total,
			currentDrive, disc.driveOffset, contentFingerprint)) {
			std::cerr << "Error: Could not create recovery checkpoint sidecars\n";
			return false;
		}
		if (checkpoint.PreservedInvalidFiles()) {
			std::cout << "  Existing incompatible or corrupt checkpoint was "
				"preserved with an .invalid suffix.\n";
		}
		if (checkpoint.WasResumed() && checkpoint.LoadedSectorCount() > 0) {
			const int currentDriveOffset = disc.driveOffset;
			result.resumedFromCheckpoint = true;
			result.resumedSectors = checkpoint.LoadedSectorCount();
			result.checkpointSourceDrive = checkpoint.ReferenceDrive();
			coordinateOffsetSamples =
				currentDriveOffset - checkpoint.ReferenceDriveOffset();
			// The checkpoint payload is stored in the first drive's uncorrected
			// coordinate system. New reads are translated into that frame, so
			// final whole-image correction must use the reference drive offset.
			disc.driveOffset = checkpoint.ReferenceDriveOffset();
			std::cout << "  Resuming " << result.resumedSectors
				<< " sector(s) from checkpoint";
			if (!checkpoint.ReferenceDrive().empty())
				std::cout << " (" << checkpoint.ReferenceDrive() << ")";
			std::cout << "\n";
			if (coordinateOffsetSamples != 0)
				std::cout << "  Cross-drive coordinate translation: "
					<< coordinateOffsetSamples << " sample(s)\n";
		}
	}

	auto overallStart = std::chrono::steady_clock::now();

	// No validation result authorizes single-read audio. Positive evidence
	// only permits a matching bitmap to break a tie during rescue.
	bool c2TieBreak = false;
	bool c2Baseline = false;
	if (!source.Current()) return false;
	if (config.useC2TieBreak && disc.enableC2Detection && !coordinateOffsetSamples) {
		const auto check = ValidateC2Accuracy(disc, true);
		if (check.status == C2Validation::Status::Aborted || stopped()) return false;
		c2TieBreak = check.advisory;
		c2Baseline = check.Completed();
	}
	std::cout << (c2TieBreak ? "  C2 used for tied votes only.\n" : "  Using pure consensus.\n");
	result.c2TieBreakActive = c2TieBreak;

	std::cout << "  Recovery: up to " << config.maxPasses << " passes, quorum "
		<< config.quorum << ", jitter window +/-" << config.maxJitterSamples
		<< " samples\n";
	std::cout << "  (Press ESC or Ctrl+C to cancel)\n" << std::flush;

	// ── Phase 1: baseline sweep ─────────────────────────────────────────────
	// Keep the index into rawSectors for verification and in-place rescue.
	const int quorum = std::max(2, config.quorum);
	struct Problem {
		size_t index;
		DWORD lba;
		int track;
		bool isAudio;
		bool subchannelValid;
		bool dataRead = false;
	};
	std::vector<Problem> problems, pending;
	long long confirmedTotal = 0;

	DWORD cur = 0;
	if (progress) progress(0, total);

	for (const auto& t : disc.tracks) {
		if (disc.selectedSession > 0 && t.session != disc.selectedSession) continue;
		DWORD start = (disc.pregapMode == PregapMode::Skip) ? t.startLBA : t.pregapLBA;
		int sectorSize = disc.includeSubchannel ? RAW_SECTOR_SIZE : AUDIO_SECTOR_SIZE;

		if (t.endLBA < start) {
			std::cerr << "Error: Invalid track read range for track "
				<< t.trackNumber << "\n";
			return false;
		}

		for (DWORD lba = start;; lba++) {
			if (stopped() || (cur % 256 == 0 && !source.Current())) return false;

			std::vector<BYTE> sec(sectorSize, 0);
			const size_t idx = cur;
			RecoveryCheckpointEntry checkpointEntry;
			bool loaded = checkpoint.IsOpen() &&
				checkpoint.ReadSector(idx, sec, checkpointEntry) &&
				checkpointEntry.lba == lba &&
				checkpointEntry.track == t.trackNumber &&
				checkpointEntry.isAudio == t.isAudio;

			if (loaded) {
				disc.rawSectors[idx] = std::move(sec);
				const bool subchannelComplete =
					!disc.includeSubchannel || checkpointEntry.subchannelValid;
				// Revalidate even a legacy "clean" data sector. A completed
				// transport command alone says nothing about the sector integrity.
				const bool verified = t.isAudio
					? checkpointEntry.confirmedBytes == AUDIO_SECTOR_SIZE && checkpointEntry.passesUsed >= quorum
					: ValidateRawDataSector(disc.rawSectors[idx].data(), lba).valid;
				if (checkpointEntry.status == CheckpointSectorStatus::Clean && subchannelComplete && verified) {
					if (t.isAudio) ++result.verifiedAudio;
					else ++result.cleanFirstPass;
				}
				else if (checkpointEntry.status == CheckpointSectorStatus::Recovered &&
					subchannelComplete && verified) {
					result.recovered++;
					if (t.isAudio) confirmedTotal += AUDIO_SECTOR_SIZE;
					RecoverySectorResult resumed;
					resumed.lba = lba;
					resumed.track = t.trackNumber;
					resumed.status = RecoverySectorStatus::Recovered;
					resumed.passesUsed = checkpointEntry.passesUsed;
					resumed.confirmedBytes = checkpointEntry.confirmedBytes;
					resumed.totalBytes = AUDIO_SECTOR_SIZE;
					resumed.maxJitterSamples = checkpointEntry.maxJitterSamples;
					resumed.c2FlaggedBytes = checkpointEntry.c2FlaggedBytes;
					if (resumed.c2FlaggedBytes > 0) {
						result.c2DisputedBytes += resumed.c2FlaggedBytes;
						result.c2DisputedSectors++;
					}
					result.sectorResults.push_back(resumed);
				}
				else if (checkpointEntry.status == CheckpointSectorStatus::Clean && t.isAudio &&
					subchannelComplete && !coordinateOffsetSamples) {
					pending.push_back({idx, lba, t.trackNumber, true, true});
				}
				else {
					problems.push_back({ idx, lba, t.trackNumber, t.isAudio,
						checkpointEntry.subchannelValid, !t.isAudio &&
						checkpointEntry.status != CheckpointSectorStatus::Unrecovered &&
						checkpointEntry.status != CheckpointSectorStatus::Baseline });
				}
				cur++;
				if (progress) progress(cur, total);
				if (lba == t.endLBA) break;
				continue;
			}

			int c2Errors = 0;
			bool ok = false;

			if (t.isAudio && coordinateOffsetSamples != 0) {
				// A wider rescue read will translate this sector into the
				// checkpoint drive's sample coordinate system.
				ok = false;
			}
			else if (t.isAudio && c2Baseline) {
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

			disc.rawSectors[idx] = std::move(sec);

			// A data transfer can be marked clean immediately. Check the
			// insertion again before persisting that decision.
			if (stopped() || (!t.isAudio && !source.Current())) return false;
			const bool validData = !t.isAudio && ok && ValidateRawDataSector(disc.rawSectors[idx].data(), lba).valid;
			if (t.isAudio) {
				auto& queue = ok && !c2Errors ? pending : problems;
				queue.push_back({idx, lba, t.trackNumber, true, !disc.includeSubchannel || ok});
			}
			else if (!validData) {
				problems.push_back({idx, lba, t.trackNumber, false, ok, ok});
			}
			else {
				result.cleanFirstPass++;
			}

			if (checkpoint.IsOpen()) {
				RecoveryCheckpointEntry entry;
				entry.lba = lba;
				entry.track = t.trackNumber;
				entry.isAudio = t.isAudio;
				entry.subchannelValid = !disc.includeSubchannel || ok;
				entry.status = CheckpointSectorStatus::Baseline;
				if (!t.isAudio && ok)
					entry.status = validData ? CheckpointSectorStatus::Clean : CheckpointSectorStatus::Partial;
				if (!checkpoint.WriteSector(idx, disc.rawSectors[idx], entry))
					return false;
				if ((cur % 75) == 0 && !checkpoint.Flush()) return false;
			}

			cur++;
			if (progress) progress(cur, total);
			if (lba == t.endLBA) break;
		}
	}

	// Verify large groups in sequential blocks. A full-sector match across
	// the configured quorum is the unanimous special case of byte voting.
	// Any disagreement, missing block or unavailable preparation falls back
	// to the aligned rescue below. Never overwrite P-W with audio-only data.
	if (!source.Current()) return false;
	DiscRot::AudioRanges programs;
	const int bufferKB = config.cacheDefeat && audioSectors ? Diagnostics::QualityScanBufferKB(m_drive) : 0;
	const bool canPrepare = !config.cacheDefeat ||
		(bufferKB && C2Sampling::Programs(disc, programs) && !programs.empty());
	auto readBlock = [&](DWORD at, DWORD count, BYTE* data) {
		C2ReadTrace trace;
		return !stopped() && m_drive.ReadSectorsAudioOnly(at, count, data, &trace) &&
			(!trace.attempts || trace.Usable(0)) && !stopped();
	};
	if (!pending.empty()) {
		std::vector<DWORD> sites;
		sites.reserve(pending.size());
		for (const auto& p : pending) sites.push_back(p.lba);
		std::array<BYTE, 24 * AUDIO_SECTOR_SIZE> block{};
		ProgressIndicator verify;
		verify.SetLabel("  Verify audio");
		verify.Start();
		for (size_t begin = 0; begin < pending.size();) {
			if (stopped()) return false;
			// Stream directly against the saved image. One preparation per
			// large group avoids flushing the cache for every 256 sectors.
			constexpr size_t maxGroup = 16384;
			DiscRot::RereadBatch batch(sites, begin, programs, bufferKB, maxGroup);
			const size_t end = begin + batch.count;
			std::vector<bool> matched(batch.count, canPrepare && quorum <= config.maxPasses);
			for (int pass = 1; canPrepare && quorum <= config.maxPasses && pass < quorum; ++pass) {
				if (config.cacheDefeat && !batch.Prepare(readBlock, stopped)) {
					std::fill(matched.begin(), matched.end(), false);
					break;
				}
				for (size_t i = begin; i < end;) {
					if (stopped()) return false;
					DWORD n = 1;
					while (n < 24 && i + n < end && sites[i + n] == sites[i] + n) ++n;
					const bool ok = readBlock(sites[i], n, block.data());
					for (DWORD j = 0; j < n; ++j) {
						const auto& saved = disc.rawSectors[pending[i + j].index];
						if (!ok || std::memcmp(saved.data(), block.data() + j * AUDIO_SECTOR_SIZE, AUDIO_SECTOR_SIZE))
							matched[i + j - begin] = false;
					}
					i += n;
					if (i % 96 < n) {
						const size_t done = begin + (batch.count * (pass - 1) + i - begin) / (quorum - 1);
						verify.Update(static_cast<int>(done), static_cast<int>(pending.size()));
					}
				}
			}
			if (!source.Current()) return false;
			for (size_t i = begin; i < end; ++i) {
				if (stopped()) return false;
				const auto& p = pending[i];
				if (!matched[i - begin]) {
					problems.push_back(p);
					continue;
				}
				++result.verifiedAudio;
				if (checkpoint.IsOpen() && !checkpoint.ConfirmAudio(p.index, quorum)) return false;
			}
			if (checkpoint.IsOpen() && !checkpoint.Flush()) return false;
			begin = end;
			verify.Update(static_cast<int>(end), static_cast<int>(pending.size()));
		}
		verify.Finish(true);
	}
	if (!source.Current()) return false;
	result.problemSectors = static_cast<int>(problems.size()) + result.recovered;

	if (problems.empty()) {
		if (checkpoint.IsOpen() && !checkpoint.Flush()) return false;
		result.confidence = audioSectors ? 100.0 : 0.0;
		result.assessment = result.resumedFromCheckpoint
			? "Complete - resumed sectors verified"
			: "Complete - all audio verified by matching reads";
		result.durationSeconds = std::chrono::duration<double>(
			std::chrono::steady_clock::now() - overallStart).count();
		std::cout << "\n  Read " << result.totalSectors << " sectors";
		if (result.recovered > 0)
			std::cout << " (" << result.recovered << " recovered from checkpoint)";
		else
			std::cout << " — no main-channel recovery needed";
		std::cout << "\n";
		return true;
	}

	// ── Phase 2: consensus rescue ───────────────────────────────────────────
	std::cout << "\n  Phase 2: " << problems.size()
		<< " problem sector(s) — consensus rescue\n";

	ProgressIndicator rescueProgress;
	rescueProgress.SetLabel("  Recover");
	rescueProgress.Start();

	int rescueCur = 0;
	int rescueTotal = static_cast<int>(problems.size());

	for (const auto& pr : problems) {
		if (!source.Current()) {
			rescueProgress.Finish(false, rescueTotal);
			return false;
		}

		BYTE* audio = disc.rawSectors[pr.index].data();
		RecoverySectorResult sr;
		sr.lba = pr.lba;
		sr.track = pr.track;
		sr.totalBytes = AUDIO_SECTOR_SIZE;
		bool subchannelValid = !disc.includeSubchannel || pr.subchannelValid;

		const auto* prior = checkpoint.EntryAt(pr.index);
		if (pr.isAudio) {
			// A partial sector may lack only P-W. Keep its independent PCM
			// evidence and never replace it with a weaker rescue attempt.
			const bool confirmed = prior && prior->status != CheckpointSectorStatus::Unrecovered &&
				prior->status != CheckpointSectorStatus::Baseline && prior->confirmedBytes == AUDIO_SECTOR_SIZE &&
				prior->passesUsed >= quorum;
			std::array<BYTE, AUDIO_SECTOR_SIZE> candidate{};
			if (!confirmed) {
				auto prepare = [&] {
					return canPrepare && DiscRot::EvictAudioCache(pr.lba, programs, bufferKB, readBlock, stopped);
				};
				RescueSectorConsensus(pr.lba, candidate.data(), config, disc.leadOutLBA,
					c2TieBreak, sr, coordinateOffsetSamples, prepare);
				if (!source.Current()) return false;
			}
			if (confirmed || (prior && prior->status == CheckpointSectorStatus::Partial &&
				prior->confirmedBytes < AUDIO_SECTOR_SIZE && prior->confirmedBytes >= sr.confirmedBytes)) {
				sr.passesUsed = prior->passesUsed;
				sr.confirmedBytes = prior->confirmedBytes;
				sr.maxJitterSamples = prior->maxJitterSamples;
				sr.c2FlaggedBytes = prior->c2FlaggedBytes;
				sr.status = confirmed ? RecoverySectorStatus::Recovered : RecoverySectorStatus::Partial;
			} else if (sr.status != RecoverySectorStatus::Unrecovered) {
				std::copy(candidate.begin(), candidate.end(), audio);
			}
		} else {
			// Validate each raw sector against its physical address and mode.
			// Main-channel and P-W reads can succeed independently.
			bool captured = pr.dataRead;
			bool valid = captured && ValidateRawDataSector(audio, pr.lba).valid;
			std::array<BYTE, RAW_SECTOR_SIZE> data{};
			for (int retry = 0; retry < 4 && (!valid || !subchannelValid); ++retry) {
				if (config.cacheDefeat && retry) DefeatDriveCache(pr.lba, disc.leadOutLBA);
				if (stopped()) return false;
				++sr.passesUsed;
				bool got = false;
				if (!subchannelValid) {
					got = m_drive.ReadDataSectorWithSubchannel(pr.lba, data.data(),
						data.data() + AUDIO_SECTOR_SIZE);
					if (!source.Current()) return false;
					if (got) {
						CopyQRecovery::MergeSubchannel(pr.lba, audio + AUDIO_SECTOR_SIZE,
							data.data() + AUDIO_SECTOR_SIZE);
						subchannelValid = true;
					}
				}
				if (!valid && !got) {
					got = m_drive.ReadDataSector(pr.lba, data.data());
					if (!source.Current()) return false;
				}
				if (got && !valid) {
					valid = ValidateRawDataSector(data.data(), pr.lba).valid;
					if (valid || !captured) std::copy_n(data.begin(), AUDIO_SECTOR_SIZE, audio);
					captured = true;
				}
			}
			sr.confirmedBytes = valid ? AUDIO_SECTOR_SIZE : 0;
			sr.status = valid ? RecoverySectorStatus::Recovered :
				captured ? RecoverySectorStatus::Partial : RecoverySectorStatus::Unrecovered;
		}

		if (pr.isAudio && !subchannelValid) {
			std::array<BYTE, AUDIO_SECTOR_SIZE> ignoredAudio{};
			std::array<BYTE, SUBCHANNEL_SIZE> fresh{};
			for (int retry = 0; retry < 3 && !subchannelValid; ++retry) {
				if (config.cacheDefeat && retry) DefeatDriveCache(pr.lba, disc.leadOutLBA);
				if (stopped()) return false;
				subchannelValid = m_drive.ReadSector(pr.lba, ignoredAudio.data(), fresh.data());
				if (!source.Current()) return false;
				if (subchannelValid)
					CopyQRecovery::MergeSubchannel(pr.lba, audio + AUDIO_SECTOR_SIZE, fresh.data());
			}
		}
		if (!subchannelValid) {
			++disc.missingSubchannelSectors;
			++result.subchannelFailures;
			if (sr.status == RecoverySectorStatus::Recovered) sr.status = RecoverySectorStatus::Partial;
		}

		switch (sr.status) {
		case RecoverySectorStatus::Recovered:   result.recovered++;   break;
		case RecoverySectorStatus::Partial:     result.partial++;     break;
		default:
			result.unrecovered++;
			disc.errorCount++;
			disc.badSectors.push_back(pr.lba);
			break;
		}

		if (pr.isAudio) confirmedTotal += sr.confirmedBytes;
		if (sr.c2FlaggedBytes > 0) {
			result.c2DisputedBytes += sr.c2FlaggedBytes;
			result.c2DisputedSectors++;
		}
		result.sectorResults.push_back(sr);

		if (checkpoint.IsOpen()) {
			// Preserve Q evidence and repairs across either kind of retry.
			RecoveryCheckpointEntry entry = prior ? *prior : RecoveryCheckpointEntry{};
			entry.lba = pr.lba;
			entry.track = pr.track;
			entry.isAudio = pr.isAudio;
			entry.subchannelValid = subchannelValid;
			entry.passesUsed = sr.passesUsed;
			entry.confirmedBytes = sr.confirmedBytes;
			entry.maxJitterSamples = sr.maxJitterSamples;
			entry.c2FlaggedBytes = sr.c2FlaggedBytes;
			switch (sr.status) {
			case RecoverySectorStatus::Recovered:
				entry.status = CheckpointSectorStatus::Recovered; break;
			case RecoverySectorStatus::Partial:
				entry.status = CheckpointSectorStatus::Partial; break;
			default:
				entry.status = CheckpointSectorStatus::Unrecovered; break;
			}
			if (!checkpoint.WriteSector(pr.index, disc.rawSectors[pr.index], entry))
				return false;
			if ((rescueCur % 25) == 0 && !checkpoint.Flush()) return false;
		}

		rescueProgress.Update(++rescueCur, rescueTotal);
	}
	rescueProgress.Finish(true, rescueTotal);
	if (!source.Current() || (checkpoint.IsOpen() && !checkpoint.Flush())) return false;

	// ── Summary ─────────────────────────────────────────────────────────────
	// Count audio confirmed by whole-sector matches or per-byte quorum.
	long long cleanBytes = static_cast<long long>(result.verifiedAudio) * AUDIO_SECTOR_SIZE;
	long long totalBytes = static_cast<long long>(audioSectors) * AUDIO_SECTOR_SIZE;
	result.confidence = (totalBytes > 0)
		? 100.0 * static_cast<double>(cleanBytes + confirmedTotal) / static_cast<double>(totalBytes)
		: 0.0;

	result.assessment =
		(result.unrecovered > 0) ? "Incomplete — some sectors were never readable" :
		(result.subchannelFailures > 0) ? "Partial — some requested subchannel sectors were unreadable" :
		(result.partial > 0) ? "Partial - audio consensus or data integrity checks failed" :
		"Recovered - audio confirmed and data validated";

	result.durationSeconds = std::chrono::duration<double>(
		std::chrono::steady_clock::now() - overallStart).count();

	std::cout << "\n  Recovery complete: "
		<< result.verifiedAudio << " audio verified, " << result.cleanFirstPass << " data clean, "
		<< result.recovered << " recovered, "
		<< result.partial << " partial, "
		<< result.unrecovered << " unrecovered\n";
	std::cout << "  Audio byte confidence: " << std::fixed << std::setprecision(3)
		<< (result.confidence < 100.0 && result.confidence >= 99.9995 ? "<" : "") << result.confidence << "%\n";
	if (result.c2DisputedBytes > 0) {
		std::cout << "  Note: " << result.c2DisputedBytes << " byte(s) in "
			<< result.c2DisputedSectors
			<< " sector(s) were accepted by consensus but flagged by C2 "
			<< "(see report)\n";
	}

	return true;
}

// ── Recovery report ─────────────────────────────────────────────────────────
bool OpticalDrive::SaveRecoveryReport(const RecoveryRipResult& result,
	const std::wstring& filename, const CopyQRecovery::Report* q) {
	std::ofstream out(std::filesystem::path(filename), std::ios::out | std::ios::trunc);
	if (!out) return false;

	out << "# ==============================\n";
	out << "# Drive-Independent Recovery Rip Report\n";
	out << "# ==============================\n";
	out << BuildInfo::Current().log;
	out << "#\n";
	if (q) q->Write(out);
	out << "# Assessment:        " << result.assessment << "\n";
	out << "# Resumed checkpoint:" << (result.resumedFromCheckpoint ? " YES" : " NO") << "\n";
	if (result.resumedFromCheckpoint) {
		out << "# Resumed sectors:   " << result.resumedSectors << "\n";
		out << "# Source drive:      " << (result.checkpointSourceDrive.empty()
			? "(not recorded)" : result.checkpointSourceDrive) << "\n";
	}
	out << "# C2 tie-break:      " << (result.c2TieBreakActive
		? "ACTIVE (advisory only)" : "off (pure consensus)") << "\n";
	out << "# Total sectors:     " << result.totalSectors << "\n";
	out << "# Verified audio:    " << result.verifiedAudio << "\n";
	out << "# Data first pass:   " << result.cleanFirstPass << "\n";
	out << "# Problem sectors:   " << result.problemSectors << "\n";
	out << "#   Recovered:       " << result.recovered << "\n";
	out << "#   Partial:         " << result.partial << "\n";
	out << "#   Unrecovered:     " << result.unrecovered << "\n";
	out << "# Subchannel failed: " << result.subchannelFailures << "\n";
	out << "# Audio byte confidence: " << std::fixed << std::setprecision(3)
		<< (result.confidence < 100.0 && result.confidence >= 99.9995 ? "<" : "") << result.confidence << "%\n";
	out << "# C2-disputed bytes: " << result.c2DisputedBytes
		<< " (in " << result.c2DisputedSectors << " sector(s))\n";
	out << "# Duration:          " << std::fixed << std::setprecision(1)
		<< result.durationSeconds << "s\n";
	out << "#\n";
	out << "# Note: partial/unrecovered bytes are best-effort majority values.\n";
	out << "# Audio reads cannot recover a sample that every pass misread the\n";
	out << "# same way; those positions are reported here, not silently faked.\n";
	out << "#\n";
	out << "# C2FlaggedBytes: bytes consensus confirmed but the drive's C2 flagged\n";
	out << "# bad on a majority of reads (consensus overrode C2). Only meaningful\n";
	out << "# when C2 tie-break was active; the kept value is consensus's best\n";
	out << "# guess, but the drive considered that sample uncorrectable.\n";
	out << "#\n";

	if (result.sectorResults.empty()) {
		out << "# No problem sectors — the disc read clean.\n";
		out.flush();
		return out.good();
	}

	auto statusName = [](RecoverySectorStatus s) -> const char* {
		switch (s) {
		case RecoverySectorStatus::Recovered:   return "RECOVERED";
		case RecoverySectorStatus::Partial:     return "PARTIAL";
		case RecoverySectorStatus::Unrecovered: return "UNRECOVERED";
		default:                                return "CLEAN";
		}
	};

	out << "LBA,Track,Status,Passes,ConfirmedBytes,TotalBytes,MaxJitterSamples,C2FlaggedBytes\n";
	for (const auto& s : result.sectorResults) {
		out << s.lba << "," << s.track << "," << statusName(s.status) << ","
			<< s.passesUsed << "," << s.confirmedBytes << "," << s.totalBytes << ","
			<< s.maxJitterSamples << "," << s.c2FlaggedBytes << "\n";
	}

	out.flush();
	return out.good();
}
