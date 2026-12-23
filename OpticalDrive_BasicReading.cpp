#define NOMINMAX
#include "OpticalDrive.h"
#include "InterruptHandler.h"
#include <iostream>
#include "Preservation.h"
#include <algorithm>
#include <cstring>

// ============================================================================
// Basic Sector Reading with Retry
// ============================================================================

bool OpticalDrive::ReadSectorWithRetry(DWORD lba, BYTE* data, int sectorSize,
	bool isAudio, bool includeSubchannel, int& retryCount, bool detectC2, int* c2Errors) {
	if (c2Errors) *c2Errors = 0;
    const int needed = includeSubchannel ? RAW_SECTOR_SIZE : AUDIO_SECTOR_SIZE;
    if (!data || sectorSize < needed) return false;
	const WORD entrySpeed = m_drive.GetCurrentSpeed();
	auto restoreEntrySpeed = [&]() {
		m_drive.SetSpeed(entrySpeed == CD_SPEED_MAX ? 0
			: (std::max)(1, static_cast<int>(entrySpeed / CD_SPEED_1X)));
	};

	for (int attempt = 0; attempt < MAX_RETRIES; attempt++) {
		bool ok = false;
		int sectorC2 = 0;

		if (isAudio) {
			if (detectC2) {
				ok = m_drive.ReadSectorWithC2(lba, data,
					includeSubchannel ? data + AUDIO_SECTOR_SIZE : nullptr, sectorC2);
				if (ok && c2Errors) *c2Errors = sectorC2;
			}
			else if (includeSubchannel) {
				ok = m_drive.ReadSector(lba, data, data + AUDIO_SECTOR_SIZE);
			}
			else {
				ok = m_drive.ReadSectorAudioOnly(lba, data);
			}
		}
		else {
			ok = includeSubchannel
				? m_drive.ReadDataSectorWithSubchannel(
					lba, data, data + AUDIO_SECTOR_SIZE)
				: m_drive.ReadDataSector(lba, data);
		}

		if (ok) {
			retryCount += attempt;
			if (attempt > 0) restoreEntrySpeed();
			return true;
		}

		// First failure: reduce speed for better error recovery
		if (attempt == 0) m_drive.SetSpeed(RETRY_SPEED_REDUCTION);

		// Shorter backoff for CD-R media to avoid excessive slowdown
		if (attempt + 1 < MAX_RETRIES) Sleep(5 << attempt);  // 5, 10, 20, 40, 80ms (was 10, 20, 40, 80, 160ms)
	}

	retryCount += MAX_RETRIES - 1;
	restoreEntrySpeed();
	return false;
}

bool OpticalDrive::ReadSectorSecure(DWORD lba, BYTE* data, int sectorSize, bool isAudio,
	const SecureRipConfig& config, SecureSectorResult& result,
	const std::function<bool()>& prepareReread) {
	result = {};
	result.lba = lba;
	struct Vote {
		std::vector<BYTE> bytes;
		int count;
	};
	std::vector<Vote> votes;
	bool captured = false;
	int failures = 0;
	for (int pass = 0; pass < config.maxPasses; ++pass) {
		if (m_drive.MonitoredReadStopped() || g_interrupt.CheckEscapeKey()) return false;
		if (isAudio && config.cacheDefeat && pass > 0) {
			if (!prepareReread()) break;
			result.usedCacheDefeat = true;
		}
		++result.totalPasses;

		std::vector<BYTE> buf(sectorSize);
		int c2Errors = 0;
		bool ok = false;

		if (isAudio && config.useC2) {
			BYTE* subchannelPtr = (sectorSize > AUDIO_SECTOR_SIZE) ? buf.data() + AUDIO_SECTOR_SIZE : nullptr;
			ok = m_drive.ReadCheckedC2(lba, buf.data(), subchannelPtr, c2Errors);
			if (c2Errors > 0) result.c2ErrorPasses++;
		}
		else if (isAudio) {
			if (sectorSize > AUDIO_SECTOR_SIZE) {
				ok = m_drive.ReadSector(lba, buf.data(), buf.data() + AUDIO_SECTOR_SIZE);
			}
			else {
				ok = m_drive.ReadSectorAudioOnly(lba, buf.data());
			}
		}
		else {
			ok = sectorSize > AUDIO_SECTOR_SIZE
				? m_drive.ReadDataSectorWithSubchannel(
					lba, buf.data(), buf.data() + AUDIO_SECTOR_SIZE)
				: m_drive.ReadDataSector(lba, buf.data());
		}

		if (m_drive.MonitoredReadStopped()) return false;
		if (!ok) {
			if (++failures >= 3) break;
			continue;
		}
		failures = 0;
		// Keep a complete capture (including P-W) even when it cannot vote.
		if (!captured) std::memcpy(data, buf.data(), sectorSize);
		captured = true;
		if (!isAudio) {
			if (!ValidateRawDataSector(buf.data(), lba).valid) continue;
			std::memcpy(data, buf.data(), sectorSize);
			result.matchingPasses = 1;
			result.isSecure = true;
			break;
		}
		if (c2Errors) continue;
		auto match = std::find_if(votes.begin(), votes.end(), [&](const Vote& v) {
			return !std::memcmp(v.bytes.data(), buf.data(), AUDIO_SECTOR_SIZE);
		});
		if (match == votes.end()) {
			votes.push_back({ std::move(buf), 0 });
			match = votes.end() - 1;
		}
		if (++match->count > result.matchingPasses) {
			result.matchingPasses = match->count;
			std::memcpy(data, match->bytes.data(), sectorSize);
		}
		if (result.matchingPasses >= std::max(2, config.requiredMatches) &&
			result.totalPasses >= config.minPasses) {
			result.isSecure = true;
			break;
		}
	}
	result.passesRequired = result.totalPasses;
	if (captured) result.finalHash = HashSector(data, AUDIO_SECTOR_SIZE);
	return captured;
}
