#define NOMINMAX
#include "OpticalDrive.h"
#include "ConsoleColors.h"
#include "WriteDiscInternal.h"
#include "WorkflowChecks.h"
#include <chrono>
#include <iostream>
#include <windows.h>

// ============================================================================
// Helper: Wait for drive to become ready (poll TEST UNIT READY)
// ============================================================================
bool WriteDiscInternal::WaitForDriveReady(ScsiDrive& drive, int timeoutSeconds) {
	if (timeoutSeconds <= 0) return false;

	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSeconds);
	while (std::chrono::steady_clock::now() < deadline) {
		if (drive.MonitoredReadStopped()) return false;
		BYTE testCmd[6] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
		BYTE sk = 0, asc = 0, ascq = 0;
		if (drive.SendSCSIWithSense(testCmd, sizeof(testCmd), nullptr, 0,
			&sk, &asc, &ascq, true, 2)) {
			return true;
		}
		if (drive.MonitoredReadStopped()) return false;
		// NOT READY (0x02) with "becoming ready" (ASC 0x04) — keep polling
		if (sk == 0x02 && asc == 0x04) {
			Sleep(250);
			continue;
		}
		// UNIT ATTENTION (0x06) — transient after blank/OPC/media change, retry
		if (sk == 0x06) {
			Sleep(250);
			continue;
		}
		// NOT READY with "medium not present" (0x3A) — may be transient during
		// post-blank media re-detection on some drives
		if (sk == 0x02 && asc == 0x3A) {
			Sleep(500);
			continue;
		}
		return false;
	}
	return false;
}

// ============================================================================
// Helper: Flush drive write buffer via SYNCHRONIZE CACHE (0x35)
// ============================================================================
bool WriteDiscInternal::SynchronizeCache(ScsiDrive& drive) {
	BYTE cdb[10] = { 0x35, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
	BYTE sk = 0, asc = 0, ascq = 0;
	if (!drive.SendSCSIWithSense(cdb, sizeof(cdb), nullptr, 0, &sk, &asc, &ascq, false)) {
		// Drive not ready or unit attention — wait and let finalization continue
		if ((sk == 0x02 && asc == 0x04) || sk == 0x06) {
			return WaitForDriveReady(drive, 60);
		}
		return false;
	}
	return true;
}

// ============================================================================
// VerifyWriteCompletion - Flush cache and close session
// ============================================================================
bool OpticalDrive::VerifyWriteCompletion(const std::wstring& /*binFile*/) {
    Console::Info("Flushing write cache...\n");
    const bool flushed = WriteDiscInternal::SynchronizeCache(m_drive);
    if (!flushed) Console::Warning("Cache flush failed; checking final session state.\n");
    if (!WriteDiscInternal::WaitForDriveReady(m_drive, 60)) {
        Console::Error("Drive did not become ready for session finalization.\n");
        return false;
    }
    BYTE closeCmd[10] = {0x5B, 0, 2};
    BYTE sk = 0, asc = 0, ascq = 0;
    const bool closed = m_drive.SendSCSIWithSense(closeCmd, sizeof(closeCmd),
        nullptr, 0, &sk, &asc, &ascq, false);
    // SAO may have finalized already, and asynchronous close may be busy.
    // Neither case proves success until READ DISC INFORMATION confirms it.
    if (!closed && sk != 0x05 && !(sk == 0x02 && asc == 0x04)) {
        Console::Error("Session close failed.\n");
        return false;
    }
    for (int attempt = 0; attempt < 120; ++attempt) {
        if (m_drive.MonitoredReadStopped()) return false;
        if (m_drive.TestUnitReady()) {
            BYTE command[10] = {0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0};
            BYTE data[34]{};
            DWORD transferred = 0;
            if (m_drive.SendSCSIWithSense(command, sizeof(command), data, sizeof(data),
                    &sk, &asc, &ascq, true, 60, &transferred) && transferred <= sizeof(data) &&
                WorkflowChecks::DiscSessionComplete(data, transferred)) {
                Console::Success("Disc and last session finalized.\n");
                return true;
            }
        }
        Sleep(1000);
    }
    Console::Error("Could not confirm a complete disc/session.\n");
    return false;
}

// ============================================================================
// Helper: Deinterleave raw P-W subchannel to packed format
// ============================================================================
void WriteDiscInternal::DeinterleaveSubchannel(const BYTE* raw, BYTE* packed) {
	memset(packed, 0, SUBCHANNEL_SIZE);
	for (int i = 0; i < 96; i++) {
		for (int ch = 0; ch < 8; ch++) {
			if (raw[i] & (0x80 >> ch)) {
				int outByte = ch * 12 + (i / 8);
				int outBit = 7 - (i % 8);
				packed[outByte] |= (1 << outBit);
			}
		}
	}
}

// ============================================================================
// Helper: Find which track owns a given bin-file sector position
// ============================================================================
size_t WriteDiscInternal::FindTrackForSector(
	const std::vector<OpticalDrive::TrackWriteInfo>& tracks,
	DWORD binSector, bool& isInPregap) {
	isInPregap = false;
	for (size_t i = tracks.size(); i > 0; i--) {
		size_t idx = i - 1;
		if (binSector >= tracks[idx].startLBA) return idx;
		if (tracks[idx].hasPregap && binSector >= tracks[idx].pregapLBA) {
			isInPregap = true;
			return idx;
		}
	}
	return 0;
}
