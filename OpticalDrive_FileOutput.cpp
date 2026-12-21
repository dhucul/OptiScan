#define NOMINMAX
#include "OpticalDrive.h"
#include "CopyQRecovery.h"
#include "CopyWorkflow.h"
#include <algorithm>
#include "AccurateRip.h"
#include "InterruptHandler.h"
#include "MenuHelpers.h"
#include <iostream>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <filesystem>
#include <optional>
#include <string_view>
#include "ArtifactTransaction.h"
#include "ImageSource.h"
// ... other includes as needed

namespace {
bool WideToUtf8(const std::wstring& input, std::string& output) {
	output.clear();
	if (input.empty()) return true;
	const int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
		input.data(), static_cast<int>(input.size()), nullptr, 0, nullptr, nullptr);
	if (length <= 0) return false;
	output.resize(length);
	return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
		input.data(), static_cast<int>(input.size()), output.data(), length,
		nullptr, nullptr) == length;
}

void WriteCueTime(std::ostream& cue, const char* marker, DWORD offset) {
	cue << "    " << marker << " " << std::setfill('0') << std::setw(2) << offset / 75 / 60 << ":"
		<< std::setw(2) << (offset / 75) % 60 << ":" << std::setw(2) << offset % 75 << "\n";
}

void WriteCueTracks(std::ostream& cue, const DiscInfo& disc, bool binary) {
	DWORD off = 0;
	for (size_t i = 0; i < disc.tracks.size(); i++) {
		const auto& t = disc.tracks[i];
		if (disc.selectedSession > 0 && t.session != disc.selectedSession) continue;

		cue << "  TRACK " << std::setfill('0') << std::setw(2) << t.trackNumber;
		cue << (t.isAudio ? " AUDIO\n" :
			(binary && t.mode == 2 ? " MODE2/2352\n" : " MODE1/2352\n"));

		if (t.trackNumber > 0 &&
			static_cast<size_t>(t.trackNumber) <= disc.cdText.trackTitles.size() &&
			!disc.cdText.trackTitles[t.trackNumber - 1].empty()) {
			cue << "    TITLE \"" << disc.cdText.trackTitles[t.trackNumber - 1] << "\"\n";
		}
		if (t.trackNumber > 0 &&
			static_cast<size_t>(t.trackNumber) <= disc.cdText.trackArtists.size() &&
			!disc.cdText.trackArtists[t.trackNumber - 1].empty()) {
			cue << "    PERFORMER \"" << disc.cdText.trackArtists[t.trackNumber - 1] << "\"\n";
		}

		if (!t.isrc.empty()) {
			cue << "    ISRC " << t.isrc << "\n";
		}

		if (t.hasPreemphasis) {
			cue << "    FLAGS PRE\n";
		}

		DWORD gap = 0;
		if (t.startLBA > t.pregapLBA)
			gap = t.startLBA - t.pregapLBA;

		if (disc.pregapMode == PregapMode::Include) {
			// Only the TOC defines the burn layout. Displaced Q times stay in the scan log.
			if (gap) WriteCueTime(cue, "INDEX 00", off);
			WriteCueTime(cue, "INDEX 01", off + gap);
			off += gap;
		}
		else {
			if (gap > 0 && i > 0) WriteCueTime(cue, "PREGAP", gap);
			WriteCueTime(cue, "INDEX 01", off);
		}
		if (t.endLBA >= t.startLBA)
			off += t.endLBA - t.startLBA + 1;
	}
}

enum class CompanionState { Missing, Generated, Other, Unreadable };

CompanionState InspectCompanion(const std::filesystem::path& path) {
	const DWORD attributes = GetFileAttributesW(path.c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES)
		return GetLastError() == ERROR_FILE_NOT_FOUND ? CompanionState::Missing : CompanionState::Unreadable;
	if (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) return CompanionState::Other;
	std::ifstream in(path);
	if (!in) return CompanionState::Unreadable;
	char line[sizeof(LegacySubchannelCueBanner) + 1]{};
	in.getline(line, sizeof(line));
	if (in.bad()) return CompanionState::Unreadable;
	return in && std::string_view(line) == LegacySubchannelCueBanner ? CompanionState::Generated : CompanionState::Other;
}

bool IsGeneratedCompanion(const std::filesystem::path& path) {
	return InspectCompanion(path) == CompanionState::Generated;
}

