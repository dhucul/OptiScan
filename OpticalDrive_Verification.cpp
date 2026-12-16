#define NOMINMAX
#include "OpticalDrive.h"
#include "DiscCrcComparison.h"
#include "InterruptHandler.h"
#include "MenuHelpers.h"
#include <iostream>
#include <iomanip>
#include <vector>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

// ============================================================================
// Multi-Pass Verification & Disc CRC Comparison
// ============================================================================

bool OpticalDrive::RunMultiPassVerification(DiscInfo& disc, std::vector<MultiPassResult>& results, int passes, int scanSpeed) {
	std::cout << "\n=== Multi-Pass Verification (" << passes << " passes) ===\n";
	std::cout << "Testing read consistency with hash-based comparison...\n\n";
	results.clear();

	EnsureCapabilitiesDetected();

	DWORD totalSectors = CalculateTotalAudioSectors(disc);
	if (totalSectors == 0) {
		std::cout << "No audio tracks to verify.\n";
		return false;
	}
	m_drive.SetSpeed(scanSpeed);

	int sampleInterval = std::max(1, static_cast<int>(totalSectors / 1000));

	// Count expected samples accurately (sampling restarts per track)
	int totalSamples = 0;
	for (const auto& t : disc.tracks) {
		if (!t.isAudio) continue;
		DWORD start = (t.trackNumber == 1) ? 0 : t.pregapLBA;
		if (t.endLBA < start) continue; // guard malformed track bounds
		DWORD trackSectors = t.endLBA - start + 1;
		totalSamples += static_cast<int>((trackSectors + sampleInterval - 1) / sampleInterval);
	}
	totalSamples = std::max(1, totalSamples);

	int tested = 0, perfectMatches = 0, partialMatches = 0, failures = 0;

	std::cout << "Testing ~" << totalSamples << " sample sectors...\n";
	std::cout << "  (Press ESC or Ctrl+C to cancel)\n\n";

	ProgressIndicator progress(40);
	progress.SetLabel("  Multi-Pass");
	progress.Start();

	std::vector<std::vector<BYTE>> reads(passes, std::vector<BYTE>(AUDIO_SECTOR_SIZE));
	std::vector<uint32_t> hashes(passes);

	for (const auto& t : disc.tracks) {
		if (!t.isAudio) continue;
		DWORD start = (t.trackNumber == 1) ? 0 : t.pregapLBA;
		if (t.endLBA < start) continue; // guard malformed track bounds

		for (DWORD lba = start; lba <= t.endLBA; lba += sampleInterval) {
			if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
				std::cout << "\n\n*** Verification cancelled by user ***\n";
				m_drive.SetSpeed(0);
				progress.Finish(false);
				return false;
			}

			bool readSuccess = true;

			for (int i = 0; i < passes; i++) {
				if (i > 0 && !m_hasAccurateStream) {
					DefeatDriveCache(lba, t.endLBA);
				}

				if (!m_drive.ReadSectorAudioOnly(lba, reads[i].data())) {
					readSuccess = false;
					break;
				}

				hashes[i] = CalculateSectorHash(reads[i].data());
			}

			if (!readSuccess) {
				MultiPassResult r{};
				r.lba = lba;
				r.passesMatched = 0;
				r.totalPasses = passes;
				r.allMatch = false;
				r.majorityHash = 0;
				results.push_back(r);
				failures++;
				tested++;
				progress.Update(tested, totalSamples);
				continue;
			}

			std::unordered_map<uint32_t, int> counts;
			counts.reserve(static_cast<size_t>(passes));
			for (int i = 0; i < passes; i++) {
				counts[hashes[i]]++;
			}

			uint32_t majorityHash = 0;
			int maxCount = 0;
			for (const auto& kv : counts) {
				if (kv.second > maxCount) {
					maxCount = kv.second;
					majorityHash = kv.first;
				}
			}

			int matchCount = 0;
			int majorityIdx = -1;
			for (int i = 0; i < passes; i++) {
				if (hashes[i] == majorityHash) {
					if (majorityIdx < 0) majorityIdx = i;
					matchCount++;
				}
			}
			if (passes > 1 && majorityIdx >= 0) {
				for (int i = 0; i < passes; i++) {
					if (i == majorityIdx) continue;
					if (hashes[i] == majorityHash &&
						memcmp(reads[i].data(), reads[majorityIdx].data(), AUDIO_SECTOR_SIZE) != 0) {
						matchCount--;
					}
				}
			}

			bool allMatch = (matchCount == passes);

			MultiPassResult r{};
			r.lba = lba;
			r.passesMatched = matchCount;
			r.totalPasses = passes;
			r.allMatch = allMatch;
			r.majorityHash = majorityHash;

            if (allMatch) {
                results.push_back(r);
                perfectMatches++;
			}
			else if (matchCount >= (passes + 1) / 2) {
				partialMatches++;
				results.push_back(r);
			}
			else {
				failures++;
				results.push_back(r);
			}

			tested++;
			progress.Update(tested, totalSamples);
		}
	}

	progress.Finish(true);
	m_drive.SetSpeed(0);

	std::cout << "\n=== Multi-Pass Results ===\n";
	std::cout << "  Total sectors tested: " << tested << "\n";
	Console::Success("  Perfect matches: ");
	std::cout << perfectMatches << " ("
		<< std::fixed << std::setprecision(1)
		<< (tested > 0 ? (perfectMatches * 100.0 / tested) : 0.0) << "%)\n";

	if (partialMatches > 0) {
		Console::Warning("  Partial matches: ");
		std::cout << partialMatches << "\n";
	}

	if (failures > 0) {
		Console::Error("  Failed/Inconsistent: ");
		std::cout << failures << "\n";
	}

	if (partialMatches > 0 || failures > 0) {
		std::cout << "\n=== Most Inconsistent Sectors ===\n";
		std::sort(results.begin(), results.end(),
			[](const MultiPassResult& a, const MultiPassResult& b) {
				return a.passesMatched < b.passesMatched;
			});

		int shown = 0;
        for (const auto& r : results) {
            if (r.allMatch) continue;
            if (shown++ >= 10) break;
			if (r.passesMatched == 0 && r.majorityHash == 0)
				std::cout << "  LBA " << std::setw(6) << r.lba << ": READ FAILURE\n";
			else
				std::cout << "  LBA " << std::setw(6) << r.lba
				<< ": " << r.passesMatched << "/" << r.totalPasses
				<< " matches (hash: " << std::hex << r.majorityHash << std::dec << ")\n";
		}
	}

	return true;
}

