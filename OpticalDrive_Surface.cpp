#define NOMINMAX
#include "OpticalDrive.h"
#include "InterruptHandler.h"
#include <iostream>
#include <fstream>
#include <iomanip>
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

bool OpticalDrive::GenerateSurfaceMap(DiscInfo& disc, const std::wstring& filename, int scanSpeed) {
	std::cout << "\n=== Generating Disc Surface Map ===\n";
    if (!m_drive.CheckC2Support()) {
        Console::Warning("Surface map unavailable: C2 measurement is not supported.\n");
        return false;
    }
    ScopedDriveSpeed restoreSpeed(m_drive);
	m_drive.SetSpeed(scanSpeed);

	DWORD totalSectors = CalculateTotalAudioSectors(disc);

	if (totalSectors == 0) {
		std::cout << "No audio tracks to scan.\n";
		m_drive.SetSpeed(0);
		return false;
	}

	std::ofstream mapFile;
	if (!filename.empty()) {
		mapFile.open(filename);
		if (!mapFile) {
			std::cout << "ERROR: Cannot create map file.\n";
			m_drive.SetSpeed(0);
			return false;
		}
	}

	ProgressIndicator progress(40);
	progress.SetLabel("  Surface Scan");
	progress.Start();

	std::vector<BYTE> buf;
	try {
		buf.resize(AUDIO_SECTOR_SIZE);
	}
	catch (const std::bad_alloc&) {
		std::cout << "ERROR: Failed to allocate sector buffer.\n";
		m_drive.SetSpeed(0);
		return false;
	}

	DWORD scannedSectors = 0;
	int totalC2Errors = 0;
	int failedReads = 0;
	int errorSectors = 0;
	bool headerWritten = false;

	for (const auto& t : disc.tracks) {
		if (!t.isAudio) continue;

		// Calculate range: for Track 1, start at LBA 0; for others, include pregap
		DWORD start = (t.trackNumber == 1) ? 0 : t.pregapLBA;

		// Verify track boundaries are valid
		if (start > t.endLBA) {
			std::cout << "WARNING: Track " << t.trackNumber << " has invalid boundaries (start > end).\n";
			continue;
		}

		for (DWORD lba = start;; ++lba) {
			if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
				if (mapFile.is_open()) mapFile.flush();
				m_drive.SetSpeed(0);
				progress.Finish(false);
				return false;
			}

			int c2Errors = 0;
			bool readOk = m_drive.ReadSectorWithC2(lba, buf.data(), nullptr, c2Errors);

			if (!readOk) failedReads++;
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

    if (scannedSectors == 0) {
        Console::Error("No sectors were measured.\n");
        return false;
    }
	// If no problems were found, write a clean summary instead
	if (mapFile.is_open() && !headerWritten) {
		mapFile << "No errors detected. All " << scannedSectors
			<< " sectors read successfully with zero C2 errors.\n";
	}

    if (mapFile.is_open()) {
        mapFile.close();
        if (!mapFile.good()) {
            Console::Error("Surface map could not be saved completely.\n");
            progress.Finish(false);
            return false;
        }
    }
	progress.Finish(true);
	m_drive.SetSpeed(0);

	std::cout << "\n" << std::string(60, '=') << "\n";
	std::cout << "              SURFACE MAP SUMMARY\n";
	std::cout << std::string(60, '=') << "\n";
	std::cout << "  Sectors scanned:  " << scannedSectors << "\n";
	std::cout << "  C2 error sectors: " << errorSectors;
	if (scannedSectors > 0)
		std::cout << " (" << std::fixed << std::setprecision(3)
		<< (errorSectors * 100.0 / scannedSectors) << "%)";
	std::cout << "\n";
	std::cout << "  Total C2 errors:  " << totalC2Errors << "\n";
	std::cout << "  Read failures:    " << failedReads << "\n";

	std::cout << "\n  Surface condition: ";
	if (failedReads > 0)
		std::cout << "DAMAGED - unreadable sectors present\n";
	else if (errorSectors == 0)
		std::cout << "CLEAN - no errors detected\n";
	else if (errorSectors * 100.0 / scannedSectors < 0.01)
		std::cout << "GOOD - very minor surface wear\n";
	else if (errorSectors * 100.0 / scannedSectors < 0.1)
		std::cout << "FAIR - some surface damage\n";
	else
		std::cout << "POOR - significant surface damage\n";

	if (!filename.empty()) {
		std::wcout << L"  Map saved to:     " << filename << L"\n";
		if (headerWritten)
			std::cout << "  (CSV contains only problem sectors)\n";
		else
			std::cout << "  (No errors - clean disc)\n";
	}
	std::cout << std::string(60, '=') << "\n";
    return true;
}