bool StageCueSheet(ArtifactTransaction& transaction, const DiscInfo& disc,
	const std::filesystem::path& primary, const std::string& header, bool binary) {
	std::ofstream cue(transaction.StageNamed(primary));
	if (!cue) return false;
	cue << header;
	WriteCueTracks(cue, disc, binary);
	cue.close();
	if (!cue.good()) return false;

	// On overwrite, retire only a legacy OptiScan sheet in the same transaction.
	const auto companion = primary.parent_path() / (primary.stem().wstring() + L"_subchannel.cue");
	const auto state = InspectCompanion(companion);
	if (state == CompanionState::Unreadable) return false;
	return state != CompanionState::Generated || transaction.StageRemoval(companion, IsGeneratedCompanion);
}
}

// ============================================================================
// File Output
// ============================================================================

bool PreparePlaybackCopy(DiscInfo& image, bool generateSubchannel) {
	// A full image is continuous. Only the split between adjoining tracks
	// changes when Q reports an INDEX 01 different from the original TOC.
	const auto count = image.rawSectors.size();
	if (image.pregapMode != PregapMode::Include || !count || count > 100 * 60 * 75 - 150)
		return false;
	TrackInfo* previous = nullptr;
	for (auto& t : image.tracks) {
		if (image.selectedSession && t.session != image.selectedSession) continue;
		if (!t.isAudio || t.pregapUnresolved || t.trackNumber != (previous ? previous->trackNumber + 1 : 1) ||
			t.trackNumber > 99 || t.pregapLBA != (previous ? previous->endLBA + 1 : 0) ||
			t.pregapLBA > t.startLBA || t.startLBA > t.endLBA || t.endLBA >= count)
			return false;
		if (previous && t.qIndexes) {
			const auto [edge, start] = *t.qIndexes;
			if (edge > start || start > t.endLBA || edge <= previous->startLBA ||
				start - edge >= t.startLBA - previous->startLBA) return false;
			t.pregapLBA = t.startLBA - (start - edge);
			previous->endLBA = t.pregapLBA - 1;
		}
		previous = &t;
	}
	if (!previous || previous->endLBA + 1 != count) return false;

	image.includeSubchannel = generateSubchannel;
	image.generatedSubchannel = generateSubchannel;
	if (!generateSubchannel) return true;
	const bool catalog = image.mcn.size() == 13 && image.mcn.find_first_not_of("0123456789") == std::string::npos;
	for (const auto& t : image.tracks) {
		if (image.selectedSession && t.session != image.selectedSession) continue;
		for (DWORD at = t.pregapLBA; at <= t.endLBA; ++at) {
			if (at % 1024 == 0 && g_interrupt.IsInterrupted()) return false;
			auto& sector = image.rawSectors[at];
			if (sector.size() < AUDIO_SECTOR_SIZE) return false;
			const bool pause = at < t.startLBA;
			const DWORD relative = pause ? t.startLBA - at : at - t.startLBA;
			const DWORD absolute = at + 150;
			PregapCrc::Packet q{};
			// Keep both sides of each boundary and the entire countdown
			// free of catalog/ISRC packets, including the final program frame.
			if (!pause && relative >= 20 && t.endLBA - at >= 20) {
				if (catalog && at % 100 == 99)
					EncodeMCN(q.data(), image.mcn.c_str(), BYTE(at % 75));
				else if (at % 100 == 49 && t.isrc.size() == 12) {
					EncodeISRC(q.data(), t.isrc.c_str(), BYTE(at % 75));
					if (PregapCrc::DecodeQMetadata(q) != t.isrc) q = {};
				}
			}
			if (!q[0]) {
				BuildPositionQ(q.data(), t.hasPreemphasis ? 1 : 0, BYTE(t.trackNumber), pause ? 0 : 1,
					BYTE(relative / 4500), BYTE(relative / 75 % 60), BYTE(relative % 75),
					BYTE(absolute / 4500), BYTE(absolute / 75 % 60), BYTE(absolute % 75));
			} else if (t.hasPreemphasis) {
				q[0] |= 0x10;
				SubchannelFillCRC(q.data());
			}
			BYTE packed[SUBCHANNEL_SIZE];
			BuildPackedSubchannel(packed, q.data(), pause);
			sector.reserve(RAW_SECTOR_SIZE);
			sector.resize(RAW_SECTOR_SIZE);
			InterleaveSubchannel(packed, sector.data() + AUDIO_SECTOR_SIZE);
		}
	}
	return true;
}

