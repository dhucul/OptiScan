#define NOMINMAX
#include "OpticalDrive.h"
#include "ConsoleColors.h"
#include "Drive.h"
#include "GuiInput.h"
#include "InterruptHandler.h"
#include "MenuHelpers.h"
#include "WorkflowChecks.h"
#include <chrono>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <windows.h>

// CD media checks and blanking share the verified workflow in CdRwErase.cpp.

// ============================================================================
// PerformPowerCalibration - Calibrate laser power for writing
// ============================================================================
bool OpticalDrive::PerformPowerCalibration() {
    if (g_interrupt.IsInterrupted()) return false;
	Console::Info("Performing power calibration (OPC)...\n");

	// SEND OPC INFORMATION (0x54). Try IMMED first so the drive returns as soon
	// as the calibration has started; fall back to non-IMMED if the drive rejects
	// the IMMED bit (some older writers refuse it).
	BYTE sk = 0, asc = 0, ascq = 0;
	auto trySend = [&](BYTE immed) {
		BYTE cmd[10] = { 0x54, immed, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
		sk = asc = ascq = 0;
		return WorkflowChecks::RunMediaAction([&] {
            return m_drive.SendSCSIWithSense(cmd, sizeof(cmd), nullptr, 0, &sk, &asc, &ascq, false);
        });
	};

	bool ok = trySend(0x01);
	if (!ok && sk == 0x05 /* ILLEGAL REQUEST */) {
		ok = trySend(0x00);  // retry without IMMED
	}

	if (g_interrupt.IsInterrupted()) return false;
	if (!ok) {
		char msg[160];
		std::snprintf(msg, sizeof(msg),
			"Power calibration rejected by drive (sense %02X/%02X/%02X) - continuing without it\n",
			sk, asc, ascq);
		Console::Warning(msg);
		return true;
	}

	Console::Info("Waiting for power calibration to complete");
	bool ready = false;
	for (int i = 0; i < 60; i++) {
		if (InterruptHandler::Instance().IsInterrupted()) {
			Console::Error("\nPower calibration cancelled\n");
			return false;
		}
		if (m_drive.TestUnitReady()) {
			ready = true;
			break;
		}
		std::cout << "." << std::flush;
		Sleep(1000);
	}
	std::cout << "\n";
	if (!ready) {
		Console::Error("Power calibration did not complete within 60 seconds.\n");
		return false;
	}

	Console::Success("Power calibration complete\n");
	return true;
}

void BlankDiscStandalone(int /*speed*/, int eraseType) {
	OpticalDrive copier;

	Console::Info("Standalone disc blanking tool\n");

	// Discover CD/DVD drives and pick one
	std::vector<wchar_t> audioDrives;
	std::vector<wchar_t> cdDrives = ScanDrives(audioDrives);

	if (cdDrives.empty()) {
		Console::Error("No CD/DVD drives found\n");
		return;
	}

	wchar_t driveLetter = cdDrives[0];
	if (cdDrives.size() > 1) {
		Console::Info("Select drive:\n");
		std::string msg;  // plain-text mirror of the list for the modal box
		for (size_t i = 0; i < cdDrives.size(); i++) {
			std::cout << "  " << (i + 1) << ". " << static_cast<char>(cdDrives[i]) << ":\n";
			msg += std::to_string(i + 1) + ". ";
			msg += static_cast<char>(cdDrives[i]);
			msg += ":\n";
		}
		if (!msg.empty() && msg.back() == '\n') msg.pop_back();
		std::cout << "Choice: ";
		bool ok = false;
		int pick = GetMenuChoice("Select Drive to Blank", msg.c_str(),
			1, static_cast<int>(cdDrives.size()), 1, &ok);
		if (!ok) { Console::Info("Cancelled.\n"); return; }
		driveLetter = cdDrives[pick - 1];
	}

	if (!copier.Open(driveLetter)) {
		Console::Error("Failed to open drive\n");
		return;
	}
	PrintDriveIdentity(driveLetter);

	if (eraseType == 0) {
		Console::Error("Invalid erase type specified\n");
		return;
	}

	(void)copier.BlankRewritableDisk(eraseType == 1);
}
