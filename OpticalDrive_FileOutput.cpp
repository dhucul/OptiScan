#define NOMINMAX
#include "OpticalDrive.h"
#include "ScanMeasurementReporting.h"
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

void WriteCueTracks(std::ostream& cue, const DiscInfo& disc, bool alternate, bool binary) {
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
			// Both Q markers can lie after the TOC start. Offset each from
			// the image extent, and advance only by the actual sector count.
			if (alternate && t.HasAlternateQIndexes()) {
				WriteCueTime(cue, "INDEX 00", off + (t.qIndexes->index00LBA - t.pregapLBA));
				WriteCueTime(cue, "INDEX 01", off + (t.qIndexes->index01LBA - t.pregapLBA));
			}
			else {
				if (gap) WriteCueTime(cue, "INDEX 00", off);
				WriteCueTime(cue, "INDEX 01", off + gap);
			}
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

constexpr char SubchannelBanner[] = "REM Subchannel indexes. Disc IDs refer to the original TOC.";

enum class CompanionState { Missing, Generated, Other, Unreadable };

CompanionState InspectCompanion(const std::filesystem::path& path) {
	const DWORD attributes = GetFileAttributesW(path.c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES)
		return GetLastError() == ERROR_FILE_NOT_FOUND ? CompanionState::Missing : CompanionState::Unreadable;
	if (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) return CompanionState::Other;
	std::ifstream in(path);
	if (!in) return CompanionState::Unreadable;
	char line[sizeof(SubchannelBanner) + 1]{};
	in.getline(line, sizeof(line));
	if (in.bad()) return CompanionState::Unreadable;
	return in && std::string_view(line) == SubchannelBanner ? CompanionState::Generated : CompanionState::Other;
}

bool IsGeneratedCompanion(const std::filesystem::path& path) {
	return InspectCompanion(path) == CompanionState::Generated;
}

bool StageCueSheets(ArtifactTransaction& transaction, const DiscInfo& disc,
	const std::filesystem::path& primary, const std::string& header, bool binary) {
	auto stage = [&](const std::filesystem::path& target, bool alternate) {
		std::ofstream cue(transaction.Stage(target, alternate ? IsGeneratedCompanion : nullptr));
		if (!cue) return false;
		if (alternate) cue << SubchannelBanner << "\n";
		cue << header;
		WriteCueTracks(cue, disc, alternate, binary);
		cue.close();
		return cue.good();
	};
	if (!stage(primary, false)) return false;
	const auto companion = primary.parent_path() / (primary.stem().wstring() + L"_subchannel.cue");
	const auto state = InspectCompanion(companion);
	if (state == CompanionState::Unreadable) return false;
	if (disc.HasSubchannelCue()) {
		if (state == CompanionState::Other) {
			std::wcerr << L"Cannot overwrite " << companion.wstring() << L". Choose another output name.\n";
			return false;
		}
		return stage(companion, true);
	}
	// Retire only our own generated companion, together with the image.
	return state != CompanionState::Generated || transaction.StageRemoval(companion, IsGeneratedCompanion);
}
}

// ============================================================================
// File Output
// ============================================================================