bool OpticalDrive::SaveToFile(const DiscInfo& disc, const std::wstring& base) {
	ArtifactTransaction transaction{std::filesystem::path(base)};
    return StageImage(disc, base, transaction) && transaction.Commit();
}

bool OpticalDrive::StageImage(const DiscInfo& disc, const std::wstring& base,
    ArtifactTransaction& transaction) {
	// Calculate and display original disc IDs for verification
	uint32_t originalDiscID1 = AccurateRip::CalculateDiscID1(disc);
	uint32_t originalDiscID2 = AccurateRip::CalculateDiscID2(disc);
	uint32_t originalCDDB = AccurateRip::CalculateCDDBID(disc);

	std::cout << "\n=== Original disc AccurateRip IDs ===\n";
	std::cout << "  Disc ID 1: " << std::hex << std::setfill('0')
		<< std::setw(8) << originalDiscID1 << std::dec << std::setfill(' ') << "\n";
	std::cout << "  Disc ID 2: " << std::hex << std::setfill('0')
		<< std::setw(8) << originalDiscID2 << std::dec << std::setfill(' ') << "\n";
	std::cout << "  CDDB ID:   " << std::hex << std::setfill('0')
		<< std::setw(8) << originalCDDB << std::dec << std::setfill(' ') << "\n";
	std::cout << "These IDs are saved in the .cue file for reference.\n\n";

	std::ofstream img(transaction.StageNamed(base + L".bin"), std::ios::binary);
	if (!img) return false;

	std::ofstream sub;
	if (disc.includeSubchannel) {
		sub.open(transaction.StageNamed(base + L".sub"), std::ios::binary);
		if (!sub) return false;
	}


	size_t sectorIdx = 0;
	for (size_t i = 0; i < disc.tracks.size(); i++) {
		const auto& t = disc.tracks[i];
		if (disc.selectedSession > 0 && t.session != disc.selectedSession) continue;

		DWORD start = t.pregapLBA;
		if (t.endLBA < start) continue;
		DWORD count = t.endLBA - start + 1;

		if (disc.pregapMode == PregapMode::Skip) {
			start = t.startLBA;
			if (t.endLBA < start) continue;
			count = t.endLBA - start + 1;
		}
		else if (disc.pregapMode == PregapMode::Separate && t.pregapLBA < t.startLBA) {
			std::wstring pregapPath = base + L"_track" +
				std::to_wstring(t.trackNumber) + L"_pregap.bin";
			std::ofstream pregapFile(transaction.StageNamed(pregapPath), std::ios::binary);
			if (!pregapFile) return false;
			std::wstring pregapSubPath = base + L"_track" +
				std::to_wstring(t.trackNumber) + L"_pregap.sub";
			std::ofstream pregapSub;
			if (disc.includeSubchannel) {
				pregapSub.open(transaction.StageNamed(pregapSubPath), std::ios::binary);
				if (!pregapSub) return false;
			}

			DWORD pregapCount = t.startLBA - t.pregapLBA;
			for (DWORD j = 0; j < pregapCount; j++) {
				if (sectorIdx >= disc.rawSectors.size()) return false;
				const auto& s = disc.rawSectors[sectorIdx++];
				if (s.size() < AUDIO_SECTOR_SIZE) return false;
				pregapFile.write(reinterpret_cast<const char*>(s.data()), AUDIO_SECTOR_SIZE);
				if (!pregapFile) return false;
				if (disc.includeSubchannel) {
					if (s.size() < RAW_SECTOR_SIZE) return false;
					pregapSub.write(reinterpret_cast<const char*>(
						s.data() + AUDIO_SECTOR_SIZE), SUBCHANNEL_SIZE);
					if (!pregapSub) return false;
				}
			}
			pregapFile.close();
			if (!pregapFile.good()) return false;
			if (disc.includeSubchannel) {
				pregapSub.close();
				if (!pregapSub.good()) return false;
			}
			start = t.startLBA;
			if (t.endLBA < t.startLBA) continue;
			count = t.endLBA - t.startLBA + 1;
		}

		for (DWORD j = 0; j < count; j++) {
			if (sectorIdx >= disc.rawSectors.size()) return false;
			const auto& s = disc.rawSectors[sectorIdx++];
			if (s.size() < AUDIO_SECTOR_SIZE) return false;
			img.write(reinterpret_cast<const char*>(s.data()), AUDIO_SECTOR_SIZE);
			if (!img) return false;

			if (disc.includeSubchannel) {
				if (s.size() < RAW_SECTOR_SIZE) return false;
				sub.write(reinterpret_cast<const char*>(s.data() + AUDIO_SECTOR_SIZE), SUBCHANNEL_SIZE);
				if (!sub) return false;
			}
		}
	}

	if (sectorIdx != disc.rawSectors.size()) return false;
	img.flush();
	if (!img.good()) return false;
	if (disc.includeSubchannel) {
		sub.flush();
		if (!sub.good()) return false;
	}

	std::string fn;
	if (!WideToUtf8(base, fn)) return false;
	size_t p = fn.find_last_of("/\\");
	if (p != std::string::npos) fn = fn.substr(p + 1);

	std::ostringstream cue;

	if (!disc.cdText.albumArtist.empty()) {
		cue << "PERFORMER \"" << disc.cdText.albumArtist << "\"\n";
	}
	if (!disc.cdText.albumTitle.empty()) {
		cue << "TITLE \"" << disc.cdText.albumTitle << "\"\n";
	}

	if (disc.generatedSubchannel) cue << GeneratedSubchannelCueMarker << '\n';
	if (disc.includeSubchannel) cue << "REM Subchannel in " << fn << ".sub\n";

	// AccurateRip disc identification
	cue << "REM DISCID " << std::hex << std::setfill('0')
		<< std::setw(8) << AccurateRip::CalculateCDDBID(disc) << std::dec << "\n";
	cue << "REM ACCURATERIPID " << std::hex << std::setfill('0')
		<< std::setw(8) << AccurateRip::CalculateDiscID1(disc) << "-"
		<< std::setw(8) << AccurateRip::CalculateDiscID2(disc) << std::dec << "\n";

	// Media Catalog Number (UPC/EAN). A valid MCN is exactly 13 digits; emit it
	// as the standard CUE CATALOG command so it round-trips on a future raw-DAO
	// burn (and is preserved as image metadata otherwise).
	if (disc.mcn.length() == 13) {
		cue << "CATALOG " << disc.mcn << "\n";
	}

	cue << "FILE \"" << fn << ".bin\" BINARY\n";

	if (!StageCueSheet(transaction, disc, base + L".cue", cue.str(), true)) return false;
	img.close();
	if (!img.good()) return false;
	if (sub.is_open()) { sub.close(); if (!sub.good()) return false; }
	return true;
}

