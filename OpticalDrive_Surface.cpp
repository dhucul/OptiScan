#define NOMINMAX
#include "OpticalDrive.h"
#include "ArtifactTransaction.h"
#include "InterruptHandler.h"
#include "PioneerVendor.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <iomanip>
#include <locale>
#include <optional>
#include <string_view>
#include <vector>

// ============================================================================
// Surface Mapping & Lead Area Checks
// ============================================================================

bool OpticalDrive::CheckLeadAreas(DiscInfo& disc, int scanSpeed) {
	std::cout << "\n=== Lead Boundary Sample Check ===\n";
	ScopedDriveSpeed restoreSpeed(m_drive);
	if (!m_drive.CheckC2Support()) return false;

	// Validate disc structure
	if (disc.leadOutLBA == 0) {
		std::cout << "ERROR: Invalid disc structure (no lead-out defined).\n";
		return false;
	}

	m_drive.SetSpeed(scanSpeed);

	int leadInErrors = 0, leadOutErrors = 0;
	int leadInScanned = 0, leadOutScanned = 0;
    int leadInFailed = 0, leadOutFailed = 0;
	std::vector<BYTE> buf(AUDIO_SECTOR_SIZE);

	// ── Lead-in check ───────────────────────────────────────────────────────
	// Sample the accessible pre-program audio boundary at negative LBAs.
	// If overread is unavailable, use the first 150 program-area sectors as
	// a proxy. Neither path validates the actual lead-in TOC.
	bool canOverreadLeadIn = m_drive.TestOverread(/*leadIn=*/true);

	if (canOverreadLeadIn) {
		std::cout << "  Scanning pre-program boundary samples (LBA -150 to -1)...\n";
		for (int lba = -150; lba < 0; lba++) {
			if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
				m_drive.SetSpeed(0);
				return false;
			}
			int c2 = 0;
			if (m_drive.ReadSectorWithC2(static_cast<DWORD>(lba), buf.data(), nullptr, c2)) {
				leadInScanned++;
				if (c2 > 0) leadInErrors++;
			} else { leadInFailed++; }
		}
	}
	else {
		std::cout << "  Drive does not support lead-in overread.\n";
		std::cout << "  Scanning pregap area (LBA 0-149) as inner-edge proxy...\n";
		for (DWORD lba = 0; lba < 150; lba++) {
			if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
				m_drive.SetSpeed(0);
				return false;
			}
			int c2 = 0;
			if (m_drive.ReadSectorWithC2(lba, buf.data(), nullptr, c2)) {
				leadInScanned++;
				if (c2 > 0) leadInErrors++;
			} else { leadInFailed++; }
		}
	}

	// ── Lead-out check ──────────────────────────────────────────────────────
	// Scan the last 150 sectors of the program area (just before the lead-out
	// marker).  Guard against overlap with the lead-in/pregap scan above.
	DWORD leadOutStart = disc.leadOutLBA;
	DWORD minLeadOut = canOverreadLeadIn ? 0 : 150;  // avoid re-scanning pregap
	leadOutStart = (leadOutStart > 150) ? (leadOutStart - 150) : minLeadOut;
	if (leadOutStart < minLeadOut) leadOutStart = minLeadOut;
	DWORD leadOutEnd = disc.leadOutLBA;

	std::cout << "  Scanning program-area end proxy (LBA " << leadOutStart << "-" << (leadOutEnd - 1) << ")...\n";
	for (DWORD lba = leadOutStart; lba < leadOutEnd; lba++) {
		if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
			m_drive.SetSpeed(0);
			return false;
		}
		int c2 = 0;
		if (m_drive.ReadSectorWithC2(lba, buf.data(), nullptr, c2)) {
			leadOutScanned++;
			if (c2 > 0) leadOutErrors++;
		} else { leadOutFailed++; }
	}

	m_drive.SetSpeed(0);

	std::cout << "\n  Scope: boundary samples only. Actual lead-in TOC and lead-out areas were NOT VERIFIED.\n";
	// ── Results ─────────────────────────────────────────────────────────────
	std::cout << "\n--- Lead Area Results ---\n";

	std::cout << "  Inner boundary  ";
	if (canOverreadLeadIn)
		std::cout << "(LBA -150 to -1):        ";
	else
		std::cout << "(pregap LBA 0-149):      ";
	std::cout << leadInScanned << " sectors read, " << leadInErrors << " errors";
	if (leadInScanned == 0) std::cout << "  [SKIP - no sectors readable]";
	else if (leadInErrors == 0 && leadInFailed == 0) std::cout << "  [OK]";
	else std::cout << "  [WARN - sample read errors; cause unconfirmed]";
	std::cout << "\n";

	std::cout << "  Program-area end proxy:       "
		<< leadOutScanned << " sectors read, " << leadOutErrors << " errors";
	if (leadOutScanned == 0) std::cout << "  [SKIP - no sectors readable]";
	else if (leadOutErrors == 0 && leadOutFailed == 0) std::cout << "  [OK]";
	else std::cout << "  [WARN - sample read errors; cause unconfirmed]";
	std::cout << "\n";

    if (leadInFailed > 0 || leadOutFailed > 0 || leadInScanned == 0 || leadOutScanned == 0) {
        std::cout << "\n  INCOMPLETE: " << leadInFailed << " inner and " << leadOutFailed
                  << " outer reads failed. Lead-area health could not be established.\n";
        return false;
    }
	if (leadInErrors > 0 || leadOutErrors > 0) {
		std::cout << "\n  Errors were observed in boundary samples; their physical cause is unconfirmed.\n";
		return true;
	}
	else {
		std::cout << "\n  No C2 activity reported in the boundary samples. Unmeasured lead areas remain unknown.\n";
		return true;
	}
}

