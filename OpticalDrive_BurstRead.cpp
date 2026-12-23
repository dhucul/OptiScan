#define NOMINMAX
#include "OpticalDrive.h"
#include "C2Sampling.h"
#include "QualityScanPreparation.h"
#include "InterruptHandler.h"
#include "RecoveryRipWorkflow.h"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <limits>

// ============================================================================
// Burst Mode Reading (Maximum Speed, No Verification)
// ============================================================================

bool OpticalDrive::ReadDiscBurst(DiscInfo& disc, std::function<void(int, int)> progress, int speedOverride, int errorMode,
	const DiscInfo* verificationLayout) {
	// Lock the tray for the duration of the read (auto-unlocked on return, before
	// any caller-level eject such as the disc swap in Compare Disc CRCs).
	disc.readLog.clear();
	RecoverySource source(m_drive, disc);
	DriveDoorLockGuard doorLock(m_drive);
	if (!source.Current()) return false;
	const bool logToFile = disc.loggingOutput == LogOutput::File || disc.loggingOutput == LogOutput::Both;
	disc.errorCount = 0;
	disc.badSectors.clear();
	disc.missingSubchannelSectors = 0;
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
	DWORD total = static_cast<DWORD>(total64);

	try {
		disc.rawSectors.clear();
		disc.rawSectors.reserve(total);
		if (logToFile) disc.readLog.reserve(total);
	}
	catch (const std::bad_alloc&) {
		std::cerr << "Error: Not enough memory\n";
		return false;
	}

	// Test & Copy needs evidence for every batch, including the very first.
	// Prepare against the full session even when the requested slice is short.
	DiscRot::AudioRanges programs;
	std::vector<DWORD> sites;
	size_t preparedThrough = 0;
	int bufferKB = 0;
	auto stopped = [&] { return source.Stopped() || g_interrupt.CheckEscapeKey(); };
	if (verificationLayout) {
		bufferKB = Diagnostics::QualityScanBufferKB(m_drive);
		if (!bufferKB || !C2Sampling::Programs(*verificationLayout, programs) || programs.empty()) {
			std::cerr << "Cannot establish independent burst reads without known cache size and audio ranges.\n";
			return false;
		}
		sites.reserve(total);
		for (const auto& track : disc.tracks) {
			if (disc.selectedSession && track.session != disc.selectedSession) continue;
			if (!track.isAudio || disc.includeSubchannel || disc.pregapMode != PregapMode::Skip ||
				(!sites.empty() && track.startLBA <= sites.back()) || track.endLBA >= verificationLayout->leadOutLBA)
				return false;
			for (DWORD at = track.startLBA; at <= track.endLBA; ++at) sites.push_back(at);
		}
		if (sites.size() != total || !source.Current()) return false;
	}
	if (speedOverride == KeepDriveSpeed) {
		std::cout << "  BURST MODE - using current drive settings\n";
	} else {
		m_drive.SetSpeed(speedOverride);
		std::cout << "  BURST MODE - " << (speedOverride == 0 ? "Maximum speed" :
			(std::to_string(speedOverride) + "x")) << (verificationLayout ?
			", independent re-read\n" : ", no verification\n");
	}
	if (disc.enableCacheDefeat) {
		std::cout << "  Cache defeat: ENABLED (will reduce speed)\n";
	}
	std::cout << "  (Press ESC or Ctrl+C to cancel)\n";

	constexpr DWORD BATCH_SIZE = 26;
	constexpr DWORD CACHE_DEFEAT_INTERVAL = 20;

	DWORD cur = 0;
	DWORD lastCacheDefeatAt = 0;
	DWORD checkedAt = 0;
	for (size_t i = 0; i < disc.tracks.size(); i++) {
		auto& t = disc.tracks[i];
		if (disc.selectedSession > 0 && t.session != disc.selectedSession) continue;
		DWORD start = (disc.pregapMode == PregapMode::Skip) ? t.startLBA : t.pregapLBA;
		DWORD trackSectors = t.endLBA - start + 1;
		bool canBatch = t.isAudio && !disc.includeSubchannel;

		for (DWORD offset = 0; offset < trackSectors; ) {
			if (source.Stopped() || g_interrupt.CheckEscapeKey()) {
				return false;
			}

			if (cur - checkedAt >= 256 || offset == 0) {
				if (!source.Current()) return false;
				checkedAt = cur;
			}
			if (verificationLayout && cur == preparedThrough) {
				DiscRot::RereadBatch batch(sites, cur, programs, bufferKB, 16384);
				auto readBlock = [&](DWORD at, DWORD count, BYTE* bytes) {
					C2ReadTrace trace;
					return !stopped() && m_drive.ReadSectorsAudioOnly(at, count, bytes, &trace) &&
						(!trace.attempts || trace.Usable(0)) && !stopped();
				};
				if (!batch.Prepare(readBlock, stopped) || !source.Current()) {
					if (!stopped()) std::cerr << "Cache preparation failed. Cannot confirm an independent read.\n";
					return false;
				}
				preparedThrough += batch.count;
			}
			if (!verificationLayout && disc.enableCacheDefeat && cur - lastCacheDefeatAt >= CACHE_DEFEAT_INTERVAL) {
				DefeatDriveCache(start + offset, disc.leadOutLBA);
				lastCacheDefeatAt = cur;
			}

			const auto began = std::chrono::steady_clock::now();
			auto elapsed = [&] {
				return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
			};
			// Batch read: audio-only tracks without subchannel
			if (canBatch) {
				DWORD remaining = trackSectors - offset;
				DWORD chunk = (remaining < BATCH_SIZE) ? remaining : BATCH_SIZE;
				if (verificationLayout) chunk = std::min(chunk, static_cast<DWORD>(preparedThrough - cur));

				std::vector<BYTE> batchBuf(AUDIO_SECTOR_SIZE * chunk);
				bool ok = m_drive.ReadSectorsAudioOnly(start + offset, chunk, batchBuf.data());

				if (source.Stopped()) return false;
				if (ok) {
					const double averageMs = elapsed() / chunk;
					for (DWORD s = 0; s < chunk; s++) {
						std::vector<BYTE> sec(AUDIO_SECTOR_SIZE);
						memcpy(sec.data(), batchBuf.data() + s * AUDIO_SECTOR_SIZE, AUDIO_SECTOR_SIZE);
						if (logToFile) disc.readLog.emplace_back(start + offset + s, t.trackNumber, averageMs);
						disc.rawSectors.push_back(std::move(sec));
					}
					offset += chunk;
					cur += chunk;
					if (progress) progress(cur, total);
					continue;
				}

				// Batch failed — fall through to single-sector reads for this chunk
				// so individual bad sectors can be identified
			}

			// Single-sector fallback (also used for data tracks / subchannel)
			DWORD lba = start + offset;
			int sectorSize = disc.includeSubchannel ? RAW_SECTOR_SIZE : AUDIO_SECTOR_SIZE;
			std::vector<BYTE> sec(sectorSize, 0);
			bool ok = false;

			if (t.isAudio) {
				if (disc.includeSubchannel) {
					ok = m_drive.ReadSector(lba, sec.data(), sec.data() + AUDIO_SECTOR_SIZE);
				}
				else {
					ok = m_drive.ReadSectorAudioOnly(lba, sec.data());
				}
			}
			else {
				ok = disc.includeSubchannel
					? m_drive.ReadDataSectorWithSubchannel(
						lba, sec.data(), sec.data() + AUDIO_SECTOR_SIZE)
					: m_drive.ReadDataSector(lba, sec.data());
			}

			if (source.Stopped()) return false;
			if (logToFile) disc.readLog.emplace_back(lba, t.trackNumber, elapsed());
			if (!ok) {
				// A short transfer can scribble a prefix of either channel.
				std::fill(sec.begin(), sec.end(), BYTE{});
				disc.errorCount++;
				disc.badSectors.push_back(lba);
				if (disc.includeSubchannel) ++disc.missingSubchannelSectors;
				// errorMode 1 = "Abort on error": stop the rip on the first
				// unrecoverable sector (burst is single-pass, so there is no
				// recovery to wait for). Modes 2/3 zero-fill and keep reading.
				if (errorMode == 1) {
					std::cerr << "\n  Read error at LBA " << lba
						<< " (Track " << t.trackNumber
						<< ") - aborting (error handling = Abort)\n";
					return false;
				}
			}

			disc.rawSectors.push_back(std::move(sec));
			offset++;
			cur++;
			if (progress && (cur & 63) == 0) progress(cur, total);
		}
	}

	// Ensure progress bar reaches 100%
	if (progress) progress(total, total);

	return source.Current();
}