// Keep diagnostics in comment lines so the sector data remains valid CSV.
static void WritePregapDetails(std::ostream& out, const std::string& details) {
	if (details.empty()) return;
	out << "# === Pregap scan ===\n";
	std::istringstream lines(details);
	for (std::string line; std::getline(lines, line); ) out << "# " << line << '\n';
	out << "#\n";
}

bool OpticalDrive::SaveReadLog(const DiscInfo& disc, const std::wstring& filename,
    const CopyQRecovery::Report* q) {
	if (disc.readLog.empty() && (!q || !q->checked)) {
		return false;
	}

	std::ofstream log(std::filesystem::path(filename), std::ios::out | std::ios::trunc);
	if (!log) {
		return false;
	}

	log << "# Sector Read Log\n";
	WritePregapDetails(log, disc.pregapDiagnostics);
    if (q) q->Write(log);
	log << "# Format: LBA,Track,ReadTime(ms)\n";
	log << "LBA,Track,ReadTimeMs\n";

	for (const auto& entry : disc.readLog) {
		log << std::get<0>(entry) << ","
			<< std::get<1>(entry) << ","
			<< std::fixed << std::setprecision(2) << std::get<2>(entry) << "\n";
	}

	log.flush();
	return log.good();
}

bool OpticalDrive::GenerateCueSheet(const DiscInfo& disc, const std::wstring& audioFilePath,
	const std::wstring& cueOutputPath) {
	ArtifactTransaction transaction{std::filesystem::path(cueOutputPath)};
	std::ostringstream cue;

	std::string fn;
	if (!WideToUtf8(audioFilePath, fn)) return false;
	size_t p = fn.find_last_of("/\\");
	if (p != std::string::npos) fn = fn.substr(p + 1);

	if (!disc.cdText.albumArtist.empty()) {
		cue << "PERFORMER \"" << disc.cdText.albumArtist << "\"\n";
	}
	if (!disc.cdText.albumTitle.empty()) {
		cue << "TITLE \"" << disc.cdText.albumTitle << "\"\n";
	}

	if (disc.mcn.length() == 13) {
		cue << "CATALOG " << disc.mcn << "\n";
	}

	cue << "FILE \"" << fn << "\" WAVE\n";

	return StageCueSheet(transaction, disc, cueOutputPath, cue.str(), false) && transaction.Commit();
}