uint32_t OpticalDrive::CalculateSectorHash(const BYTE* data) {
	uint32_t hash = 2166136261u;
	for (int i = 0; i < AUDIO_SECTOR_SIZE; i++) {
		hash ^= data[i];
		hash *= 16777619u;
	}
	return hash;
}

bool OpticalDrive::FlushDriveCache() {
	BYTE cdb[10] = { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	return m_drive.SendSCSI(cdb, 10, nullptr, 0);
}

// ============================================================================
// Disc CRC comparison
// ============================================================================

bool OpticalDrive::CompareDiscCRCs(const std::vector<std::pair<int, uint32_t>>& originalCRCs,
	const std::vector<std::pair<int, uint32_t>>& copyCRCs) {
	Console::Heading("\n=== CRC Comparison Results ===\n");

	std::unordered_map<int, uint32_t> copyByTrack;
	for (const auto& p : copyCRCs) {
		copyByTrack[p.first] = p.second;
	}

	const DiscCrcComparisonSummary comparison =
		AnalyzeDiscCrcSets(originalCRCs, copyCRCs);
	std::unordered_set<int> originalTracks;

	std::cout << "  Track   Original CRC   Copy CRC       Result\n";
	std::cout << "  -----   ------------   --------       ------\n";

	for (const auto& o : originalCRCs) {
		const int trackNo = o.first;
		const uint32_t origCRC = o.second;
		originalTracks.insert(trackNo);

		auto it = copyByTrack.find(trackNo);
		if (it == copyByTrack.end()) {
			std::cout << "  " << std::setw(5) << trackNo << "   "
				<< std::hex << std::setfill('0') << std::setw(8) << origCRC
				<< "       " << "--------" << std::dec << std::setfill(' ')
				<< "       ";
			Console::SetColor(Console::Color::Yellow);
			std::cout << "MISSING";
			Console::Reset();
			std::cout << "\n";
			continue;
		}

		const uint32_t copyCRC = it->second;
		const bool match = (origCRC == copyCRC);

		std::cout << "  " << std::setw(5) << trackNo << "   "
			<< std::hex << std::setfill('0') << std::setw(8) << origCRC
			<< "       "
			<< std::setw(8) << copyCRC << std::dec << std::setfill(' ')
			<< "       ";

		if (match) {
			Console::SetColor(Console::Color::Green);
			std::cout << "MATCH";
		}
		else {
			Console::SetColor(Console::Color::Red);
			std::cout << "MISMATCH";
		}
		Console::Reset();
		std::cout << "\n";
	}

	for (const auto& c : copyCRCs) {
		if (originalTracks.find(c.first) != originalTracks.end()) continue;
		std::cout << "  " << std::setw(5) << c.first << "   "
			<< "--------" << "       "
			<< std::hex << std::setfill('0') << std::setw(8) << c.second
			<< std::dec << std::setfill(' ') << "       ";
		Console::SetColor(Console::Color::Yellow);
		std::cout << "EXTRA";
		Console::Reset();
		std::cout << "\n";
	}

	std::cout << "\n  Summary: " << comparison.matched << " matched, "
		<< comparison.mismatched << " mismatched";
	if (comparison.missingOnCopy > 0) {
		std::cout << ", " << comparison.missingOnCopy << " missing on copy";
	}
	if (comparison.extraOnCopy > 0) {
		std::cout << ", " << comparison.extraOnCopy << " extra on copy";
	}
	std::cout << "\n";

	if (comparison.Identical()) {
		Console::Success("\n  *** ALL TRACKS MATCH - COPY IS IDENTICAL ***\n");
	}
	else {
		Console::Error("\n  *** CRC MISMATCH DETECTED - COPY DIFFERS FROM ORIGINAL ***\n");
	}

	return comparison.Identical();
}

int OpticalDrive::DetectSampleOffset(
	const std::vector<std::vector<BYTE>>& origSectors,
	const std::vector<std::vector<BYTE>>& copySectors,
	int maxOffsetSamples)
{
	// Convert raw sector bytes to int16 sample arrays for correlation.
	// Only use the first ~100 sectors -- enough for reliable detection
	// without excessive memory or compute.
	auto toSamples = [](const std::vector<std::vector<BYTE>>& sectors, size_t maxSecs) {
		std::vector<int16_t> out;
		size_t n = std::min(maxSecs, sectors.size());
		out.reserve(n * (AUDIO_SECTOR_SIZE / 2));
		for (size_t i = 0; i < n; i++) {
			const auto& s = sectors[i];
			for (size_t j = 0; j + 1 < s.size() && j + 1 < AUDIO_SECTOR_SIZE; j += 2) {
				out.push_back(static_cast<int16_t>(s[j] | (s[j + 1] << 8)));
			}
		}
		return out;
	};

	auto orig = toSamples(origSectors, 100);
	auto copy = toSamples(copySectors, 100);

	if (orig.size() < 5000 || copy.size() < 5000)
		return 0;

	// Compare in the middle of the probe to avoid lead-in / boundary artefacts.
	size_t winStart = orig.size() / 4;
	size_t winLen = std::min<size_t>(orig.size() / 4, 20000);

	int64_t bestSSD = INT64_MAX;
	int     bestOff = 0;
	size_t  bestCnt = 0;

	for (int off = -maxOffsetSamples; off <= maxOffsetSamples; off++) {
		// Each stereo sample pair = 2 int16 values in the interleaved array.
		int shift = off * 2;
		int64_t ssd = 0;
		size_t  cnt = 0;

		for (size_t i = 0; i < winLen; i++) {
			ptrdiff_t oi = static_cast<ptrdiff_t>(winStart + i);
			ptrdiff_t ci = oi + shift;
			if (ci < 0 || ci >= static_cast<ptrdiff_t>(copy.size()))
				continue;

			int d = static_cast<int>(orig[oi]) - static_cast<int>(copy[ci]);
			ssd += static_cast<int64_t>(d) * d;
			cnt++;
		}

		if (cnt > 0 && ssd < bestSSD) {
			bestSSD = ssd;
			bestOff = off;
			bestCnt = cnt;
		}
	}

	// Reject if the best alignment is still noisy -- means genuinely different audio.
	if (bestCnt == 0) return 0;
	double avgSSD = static_cast<double>(bestSSD) / bestCnt;
	if (avgSSD > 10.0) return 0;

	return bestOff;
}

void OpticalDrive::ApplySampleOffset(std::vector<std::vector<BYTE>>& rawSectors, int offsetSamples)
{
	if (offsetSamples == 0 || rawSectors.empty()) return;

	int64_t byteOffset = static_cast<int64_t>(offsetSamples) * 4;

	// Flatten into one contiguous buffer
	std::vector<BYTE> all;
	all.reserve(rawSectors.size() * AUDIO_SECTOR_SIZE);
	for (auto& s : rawSectors)
		all.insert(all.end(), s.begin(),
			s.begin() + std::min(s.size(), static_cast<size_t>(AUDIO_SECTOR_SIZE)));

	// Shift
	std::vector<BYTE> shifted;
	if (byteOffset > 0) {
		if (static_cast<size_t>(byteOffset) >= all.size()) return;
		shifted.assign(all.begin() + byteOffset, all.end());
		shifted.resize(all.size(), 0);
	}
	else {
		// Negative shift: prepend |byteOffset| zeros, then copy the input up
		// to (end - |byteOffset|). Bound check prevents iterator underflow
		// when an absurdly large negative offset is requested for a tiny buffer.
		size_t absOff = static_cast<size_t>(-byteOffset);
		if (absOff >= all.size()) return;
		shifted.resize(absOff, 0);
		shifted.insert(shifted.end(), all.begin(), all.end() + byteOffset);
	}

	// Write back into per-sector buffers
	size_t pos = 0;
	for (auto& s : rawSectors) {
		const size_t stride = std::min(s.size(), static_cast<size_t>(AUDIO_SECTOR_SIZE));
		if (pos >= shifted.size()) break;
		memcpy(s.data(), &shifted[pos], std::min(stride, shifted.size() - pos));
		pos += stride;
	}
}

uint32_t OpticalDrive::CalculateTrackCRC(const DiscInfo& disc, int trackIndex) {
	if (trackIndex < 0 || trackIndex >= static_cast<int>(disc.tracks.size())) return 0;
	if (disc.rawSectors.empty()) return 0;

	// For disc-to-disc comparison, use INDEX 01 boundaries (startLBA) and
	// avoid fragile pregap-derived edge sectors that can differ on CD-R copies.
	constexpr DWORD EDGE_TRIM_SECTORS = 16; // 16 * 2352 = 37632 bytes at each edge

	const auto& track = disc.tracks[trackIndex];

	// Start from INDEX 01 (stable TOC anchor)
	DWORD trackStart = track.startLBA;

	// Prefer canonical end from next track INDEX 01 when available
	DWORD canonicalEnd = track.endLBA;
	if (trackIndex + 1 < static_cast<int>(disc.tracks.size())) {
		DWORD nextStart = disc.tracks[trackIndex + 1].startLBA;
		if (nextStart > 0) {
			DWORD endFromNext = nextStart - 1;
			if (endFromNext < canonicalEnd) canonicalEnd = endFromNext;
		}
	}

	if (canonicalEnd < trackStart) return 0;
	DWORD trackSectors = canonicalEnd - trackStart + 1;

	// Compute starting raw-sector index using the same canonical scheme
	size_t sectorIdx = 0;
	for (int i = 0; i < trackIndex; i++) {
		DWORD s = disc.tracks[i].startLBA;
		DWORD e = disc.tracks[i].endLBA;
		if (i + 1 < static_cast<int>(disc.tracks.size())) {
			DWORD nextStart = disc.tracks[i + 1].startLBA;
			if (nextStart > 0) {
				DWORD endFromNext = nextStart - 1;
				if (endFromNext < e) e = endFromNext;
			}
		}
		if (e >= s) sectorIdx += static_cast<size_t>(e - s + 1);
	}

	// Trim edge sectors to remove boundary/pregap variance
	DWORD trim = (trackSectors > EDGE_TRIM_SECTORS * 2) ? EDGE_TRIM_SECTORS : 0;
	DWORD startSector = trim;
	DWORD endSectorExclusive = trackSectors - trim;

	uint32_t crc = 0xFFFFFFFF;
	const uint32_t polynomial = 0xEDB88320;

	for (DWORD i = startSector; i < endSectorExclusive; i++) {
		size_t idx = sectorIdx + i;
		if (idx >= disc.rawSectors.size()) break;

		const auto& sector = disc.rawSectors[idx];
		const size_t len = std::min(sector.size(), static_cast<size_t>(AUDIO_SECTOR_SIZE));
		for (size_t j = 0; j < len; j++) {
			crc ^= sector[j];
			for (int bit = 0; bit < 8; bit++) {
				crc = (crc >> 1) ^ ((crc & 1) ? polynomial : 0);
			}
		}
	}

	return ~crc;
}