bool OpticalDrive::SaveToFile(const DiscInfo& disc, const std::wstring& base) {
	ArtifactTransaction transaction{std::filesystem::path(base)};
	// Calculate and display original disc IDs for verification
	uint32_t originalDiscID1 = AccurateRip::CalculateDiscID1(disc);
	uint32_t originalDiscID2 = AccurateRip::CalculateDiscID2(disc);
	uint32_t originalCDDB = AccurateRip::CalculateCDDBID(disc);

	std::cout << "\n=== IMPORTANT: Original Disc AccurateRip IDs ===\n";
	std::cout << "These IDs are from the ORIGINAL disc TOC.\n";
	std::cout << "Burned copies will have DIFFERENT IDs but identical audio.\n";
	std::cout << "  Disc ID 1: " << std::hex << std::setfill('0')
		<< std::setw(8) << originalDiscID1 << std::dec << std::setfill(' ') << "\n";
	std::cout << "  Disc ID 2: " << std::hex << std::setfill('0')
		<< std::setw(8) << originalDiscID2 << std::dec << std::setfill(' ') << "\n";
	std::cout << "  CDDB ID:   " << std::hex << std::setfill('0')
		<< std::setw(8) << originalCDDB << std::dec << std::setfill(' ') << "\n";
	std::cout << "These IDs are saved in the .cue file for reference.\n\n";

	std::ofstream img(transaction.Stage(base + L".bin"), std::ios::binary);
	if (!img) return false;

	std::ofstream sub;
	if (disc.includeSubchannel) {
		sub.open(transaction.Stage(base + L".sub"), std::ios::binary);
		if (!sub) return false;
	}

	std::vector<std::wstring> pregapFiles;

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
			std::ofstream pregapFile(transaction.Stage(pregapPath), std::ios::binary);
			if (!pregapFile) return false;
			std::wstring pregapSubPath = base + L"_track" +
				std::to_wstring(t.trackNumber) + L"_pregap.sub";
			std::ofstream pregapSub;
			if (disc.includeSubchannel) {
				pregapSub.open(transaction.Stage(pregapSubPath), std::ios::binary);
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
			pregapFiles.push_back(pregapPath);
			if (disc.includeSubchannel) {
				pregapSub.close();
				if (!pregapSub.good()) return false;
				pregapFiles.push_back(pregapSubPath);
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

	if (!StageCueSheets(transaction, disc, base + L".cue", cue.str(), true)) return false;
	img.close();
	if (!img.good()) return false;
	if (sub.is_open()) { sub.close(); if (!sub.good()) return false; }
	if (!transaction.Commit()) return false;
	std::cout << "\n=== Files Created ===\n";
	std::wcout << L"  " << base << L".bin\n";
	if (disc.includeSubchannel) std::wcout << L"  " << base << L".sub\n";
	std::wcout << L"  " << base << L".cue\n";
	if (disc.HasSubchannelCue()) std::wcout << L"  " << base << L"_subchannel.cue\n";

	for (const auto& pf : pregapFiles) {
		std::wcout << L"  " << pf << L"\n";
	}

	return true;
}

bool OpticalDrive::SaveBlerLog(const BlerResult& result, const std::wstring& filename) {
	std::ofstream log(std::filesystem::path(filename), std::ios::out | std::ios::trunc);
	if (!log) return false;

	// --- Summary section (commented for CSV parsers, readable for humans) ---
	log << "# ==============================\n";
	log << "# BLER Quality Scan Log\n";
	log << "# ==============================\n";
	log << "#\n";
	log << "# Quality Rating:        ";
	if (result.HasConfirmedFailure())
		log << "BAD";
	else if (!result.CanAssessC2() && !result.c1.RateAvailable()) {
		log << "INCOMPLETE (";
		if (!result.HasC1Observations()) log << "C1 not measured";
		else if (!result.hasC1Data || !result.c1.verified) log << "C1 recorded but unverified";
		else log << "C1 recorded; rate unavailable";
		log << (result.c2PointerDataRecorded ? "; C2 unverified)" : "; C2 not measured)");
	}
	else {
		log << result.qualityRating;
		if (!result.CanAssessC2())
			log << (result.c2PointerDataRecorded
				? " (C1 quality only; C2 is not verified)"
				: " (C1 quality only; C2 was not measured)");
	}
	log << "\n";
	log << "# Measurement Method:    "
		<< (result.measurementMethod.empty() ? "unspecified" : result.measurementMethod) << "\n";
	log << "# C2 Measurement:        "
		<< result.C2MeasurementLabel() << "\n";
	if (!result.CanAssessC2()) PrintUnverifiedC2Summary(log, result, "# ", false);
	log << "# Total Sectors:         " << result.totalSectors << "\n";
	log << "# Disc Length:           "
		<< (result.totalSeconds / 60) << ":"
		<< std::setfill('0') << std::setw(2) << (result.totalSeconds % 60)
		<< std::setfill(' ') << " (mm:ss)\n";
	log << "#\n";
	log << "# --- Error Statistics ---\n";
	PrintMethodC1Summary(log, result, "# ");
	if (result.c2Unverified && result.c2PointerDataRecorded) {
		log << "# Total C2 Errors:       " << result.totalC2Errors << " (reported; detection unverified)\n";
		log << "# Sectors with C2:       " << result.totalC2Sectors << " (reported)\n";
		log << "# Avg C2/sec:            " << result.avgC2PerSecond << " (reported)\n";
		log << "# Max C2/sec:            " << result.maxC2PerSecond << " (reported)\n";
		log << "# Max C2 in One Sector:  " << result.maxC2InSingleSector << " (reported)\n";
		log << "# Longest Error Run:     " << result.consecutiveErrorSectors << " (reported)\n";
	}
	else if (!result.c2PointerDataRecorded) {
		log << "# Total C2 Errors:       N/A (not measured)\n";
		log << "# Sectors with C2:       N/A (not measured)\n";
		log << "# Avg C2/sec:            N/A (not measured)\n";
		log << "# Max C2/sec:            N/A (not measured)\n";
		log << "# Max C2 in One Sector:  N/A (not measured)\n";
		log << "# Longest Error Run:     N/A (not measured)\n";
	}
	else {
		log << "# Total C2 Errors:       " << result.totalC2Errors << " bits\n";
		log << "# Sectors with C2:       " << result.totalC2Sectors;
		if (result.totalSectors > 0)
			log << " (" << std::fixed << std::setprecision(3)
			<< (result.totalC2Sectors * 100.0 / result.totalSectors) << "%)";
		log << "\n";
		log << "# Avg C2/sec:            " << std::fixed << std::setprecision(2)
			<< result.avgC2PerSecond << "\n";
		log << "# Max C2/sec:            " << result.maxC2PerSecond << "\n";
		log << "# Max C2 in One Sector:  " << result.maxC2InSingleSector;
		if (result.maxC2InSingleSector > 0) log << " (LBA " << result.worstSectorLBA << ")";
		log << "\n";
		log << "# Longest Error Run:     " << result.consecutiveErrorSectors << " sectors\n";
	}
	log << "# Read Failures:         " << result.totalReadFailures << "\n";
	if (result.pioneerVendorQuality) {
		log << "# Pioneer E22 Total:     " << result.pioneerE22Total << " (diagnostic; not C2)\n";
		ScanQuality::PrintCounterSummary(log, "Pioneer E22", result.pioneerE22Observations, "# ");
		log << "# Pioneer E22 Rating:    " << result.pioneerE22Rating << "\n";
		if (result.pioneerCdCheckRun || result.pioneerCdCheckPartial) {
			log << "# Uncorrectable CD Check: "
				<< PioneerCdCheckStatus(result)
				<< " (C1 uncorr=" << result.pioneerCdCheckC1Frames
				<< " frames, C2 uncorr=" << result.pioneerCdCheckC2Bytes
				<< " bytes, worst window)\n";
		}
		else {
			log << "# Uncorrectable CD Check: NOT MEASURED\n";
		}
	}
	log << "#\n";
	log << "# --- Observed Read Result (not Red Book compliance) ---\n";
	if (result.c2Unverified && result.c2PointerDataRecorded)
		log << "# C2 Result:             Reported readings only; C2 detection unverified\n";
	else if (!result.c2PointerDataRecorded)
		log << "# C2 Result:             N/A - no verified C2 measurement\n";
	else
		log << "# C2 Result:             "
			<< ((result.totalC2Errors == 0 && result.totalReadFailures == 0) ? "NO C2 ACTIVITY OBSERVED" : "C2 ACTIVITY OR READ FAILURE") << "\n";
	log << "#\n";

	// --- Zone stats ---
	log << "# --- Zone Error Rates ---\n";
	if (!result.CanAssessC2()) {
		log << "# C2 zone assessment unavailable: error detection is unverified or not measured by this method.\n#\n";
	}
	else {
	log << "# Inner  (0-33%):        " << std::fixed << std::setprecision(2)
		<< result.zoneStats.InnerErrorRate() << "% ("
		<< result.zoneStats.innerErrors << "/" << result.zoneStats.innerSectors << ")\n";
	log << "# Middle (33-66%):       " << std::fixed << std::setprecision(2)
		<< result.zoneStats.MiddleErrorRate() << "% ("
		<< result.zoneStats.middleErrors << "/" << result.zoneStats.middleSectors << ")\n";
	log << "# Outer  (66-100%):      " << std::fixed << std::setprecision(2)
		<< result.zoneStats.OuterErrorRate() << "% ("
		<< result.zoneStats.outerErrors << "/" << result.zoneStats.outerSectors << ")\n";
	log << "#\n";
	}

	// --- Error clusters ---
	if (!result.errorClusters.empty()) {
		log << "# --- Error Clusters (" << result.errorClusters.size() << " total) ---\n";
		log << "# Largest Cluster: " << result.largestClusterSize << " sectors\n";
		log << "# Edge Concentration: " << (result.hasEdgeConcentration ? "YES" : "NO") << "\n";
		log << "# Progressive Pattern: " << (result.hasProgressivePattern ? "YES" : "NO") << "\n";
		log << "#\n";
		log << "# ClusterIndex,StartLBA,EndLBA,SectorCount,ErrorCount\n";
		for (size_t i = 0; i < result.errorClusters.size(); i++) {
			const auto& c = result.errorClusters[i];
			log << "# " << i << "," << c.startLBA << "," << c.endLBA
				<< "," << c.size() << "," << c.errorCount << "\n";
		}
		log << "#\n";
	}

	// --- Per-second CSV data ---
	log << "# C1Interval,LBA,CoveredSectors,RawCount,ErrorsPerSecond\n";
	for (const auto& sample : result.c1Samples) {
		log << "# C1Interval," << sample.lba << ",";
		if (sample.sectors > 0) log << sample.sectors;
		log << "," << sample.errors << ",";
		if (result.c1.RateAvailable() && sample.sectors > 0)
			log << std::fixed << std::setprecision(4) << sample.errors * 75.0 / sample.sectors;
		log << "\n";
	}

	log << "# ==============================\n";
	log << (!result.CanAssessC2() ? "# Per-Sample Measured Quality Counts\n" : "# Per-Second C2 Error Data\n");
	log << "# ==============================\n";
	if (!result.CanAssessC2()) {
		if (result.c2PointerDataRecorded) {
			log << "# Recorded pointer readings; zero does not establish a clean-disc result.\n";
			log << "Time,Second,LBA,C2_Reported,DetectionVerified\n";
			const size_t count = std::min(result.perSecondC2.size(),
				static_cast<size_t>(std::max(0, result.totalSeconds)));
			for (size_t i = 0; i < count; ++i) {
				const auto& sample = result.perSecondC2[i];
				log << (i / 60) << ":" << std::setfill('0') << std::setw(2) << (i % 60)
					<< std::setfill(' ') << "," << i << "," << sample.first
					<< "," << sample.second << ",0\n";
			}
		}
		else if (result.pioneerVendorQuality) {
			log << "Time,Second,LBA,C1,PioneerE22\n";
			size_t count = std::max(result.perSecondC1.size(), result.perSecondPioneerE22.size());
			for (size_t i = 0; i < count; i++) {
				DWORD lba = i < result.perSecondC1.size() ? result.perSecondC1[i].first
					: result.perSecondPioneerE22[i].first;
				int c1 = i < result.perSecondC1.size() ? result.perSecondC1[i].second : 0;
				int e22 = i < result.perSecondPioneerE22.size() ? result.perSecondPioneerE22[i].second : 0;
				log << (lba / 75 / 60) << ":" << std::setfill('0') << std::setw(2) << (lba / 75 % 60)
					<< std::setfill(' ') << "," << (lba / 75) << "," << lba << "," << c1 << "," << e22 << "\n";
			}
		}
		else if (result.HasC1Observations() && !result.perSecondC1.empty()) {
			log << "Time,Second,LBA,C1\n";
			for (size_t i = 0; i < result.perSecondC1.size(); i++)
				log << (result.perSecondC1[i].first / 75 / 60) << ":" << std::setfill('0') << std::setw(2) << (result.perSecondC1[i].first / 75 % 60)
					<< std::setfill(' ') << "," << (result.perSecondC1[i].first / 75) << "," << result.perSecondC1[i].first
					<< "," << result.perSecondC1[i].second << "\n";
		}
		else {
			log << "# No verified per-second C2 data is available.\n";
		}
		log.flush();
		return log.good();
	}
	log << "# (only seconds with non-zero errors)\n";

	// Count how many seconds have errors
	bool hasErrors = false;
	for (size_t i = 0; i < result.perSecondC2.size(); i++) {
		if (result.perSecondC2[i].second > 0) {
			hasErrors = true;
			break;
		}
	}

	if (hasErrors) {
		log << "Time,Second,LBA,C2_Errors\n";

		for (size_t i = 0; i < result.perSecondC2.size(); i++) {
			int c2 = result.perSecondC2[i].second;
			if (c2 == 0) continue;  // skip clean seconds

			int minutes = static_cast<int>(i) / 60;
			int seconds = static_cast<int>(i) % 60;
			DWORD lba = static_cast<DWORD>(result.perSecondC2[i].first);

			log << minutes << ":" << std::setfill('0') << std::setw(2) << seconds
				<< std::setfill(' ')
				<< "," << i
				<< "," << lba
				<< "," << c2 << "\n";
		}
	}
	else {
		log << "# No errors detected. All " << result.perSecondC2.size()
			<< " seconds read cleanly with zero C2 errors.\n";
	}

	log.flush();
	return log.good();
}

// Keep diagnostics in comment lines so the sector data remains valid CSV.
static void WritePregapDetails(std::ostream& out, const std::string& details) {
	if (details.empty()) return;
	out << "# === Pregap scan ===\n";
	std::istringstream lines(details);
	for (std::string line; std::getline(lines, line); ) out << "# " << line << '\n';
	out << "#\n";
}

bool OpticalDrive::SaveReadLog(const DiscInfo& disc, const std::wstring& filename) {
	if (disc.readLog.empty()) {
		return false;
	}

	std::ofstream log(std::filesystem::path(filename), std::ios::out | std::ios::trunc);
	if (!log) {
		return false;
	}

	log << "# Sector Read Log\n";
	WritePregapDetails(log, disc.pregapDiagnostics);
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

	return StageCueSheets(transaction, disc, cueOutputPath, cue.str(), false) && transaction.Commit();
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