bool OpticalDrive::SaveSecureRipLog(const SecureRipResult& result, const std::wstring& filename,
	const std::string& pregapDiagnostics) {
	const auto& log = result.log;
	if (log.entries.empty() && log.phaseStats.empty()) {
		return false;
	}

	std::ofstream out(std::filesystem::path(filename), std::ios::out | std::ios::trunc);
	if (!out) return false;

	// Header with configuration
	out << "# Secure Rip Log\n";
	out << "# Mode: " << log.modeName << "\n";
	out << "# Passes: " << log.minPasses << "-" << log.maxPasses
		<< ", Required matches: " << log.requiredMatches << "\n";
	out << "# C2 detection: " << (log.useC2 ? "YES" : "NO")
		<< ", Cache defeat: " << (log.cacheDefeat ? "YES" : "NO") << "\n";
	out << "#\n";

	// Overall summary
	out << "# === Summary ===\n";
	out << "# Total sectors:    " << log.totalSectors << "\n";
	out << "# Verified:         " << log.totalVerified
		<< " (" << std::fixed << std::setprecision(1)
		<< (log.totalSectors > 0 ? 100.0 * log.totalVerified / log.totalSectors : 0)
		<< "%)\n";
	out << "# Unsecure:         " << log.totalUnsecure << "\n";
	out << "# Total C2 errors:  " << log.totalC2Errors << "\n";
	out << "# Total duration:   " << std::fixed << std::setprecision(1)
		<< log.totalDurationSeconds << "s\n";
	out << "# Quality:          " << result.qualityAssessment << "\n";
	out << "# Confidence:       " << std::fixed << std::setprecision(1)
		<< result.securityConfidence << "%\n";
	if (result.byteRecoveredSectors > 0 || result.partialSectors > 0) {
		out << "# Byte-recovered:   " << result.byteRecoveredSectors
			<< " full, " << result.partialSectors << " partial, "
			<< result.unconfirmedBytes << " unconfirmed byte(s)\n";
		out << "# C2-disputed:      " << result.c2DisputedBytes
			<< " byte(s) across " << result.c2DisputedSectors << " sector(s)\n";
	}
	out << "#\n";

	WritePregapDetails(out, pregapDiagnostics);
	// Per-phase breakdown
	out << "# === Phase Breakdown ===\n";
	for (const auto& ps : log.phaseStats) {
		out << "# Phase " << ps.phase << ": "
			<< ps.sectorsProcessed << " processed, "
			<< ps.sectorsVerified << " verified, "
			<< ps.sectorsFailed << " failed, "
			<< std::fixed << std::setprecision(1) << ps.durationSeconds << "s"
			<< " (avg " << std::setprecision(2) << ps.avgReadTimeMs << "ms/sector)\n";
	}
	out << "#\n";

	// Sector-level CSV
	out << "LBA,Track,Phase,Passes,Matches,C2Errors,ReadTimeMs,Verified,Hash,"
		<< "RescuePasses,BytesConfirmed,C2DisputedBytes\n";

	for (const auto& e : log.entries) {
		out << e.lba << ","
			<< e.track << ","
			<< e.phase << ","
			<< e.passesUsed << ","
			<< e.matchCount << ","
			<< e.c2Errors << ","
			<< std::fixed << std::setprecision(2) << e.readTimeMs << ","
			<< (e.verified ? "YES" : "NO") << ","
			<< std::hex << std::setfill('0') << std::setw(8) << e.hash
			<< std::dec << std::setfill(' ') << ","
			<< e.rescuePasses << ","
			<< e.bytesConfirmed << ","
			<< e.c2DisputedBytes << "\n";
	}

	out.flush();
	return out.good();
}
