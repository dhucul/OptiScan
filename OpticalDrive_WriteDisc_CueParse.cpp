#define NOMINMAX
#include "OpticalDrive.h"
#include "ConsoleColors.h"
#include "WriteDiscInternal.h"
#include "ImageSource.h"
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <windows.h>

// ============================================================================
// Helper: Convert wide string to UTF-8 string (Windows API)
// ============================================================================
static std::string WideToUTF8(const std::wstring& wide) {
	if (wide.empty()) return std::string();
	int requiredSize = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
		wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
	if (requiredSize == 0) return std::string();

	std::string utf8(requiredSize, '\0');
	if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
		wide.data(), static_cast<int>(wide.size()), utf8.data(), requiredSize,
		nullptr, nullptr) == 0) return std::string();
	return utf8;
}

static bool UTF8ToWide(const std::string& utf8, std::wstring& wide) {
	wide.clear();
	if (utf8.empty()) return true;
	const int required = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
		utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
	if (required <= 0) return false;
	wide.resize(required);
	return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
		utf8.data(), static_cast<int>(utf8.size()), wide.data(), required) == required;
}

// ============================================================================
// Helper: Trim trailing whitespace and carriage returns from a wide string
// ============================================================================
static void TrimTrailing(std::wstring& s) {
	size_t end = s.find_last_not_of(L" \t\r\n");
	if (end != std::wstring::npos)
		s.erase(end + 1);
	else
		s.clear();
}

// Shared by Write Disc and the read-only post-copy assessment.
bool OpticalDrive::LoadWriteSource(const std::wstring& binFile,
    const std::wstring& cueFile, const std::wstring& /*subFile*/,
    std::vector<TrackWriteInfo>& tracks, DWORD& totalSectors,
    std::string& discTitle, std::string& discPerformer, std::string& discMCN, bool printLayout) {
    std::wstring referencedImage;
    std::string sourceError;
    std::error_code ec;
    if (!ResolveCueImage(cueFile, referencedImage, sourceError) ||
        !std::filesystem::equivalent(binFile, referencedImage, ec) || ec) {
        Console::Error("The selected BIN does not match the CUE FILE reference.\n");
        if (!sourceError.empty()) std::cout << sourceError << "\n";
        return false;
    }
	// Validate the complete source image before checking or erasing destination
	// media. Invalid inputs must never cause an existing CD-RW to be destroyed.
	std::ifstream binStream(binFile, std::ios::binary);
	if (!binStream.is_open()) {
		Console::Error("Cannot open .bin file: ");
		std::wcout << binFile << L"\n";
		return false;
	}
	binStream.seekg(0, std::ios::end);
	long long fileSize = binStream.tellg();
	binStream.close();

	constexpr DWORD PREGAP_SECTORS = 150;
	constexpr DWORD MAX_PROGRAM_SECTORS =
		static_cast<DWORD>((std::numeric_limits<int32_t>::max)()) -
		PREGAP_SECTORS;
	if (fileSize <= 0 || fileSize % AUDIO_SECTOR_SIZE != 0) {
		Console::Error("Invalid .bin file size; expected a non-empty whole number of sectors\n");
		return false;
	}
	const unsigned long long sectorCount =
		static_cast<unsigned long long>(fileSize / AUDIO_SECTOR_SIZE);
	if (sectorCount > MAX_PROGRAM_SECTORS) {
		Console::Error("Invalid .bin file size; sector count exceeds the write-address limit\n");
		return false;
	}
	totalSectors = static_cast<DWORD>(sectorCount);

	// Parse CUE sheet -- also extracts TITLE/PERFORMER/CATALOG for CD-Text and MCN
	if (!ParseCueSheet(cueFile, tracks, discTitle, discPerformer, discMCN, printLayout, totalSectors)) {
		Console::Error("Failed to parse CUE sheet\n");
		return false;
	}

	// Set the final audio boundary now that the BIN size is known. A non-zero
	// end on the last retained track means trailing data tracks were filtered.
	if (tracks.back().endLBA == (std::numeric_limits<DWORD>::max)()) {
		tracks.back().endLBA = totalSectors - 1;
	}
	else if (tracks.back().endLBA >= totalSectors) {
		Console::Error("CUE sheet extends beyond the end of the .bin file\n");
		return false;
	}
	else if (tracks.back().endLBA < totalSectors - 1) {
		const DWORD audioSectors = tracks.back().endLBA + 1;
		Console::Info("Trimming to audio content: ");
		std::cout << audioSectors << " of " << totalSectors << " sectors\n";
		totalSectors = audioSectors;
	}
	if (totalSectors > CueValidation::maxProgram) {
		Console::Error("Audio lead-out exceeds 99:59:74 absolute MSF.\n");
		return false;
	}
	// Validate every range after any enhanced-CD trim. This also catches
	// unsigned underflow produced by a malformed INDEX 00 before any writer can
	// turn it into a huge stream or silently pad a short BIN read with zeroes.
	for (size_t i = 0; i < tracks.size(); ++i) {
		const auto& track = tracks[i];
		if (track.trackNumber < 1 || track.trackNumber > 99 ||
			(i > 0 && track.trackNumber <= tracks[i - 1].trackNumber)) {
			Console::Error("CUE sheet contains an invalid or non-increasing track number\n");
			return false;
		}
		if (track.startLBA >= totalSectors ||
			track.endLBA < track.startLBA ||
			track.endLBA >= totalSectors) {
			Console::Error("CUE track ");
			std::cout << track.trackNumber
				<< " has a sector range outside the .bin file\n";
			return false;
		}
		if (track.hasPregap && track.pregapLBA > track.startLBA) {
			Console::Error("CUE track ");
			std::cout << track.trackNumber << " has an invalid pregap boundary\n";
			return false;
		}
	}

    return true;
}