namespace {
constexpr int kUnscanned = -2, kReadFailed = -1;

// The embedded view receives numeric values only. Each run is [length, reading]
// in absolute LBA order, including data tracks and other unmeasured gaps.
bool WriteSurfaceView(std::ostream& out, const DiscInfo& disc, const std::vector<int>& readings,
	double velocity, double pitch) {
	const HRSRC resource = FindResourceW(nullptr, L"SURFACE_MAP", RT_RCDATA);
	if (!resource) return false;
	const HGLOBAL handle = LoadResource(nullptr, resource);
	const char* bytes = handle ? static_cast<const char*>(LockResource(handle)) : nullptr;
	if (!bytes) return false;
	const std::string_view view(bytes, SizeofResource(nullptr, resource));
	constexpr std::string_view marker = "/*OPTISCAN_DATA*/";
	const auto position = view.find(marker);
	if (position == std::string_view::npos) return false;

	out.imbue(std::locale::classic());
	out << view.substr(0, position) << std::setprecision(15)
		<< "{\"velocity\":" << velocity << ",\"pitch\":" << pitch << ",\"tracks\":[";
	bool first = true;
	for (const auto& t : disc.tracks) {
		if (!t.isAudio) continue;
		if (!first) out << ',';
		first = false;
		out << '[' << t.trackNumber << ',' << (t.trackNumber == 1 ? 0 : t.pregapLBA)
			<< ',' << t.startLBA << ',' << t.endLBA << ']';
	}
	out << "],\"runs\":[";
	for (size_t i = 0; i < readings.size();) {
		size_t end = i + 1;
		while (end < readings.size() && readings[end] == readings[i]) ++end;
		if (i) out << ',';
		out << '[' << end - i << ',' << readings[i] << ']';
		i = end;
	}
	out << "]}" << view.substr(position + marker.size());
	return out.good();
}
}