// ============================================================================
// ParseCueSheet - Parse CUE file to extract track information with pregaps
// ============================================================================
bool OpticalDrive::ParseCueSheet(const std::wstring& cueFile,
	std::vector<TrackWriteInfo>& tracks) {
	std::string discTitle, discPerformer, discMCN;
	return ParseCueSheet(cueFile, tracks, discTitle, discPerformer, discMCN);
}

bool OpticalDrive::ParseCueSheet(const std::wstring& cueFile,
	std::vector<TrackWriteInfo>& tracks,
	std::string& discTitle, std::string& discPerformer,
	std::string& discMCN, bool printLayout, DWORD imageSectors) {

	tracks.clear();
	discTitle.clear();
	discPerformer.clear();
	discMCN.clear();
	std::ifstream rawFile(cueFile, std::ios::binary);
	std::string cueBytes;
	if (!CueValidation::Read(rawFile, cueBytes) || cueBytes.find('\0') != cueBytes.npos) {
		Console::Error("Empty, oversized (16 MiB limit), changing or invalid CUE sheet.\n");
		return false;
	}
	if (cueBytes.size() >= 3 && static_cast<unsigned char>(cueBytes[0]) == 0xEF &&
		static_cast<unsigned char>(cueBytes[1]) == 0xBB &&
		static_cast<unsigned char>(cueBytes[2]) == 0xBF) {
		cueBytes.erase(0, 3);
	}
	std::wstring cueText;
	if (!UTF8ToWide(cueBytes, cueText)) {
		Console::Error("CUE sheet is not valid UTF-8\n");
		return false;
	}
	std::wistringstream file(cueText);

	std::wstring line;
	TrackWriteInfo currentTrack = {};
	currentTrack.hasPregap = false;
	bool inTrack = false;
	int fileCount = 0;
	bool hasStart = false;
	bool seenData = false;
	int previousIndex = -1;
	DWORD previousTime = 0;
	size_t lineNo = 0;
	auto fail = [&](const char* reason) {
		tracks.clear();
		Console::Error("Invalid CUE: ");
		std::cerr << "line " << lineNo << ": " << reason << '\n';
		return false;
	};
	auto finish = [&]() {
		if (!inTrack) return true;
		if (!hasStart) return fail("missing INDEX 01");
		tracks.push_back(currentTrack);
		return true;
	};
	auto extractQuoted = [](const std::wstring& ln) -> std::string {
		const auto first = ln.find(L'"');
		if (first == ln.npos) return {};
		const auto last = ln.find(L'"', first + 1);
		if (last == ln.npos) return {};
		return WideToUTF8(ln.substr(first + 1, last - first - 1));
	};

	while (std::getline(file, line)) {
		++lineNo;
		// Trim leading whitespace
		size_t start = line.find_first_not_of(L" \t");
		if (start == std::wstring::npos) continue;
		line = line.substr(start);

		// Trim trailing whitespace and stray CR (handles mixed line endings)
		TrimTrailing(line);
		if (line.empty()) continue;

		std::wistringstream row(line);
		std::wstring keyword, extra;
		row >> keyword;
		std::transform(keyword.begin(), keyword.end(), keyword.begin(), ::towupper);
		if (keyword == L"FILE") {
			if (inTrack) return fail("unexpected FILE after TRACK");
			fileCount++;
			if (fileCount > 1) {
				Console::Error("Multi-file CUE sheets are not supported\n");
				tracks.clear();
				return false;
			}
		}
		else if (keyword == L"CATALOG" && !inTrack) {
			std::wstring catalog;
			row >> catalog;
			if (catalog.size() != 13 || catalog.find_first_not_of(L"0123456789") != catalog.npos || (row >> extra))
				return fail("CATALOG must have exactly 13 digits");
			discMCN = WideToUTF8(catalog);
		}
		else if (keyword == L"TRACK") {
			if (!fileCount) return fail("TRACK before FILE");
			if (!finish()) return false;
			currentTrack = {};
			previousIndex = -1;
			hasStart = false;
			std::wstring number, mode;
			if (!(row >> number >> mode) || (row >> extra) ||
				!CueValidation::Number(number, currentTrack.trackNumber) || !currentTrack.trackNumber ||
				currentTrack.trackNumber != static_cast<int>(tracks.size()) + 1)
				return fail("expected consecutive TRACK numbers starting at 01");
			std::transform(mode.begin(), mode.end(), mode.begin(), ::towupper);
			if (mode == L"AUDIO") currentTrack.dataMode = 0;
			else if (mode == L"MODE1/2352") currentTrack.dataMode = 1;
			else if (mode == L"MODE2/2352") currentTrack.dataMode = 2;
			else return fail("unsupported track mode");
			currentTrack.isAudio = currentTrack.dataMode == 0;
			if (seenData && currentTrack.isAudio) return fail("audio follows a data track");
			seenData |= !currentTrack.isAudio;
			inTrack = true;
		}
		else if (keyword == L"TITLE") {
			std::string val = extractQuoted(line);
			if (!val.empty()) {
				if (inTrack)
					currentTrack.title = val;
				else
					discTitle = val;
			}
		}
		else if (keyword == L"PERFORMER") {
			std::string val = extractQuoted(line);
			if (!val.empty()) {
				if (inTrack)
					currentTrack.performer = val;
				else
					discPerformer = val;
			}
		}
		else if (keyword == L"INDEX") {
			if (!inTrack) return fail("INDEX before TRACK");
			int indexNum = 0;
			std::wstring number, time;
			uint32_t lba = 0;
			std::string error;
			if (!(row >> number >> time) || (row >> extra) ||
				!CueValidation::Number(number, indexNum) || !CueValidation::Time(time, lba, error))
				return fail("expected INDEX number MM:SS:FF");
			if (lba >= imageSectors) return fail("index at or beyond end of BIN");
			if (indexNum <= previousIndex || (indexNum > 1 && !hasStart) ||
				(previousIndex >= 0 && lba <= previousTime))
				return fail("duplicate, inverted or misplaced index");
			if (!tracks.empty() && lba <= previousTime)
				return fail("index overlaps the preceding track");
			previousIndex = indexNum;
			previousTime = lba;
			if (indexNum == 0) {
				currentTrack.pregapLBA = lba;
				currentTrack.hasPregap = true;
			} else if (indexNum == 1) {
				hasStart = true;
				currentTrack.startLBA = lba;
			} else Console::Warning("CUE sub-index omitted from the two-index layout.\n");
		}
		else if (keyword == L"ISRC" && inTrack) {
			std::wstring code;
			if (!(row >> code) || (row >> extra) || code.size() != 12 ||
				code.find_first_not_of(L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") != code.npos)
				return fail("invalid ISRC length or characters");
			currentTrack.isrcCode = WideToUTF8(code);
		}
		else if (keyword == L"PREGAP" || keyword == L"POSTGAP") {
			return fail("this BIN writer cannot synthesize gaps; provide a materialized image");
		}
		else if (keyword == L"FLAGS" && inTrack) {
			std::wstring flag;
			if (!(row >> flag)) return fail("empty FLAGS command");
			do {
				std::transform(flag.begin(), flag.end(), flag.begin(), ::towupper);
				if (flag == L"PRE") currentTrack.preEmphasis = true;
				else if (flag == L"DCP" || flag == L"4CH" || flag == L"SCMS")
					Console::Warning("Unsupported CUE track flag omitted.\n");
				else return fail("unknown track flag");
			} while (row >> flag);
		}
		else if (keyword != L"REM" && keyword != L"SONGWRITER" && keyword != L"CDTEXTFILE")
			return fail("unknown or misplaced CUE directive");
	}

	if (!finish()) return false;

	if (fileCount == 0) {
		Console::Error("No FILE directive found in CUE sheet\n");
		tracks.clear();
		return false;
	}

	// Validate parsed tracks
	if (tracks.empty()) {
		Console::Error("No tracks found in CUE sheet\n");
		return false;
	}

	// Compute endLBA for all tracks except the last.
	// Must happen BEFORE data track removal so the last audio track inherits
	// the earliest data-owned sector (including INDEX 00) as its boundary.
	for (size_t i = 0; i < tracks.size(); i++) {
		if (i + 1 < tracks.size()) {
			tracks[i].endLBA = tracks[i + 1].hasPregap
				? tracks[i + 1].pregapLBA - 1
				: tracks[i + 1].startLBA - 1;
		}
	}
	// Zero is a valid end for a one-sector track, so use an unambiguous sentinel
	// for the original final track whose boundary depends on the BIN size.
	tracks.back().endLBA = (std::numeric_limits<DWORD>::max)();

	// Remove non-audio tracks (enhanced CDs have a data session that cannot
	// be written back as part of an audio disc image).
	if (!tracks.front().isAudio) {
		Console::Error("CUE begins with a data track; audio-only writing cannot preserve its LBA layout\n");
		tracks.clear();
		return false;
	}
	auto it = std::remove_if(tracks.begin(), tracks.end(),
		[](const TrackWriteInfo& t) { return !t.isAudio; });
	size_t removed = std::distance(it, tracks.end());
	tracks.erase(it, tracks.end());
	if (removed > 0) {
		Console::Warning("Skipped ");
		std::cout << removed << " data track(s) (audio-only write)\n";
	}

	if (tracks.empty()) {
		Console::Error("No audio tracks found in CUE sheet\n");
		return false;
	}

	if (!printLayout) return true;
	Console::Success("Parsed CUE sheet: ");
	std::cout << tracks.size() << " tracks\n";

	if (!discTitle.empty() || !discPerformer.empty()) {
		Console::Info("CD-Text: ");
		if (!discPerformer.empty()) std::cout << discPerformer;
		if (!discPerformer.empty() && !discTitle.empty()) std::cout << " - ";
		if (!discTitle.empty()) std::cout << discTitle;
		std::cout << "\n";
	}

	for (const auto& t : tracks) {
		Console::Info("  Track ");
		std::cout << std::setw(2) << t.trackNumber << ": LBA "
			<< std::setw(6) << t.startLBA << " - ";
		// The last track's endLBA isn't known until the BIN size is read
		// (set later in WriteDisc), so show a placeholder instead of 0.
		if (t.endLBA == (std::numeric_limits<DWORD>::max)())
			std::cout << "   end";
		else
			std::cout << std::setw(6) << t.endLBA;
		if (t.hasPregap && t.startLBA >= t.pregapLBA) {
			std::cout << " (pregap at " << std::setw(6) << t.pregapLBA
				<< ", " << std::setw(3) << (t.startLBA - t.pregapLBA) << " frames)";
		}
		if (!t.title.empty()) {
			std::cout << " \"" << t.title << "\"";
		}
		std::cout << "\n";
	}

	return true;
}