bool OpticalDrive::GenerateSurfaceMap(DiscInfo& disc, const std::wstring& filename, int scanSpeed) {
	std::cout << "\n=== Generating Disc Surface Map ===\n";
	// Keep physical addresses intact across mixed-mode and multi-session gaps.
	constexpr DWORD maxSectors = 450000;
	DWORD length = disc.leadOutLBA, audioEnd = 0, nextLBA = 0;
	for (const auto& t : disc.tracks) {
		const DWORD start = t.isAudio ? (t.trackNumber == 1 ? 0 : t.pregapLBA) : t.startLBA;
		if (t.endLBA >= maxSectors || start > t.endLBA || start < nextLBA) {
			Console::Error("Invalid or overlapping track ranges. Cannot place sectors on the map.\n");
			return false;
		}
		nextLBA = t.endLBA + 1;
		length = std::max(length, nextLBA);
		if (t.isAudio) audioEnd = nextLBA;
	}
	if (!audioEnd || length > maxSectors) {
		Console::Error("No valid audio area to map.\n");
		return false;
	}
	if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) return false;
	DriveDoorLockGuard doorLock(m_drive);
	// Keep the TOC, sector data and reports tied to the same disc, including
	// on drives where PREVENT MEDIUM REMOVAL is only advisory.
	const auto media = m_drive.ReadMediaIdentity();
	auto mediaPresent = [&] {
		return media ? m_drive.ReadMediaIdentity() == media : m_drive.TestUnitReady();
	};
	auto lostMedia = [&] {
		disc.mediaIdentity.reset();
		Console::Error("Disc changed, was removed or is no longer ready. Surface reports were not replaced.\n");
		return false;
	};
	if ((disc.mediaIdentity && disc.mediaIdentity != media) || (!media && !mediaPresent()))
		return lostMedia();
	// Capture medium-change sense even if a different READ CD format is
	// available as a fallback. Keep the normal single-pass C2 interpretation.
	BalanceProbeEvidence evidence;
	ScopedBalanceReads monitor(m_drive, &evidence);
	if (!m_drive.CheckC2Support()) {
		if (evidence.mediumChanged || !mediaPresent()) return lostMedia();
		Console::Warning("Surface map unavailable: C2 measurement is not supported.\n");
		return false;
	}
	if (evidence.mediumChanged) return lostMedia();
	ScopedDriveSpeed restoreSpeed(m_drive);
	m_drive.SetSpeed(scanSpeed);
	const DWORD totalSectors = CalculateTotalAudioSectors(disc);

	std::optional<ArtifactTransaction> reports;
	std::filesystem::path htmlPath(filename);
	std::ofstream mapFile, html;
	std::vector<int> readings;
	double velocity = 0, pitch = 0;
	if (!filename.empty()) {
		htmlPath.replace_extension(L".html");
		if (_wcsicmp(filename.c_str(), htmlPath.c_str()) == 0) {
			Console::Error("Choose a separate CSV filename for the sector log.\n");
			return false;
		}
		reports.emplace(filename);
		mapFile.open(reports->Stage(filename));
		html.open(reports->Stage(htmlPath), std::ios::binary);
		if (!mapFile || !html) {
			Console::Error("Cannot create surface map reports.\n");
			return false;
		}
		try {
			readings.assign(length, kUnscanned);
		}
		catch (const std::bad_alloc&) {
			Console::Error("Could not allocate the sector map.\n");
			return false;
		}
		// Same inner address convention as Pioneer CD Check. No inspection
		// session is started. Zeroes select the labelled nominal model.
		PioneerVendor vendor(m_drive);
		if (vendor.IsPioneerDrive() && !g_interrupt.IsInterrupted()) {
			double v = 0, p = 0;
			if (vendor.GetCdPhysicalTrackParameters(audioEnd - 1 + 150 + 0x6000, v, p)
				&& std::isfinite(v) && std::isfinite(p) && v >= 1.1 && v <= 1.5 && p >= 1.3 && p <= 1.8) {
				velocity = v;
				pitch = p;
			}
		}
	}

	ProgressIndicator progress(40);
	progress.SetLabel("  Surface Scan");
	progress.Start();

	std::array<BYTE, AUDIO_SECTOR_SIZE> buf{};
	DWORD scannedSectors = 0;
	int totalC2Errors = 0;
	int failedReads = 0;
	int errorSectors = 0;
	bool headerWritten = false;

	for (const auto& t : disc.tracks) {
		if (!t.isAudio) continue;

		// Calculate range: for Track 1, start at LBA 0; for others, include pregap
		DWORD start = (t.trackNumber == 1) ? 0 : t.pregapLBA;

		for (DWORD lba = start;; ++lba) {
			if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
				m_drive.SetSpeed(0);
				progress.Finish(false);
				return false;
			}

			int c2Errors = 0;
			bool readOk = m_drive.ReadSectorWithC2(lba, buf.data(), nullptr, c2Errors);
			// Check the first failure and periodically during a long scan.
			// A damaged disc should not need a second command per sector.
			const bool checkMedia = (!readOk && failedReads % 64 == 0) || (scannedSectors + 1) % 4096 == 0;
			if (evidence.mediumChanged || (checkMedia && !mediaPresent())) {
				progress.Finish(false);
				return lostMedia();
			}
			if (!readOk) {
				++failedReads;
				c2Errors = 0; // The failed command did not supply a valid counter.
			}
			if (reports) readings[lba] = readOk ? c2Errors : kReadFailed;
			if (c2Errors > 0) {
				errorSectors++;
				totalC2Errors += c2Errors;
			}

			// Only write rows for problem sectors
			if (mapFile.is_open() && (!readOk || c2Errors > 0)) {
				// Write header on first problem row
				if (!headerWritten) {
					mapFile << "LBA,Track,Region,Time_MMSSFF,C2_Errors,Read_Status,Severity\n";
					headerWritten = true;
				}

				const char* region = (lba < t.startLBA) ? "PREGAP" : "AUDIO";

				// Convert LBA to MM:SS:FF (75 frames per second)
				DWORD absLba = lba + 150; // adjust for 2-second offset
				int mm = absLba / (75 * 60);
				int ss = (absLba / 75) % 60;
				int ff = absLba % 75;

				// Classify severity
				const char* severity = "CRITICAL";
				if (readOk) {
					if (c2Errors > 50)      severity = "HIGH";
					else if (c2Errors > 10) severity = "MEDIUM";
					else                    severity = "LOW";
				}

				mapFile << lba << ","
					<< t.trackNumber << ","
					<< region << ","
					<< std::setfill('0') << std::setw(2) << mm << ":"
					<< std::setw(2) << ss << ":"
					<< std::setw(2) << ff << ","
					<< c2Errors << ","
					<< (readOk ? "OK" : "FAIL") << ","
					<< severity << "\n";
			}

			scannedSectors++;
			progress.Update(static_cast<int>(scannedSectors), static_cast<int>(totalSectors));
			if (lba == t.endLBA) break;
		}
	}

	if (scannedSectors != totalSectors || g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
		progress.Finish(false);
		return false;
	}
	// If no problems were found, write a clean summary instead
	if (mapFile.is_open() && !headerWritten) {
		mapFile << "No errors detected. All " << scannedSectors
			<< " sectors read successfully with zero C2 errors.\n";
	}

	if (reports) {
		const bool rendered = WriteSurfaceView(html, disc, readings, velocity, pitch);
		mapFile.close();
		html.close();
		if (!rendered || !mapFile || !html) {
			Console::Error("Could not save the radial map and CSV together.\n");
			progress.Finish(false);
			return false;
		}
	}
	if (!mediaPresent()) {
		progress.Finish(false);
		return lostMedia();
	}
	if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
		progress.Finish(false);
		return false;
	}
	if (reports && !reports->Commit()) {
		Console::Error("Could not replace the radial map and CSV together.\n");
		progress.Finish(false);
		return false;
	}
	progress.Finish(true);
	m_drive.SetSpeed(0);

	std::cout << "\n" << std::string(60, '=') << "\n";
	std::cout << "              SURFACE MAP SUMMARY\n";
	std::cout << std::string(60, '=') << "\n";
	std::cout << "  Sectors scanned:  " << scannedSectors << "\n";
	std::cout << "  Good (zero C2):   " << scannedSectors - errorSectors - failedReads << "\n";
	std::cout << "  Weak (C2):        " << errorSectors;
	if (scannedSectors > 0)
		std::cout << " (" << std::fixed << std::setprecision(3)
		<< (errorSectors * 100.0 / scannedSectors) << "%)";
	std::cout << "\n";
	std::cout << "  Total C2 errors:  " << totalC2Errors << "\n";
	std::cout << "  Bad (read failed): " << failedReads << "\n";
	std::cout << "  Unscanned:         " << length - scannedSectors << "\n";

	if (!filename.empty()) {
		std::wcout << L"  Radial map:       " << htmlPath.wstring() << L"\n";
		std::cout << "  Estimated positions from " << (velocity ? "Pioneer" : "nominal CD")
			<< " geometry. Inspect the disc to verify scratches.\n";
		std::wcout << L"  Sector log:       " << filename << L"\n";
		if (headerWritten)
			std::cout << "  (CSV contains only problem sectors)\n";
		else
			std::cout << "  (No C2 activity or failed reads in this pass)\n";
	}
	std::cout << std::string(60, '=') << "\n";
	return true;
}
