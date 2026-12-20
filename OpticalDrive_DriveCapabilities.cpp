#define NOMINMAX
#include "OpticalDrive.h"
#include "DriveCapabilityParsing.h"
#include "DriveSettingsGuard.h"
#include "PioneerVendor.h"
#include <iostream>
#include <iomanip>
#include <algorithm>

// ============================================================================
// Drive Capabilities Detection & Reporting
// ============================================================================

bool OpticalDrive::DetectDriveCapabilities(DriveCapabilities& caps) {
	// Delegate to the comprehensive ScsiDrive::DetectCapabilities
	// which queries INQUIRY, VPD 0x80, Mode Page 2A, GET PERFORMANCE,
	// C2 support, raw read, and overread capabilities
	bool result = m_drive.DetectCapabilities(caps);
	if (result) {
		m_hasAccurateStream = caps.supportsAccurateStream;
		m_capabilitiesDetected = true;
	}
	return result;
}

void OpticalDrive::PrintDriveCharacterization(const DriveCharacterization& r) {
    auto yes = [](bool b){ return b ? "YES" : "NOT CONFIRMED"; };
    auto layout = [](RawSectorLayout order) {
        switch (order) {
        case RawSectorLayout::DataC2Sub: return "data + C2 + subchannel";
        case RawSectorLayout::DataSubC2: return "data + subchannel + C2";
        default: return "unconfirmed";
        }
    };
    auto depth = [](int count) {
        return count < 0 ? std::string("not established") : std::to_string(count)+" sector(s)";
    };
    std::cout << "\n--- Active audio tests ---\n"
        << "  READ CD audio (BE)     " << yes(r.readCdAudio) << "\n"
        << "  READ CD-DA + Q (D8)    " << yes(r.readCdda) << "\n"
        << "  Raw subchannel         " << yes(r.rawSubchannelFunctional) << "\n"
        << "  C2 transport           ";
    switch (r.c2Mode) {
    case C2Mode::ErrorBlock: std::cout << "READ CD (294 bytes), layout " << layout(r.compactLayout); break;
    case C2Mode::ErrorPointers: std::cout << "READ CD (296 bytes), layout " << layout(r.rawSectorLayout); break;
    case C2Mode::PlextorD8: std::cout << "Plextor D8. Subchannel requires a separate read."; break;
    default: std::cout << (r.c2Tested ? "not confirmed" : "not tested"); break;
    }
    if (r.compactLayout != RawSectorLayout::Unknown && r.rawSectorLayout != RawSectorLayout::Unknown)
        std::cout << "\n  Validated layouts      294 bytes " << layout(r.compactLayout)
            << ", 296 bytes " << layout(r.rawSectorLayout);
    std::cout << "\n  Repeat reads stable    " << (!r.readCdAudio ? "NOT TESTED" :
        r.repeatFailed ? "READ FAILED" : r.stableRepeatedReads ? "YES" : "NO, audio differed")
        << "\n  Reread after seek      " << (!r.seekAttempted ? "NOT TESTED" :
            r.matchingSeekReread ? "MATCH" : "mismatch or read failure")
        << "\n  These reads do not establish whether the drive cache was cleared.\n"
        << "  Lead-in readable       " << depth(r.leadInReadableSectors)
        << "\n  Lead-out readable      " << depth(r.leadOutReadableSectors) << "\n";
    if (r.readCdda && !r.readCdAudio)
        std::cout << "  D8 succeeded. Normal audio extraction requires READ CD.\n";
    if (r.profileSaved) {
        std::cout << "  Observations saved. Only validated sector layouts are reused.\n";
        std::wcout << L"  Profile file           " << GetDriveCharacterizationProfilePath() << L"\n";
    }
}

void OpticalDrive::PrintDriveCapabilities(const DriveCapabilities& caps,
    const DriveCharacterization& r, QuickC2::Reporting reporting) {
    using QuickC2::Reporting;
    const bool unreliable = reporting == Reporting::Unreliable;
    const bool confirmed = r.c2Functional && !r.c2Inconclusive && reporting == Reporting::Confirmed;
    auto yn = [&](bool value) { return value ? "YES" : caps.modePageAvailable ? "NO" : "UNKNOWN"; };
    auto seen = [](bool value) { return value ? "YES" : "NOT CONFIRMED"; };
    auto speedX = [](int kbps,int base) {
        return base > 0 ? (static_cast<long long>(kbps)+base/2)/base : 0;
    };
    std::cout << "\n============================================================\n"
        << "              DRIVE CAPABILITIES REPORT\n"
        << "============================================================\n"
        << "  Drive                  " << caps.vendor << " " << caps.model << "\n"
        << "  Firmware               " << (caps.firmware.empty() ? "(unknown)" : caps.firmware) << "\n"
        << "  Serial number          " << (caps.serialNumber.empty() ? "(not reported)" : caps.serialNumber) << "\n"
        << "  Current media          " << caps.currentMediaType;
    if (caps.currentMediaProfile)
        std::cout << " (profile 0x" << std::hex << caps.currentMediaProfile << std::dec << ")";
    std::cout << "\n\n--- Audio extraction ---\n"
        << "  CD-DA extraction       " << (r.performed ? "READ SUCCEEDED" :
            caps.supportsCDDAAdvertised ? "ADVERTISED" : "NOT CONFIRMED") << "\n"
        << "  READ CD / raw read     " << (r.readCdAudio ? "READ SUCCEEDED" :
            caps.supportsRawRead ? "ADVERTISED" : "NOT CONFIRMED") << "\n"
        << "  Accurate Stream        " << yn(caps.supportsAccurateStream) << "\n"
        << "  CD-Text reading        " << seen(caps.supportsCDText) << "\n"
        << "  Raw subchannel         " << (r.rawSubchannelFunctional ? "READ SUCCEEDED" :
            caps.supportsSubchannelRaw ? "ADVERTISED" : "NOT CONFIRMED") << "\n"
        << "  Corrected R-W          " << yn(caps.supportsSubchannelDeinterleaved) << "\n"
        << "  Formatted Q            " << (r.readCdAudio ? seen(r.formattedQ) : "NOT TESTED") << "\n"
        << "  C2 advertised          " << seen(caps.c2Advertised) << "\n"
        << "  C2 command             " << (r.c2Tested ? seen(r.c2Functional) : "NOT TESTED") << "\n"
        << "  C2 pointers observed   " << (r.c2Functional ? (r.c2Activity ? "YES" : "NO") : "NOT MEASURED") << "\n"
        << "  Drive C2 reporting     ";
    if (unreliable) std::cout << "UNRELIABLE in independent validation";
    else if (confirmed) std::cout << "CONFIRMED by independent validation";
    else if (!r.c2Functional) std::cout << "NOT ASSESSED";
    else if (r.c2Inconclusive) std::cout << "INCONCLUSIVE (inconsistent counters)";
    else if (r.c2Activity || reporting == Reporting::Active)
        std::cout << "ACTIVE (accuracy unconfirmed)";
    else std::cout << "INCONCLUSIVE. Zero pointers cannot establish drive reliability.";
    std::cout << "\n";
    if (caps.writesCDR && (!caps.mediaPresent || !caps.cdMedia))
        std::cout << "  CD-Text modes untested. Load a blank CD-R to test mode selection.\n";

	// --- Media Type Support ---
	std::cout << "\n--- Media Type Support ---\n";
	std::cout << "  Reads:  CD-R=" << yn(caps.readsCDR)
		<< "  CD-RW=" << yn(caps.readsCDRW)
		<< "  DVD=" << yn(caps.readsDVD)
		<< "  BD=" << yn(caps.readsBD) << "\n";
	std::cout << "  Writes: CD-R=" << yn(caps.writesCDR)
		<< "  CD-RW=" << yn(caps.writesCDRW)
		<< "  DVD=" << yn(caps.writesDVD)
		<< "  DVD-RAM=" << yn(caps.writesDVDRAM)
		<< "  BD=" << yn(caps.writesBD) << "\n";

	// --- Audio Playback ---
	std::cout << "\n--- Audio Playback ---\n";
	std::cout << "  Hardware Audio Play:   " << yn(caps.supportsAudioPlay) << "\n";
	std::cout << "  Separate Volume:       " << yn(caps.supportsSeparateVolume) << "\n";
	std::cout << "  Separate Mute:         " << yn(caps.supportsSeparateMute) << "\n";
	std::cout << "  Composite Output:      " << yn(caps.supportsCompositeOutput) << "\n";

	// --- Mechanical Features ---
	std::cout << "\n--- Mechanical Features ---\n";
	const char* mechNames[] = { "Caddy", "Tray", "Pop-up", "Reserved",
		"Changer (individual)", "Changer (magazine)", "Reserved", "Reserved" };
	const char* mechName = caps.modePageAvailable && (caps.loadingMechanism >= 0 && caps.loadingMechanism <= 7)
		? mechNames[caps.loadingMechanism] : "Unknown";
	std::cout << "  Loading Mechanism:     " << mechName << "\n";
	std::cout << "  Eject:                 " << yn(caps.supportsEject) << "\n";
	std::cout << "  Lock Media:            " << yn(caps.supportsLockMedia) << "\n";
	std::cout << "  Multi-Session:         " << yn(caps.supportsMultiSession) << "\n";
	std::cout << "  Disc Changer:          " << yn(caps.isChanger) << "\n";

	// --- Advertised Write Capabilities ---
	bool canWrite = caps.writesCDR || caps.writesCDRW || caps.writesDVD
		|| caps.writesDVDRAM || caps.writesBD;
	std::cout << "\n--- Write Capabilities ---\n";
	if (!canWrite) {
		std::cout << "  No write profiles confirmed.\n";
	}
	else {
		std::cout << "  Test Write (Simulate): " << yn(caps.supportsTestWrite) << "\n";
		std::cout << "  Buffer Underrun Prot:  " << yn(caps.supportsBufferUnderrunProtection) << "\n";
		std::cout << "  Write TAO:             " << seen(caps.supportsWriteTAO) << "\n";
		std::cout << "  Write SAO/DAO:         " << seen(caps.supportsWriteSAO) << "\n";
		std::cout << "  Write RAW:             " << seen(caps.supportsWriteRAW) << "\n";
		std::cout << "  CD-Text write flag:    " << seen(caps.supportsWriteCDText) << "\n";
	}

	// --- Performance ---
	std::cout << "\n--- Performance ---\n";
	if (caps.maxReadSpeedKB > 0)
		std::cout << "  Max Read Speed:        " << caps.maxReadSpeedKB << " KB/s ("
		<< (caps.cdMedia ? std::to_string(speedX(caps.maxReadSpeedKB, CD_SPEED_1X))+"x CD" : "media rate") << ")\n";
	if (caps.currentReadSpeedKB > 0)
		std::cout << "  Current Read Speed:    " << caps.currentReadSpeedKB << " KB/s ("
		<< (caps.cdMedia ? std::to_string(speedX(caps.currentReadSpeedKB, CD_SPEED_1X))+"x CD" : "media rate") << ")\n";
	const int writeBase = DriveCapabilityParsing::WriteSpeedBaseKB(
		caps.currentMediaProfile);
	const char* writeFamily = DriveCapabilityParsing::WriteSpeedFamilyName(
		caps.currentMediaProfile);
	if (caps.maxWriteSpeedKB > 0) {
		std::cout << "  Max Write Speed:       ";
		if (writeBase > 0 && writeFamily) {
			std::cout << speedX(caps.maxWriteSpeedKB, writeBase)
				<< "x " << writeFamily;
		}
		else {
			std::cout << caps.maxWriteSpeedKB
				<< " KB/s (x-rate unavailable; load matching media)";
		}
		std::cout << "\n";
	}
	else if (canWrite)
		std::cout << "  Max Write Speed:       (not reported)\n";
	else
		std::cout << "  Max Write Speed:       (no write profiles confirmed)\n";
	if (caps.currentWriteSpeedKB > 0) {
		std::cout << "  Current Write Speed:   ";
		if (writeBase > 0 && writeFamily) {
			std::cout << speedX(caps.currentWriteSpeedKB, writeBase)
				<< "x " << writeFamily;
		}
		else {
			std::cout << caps.currentWriteSpeedKB
				<< " KB/s (x-rate unavailable; load matching media)";
		}
		std::cout << "\n";
	}
	if (caps.bufferSizeKB > 0)
		std::cout << "  Buffer Size:           " << caps.bufferSizeKB << " KB\n";

	if (r.readCdAudio && !caps.speedSweepAttempted)
		std::cout << (caps.missingSelectedWriteSpeed ?
			"  Speed sweep skipped. The drive did not report its selected write speed.\n" :
			"  Speed sweep skipped. Could not confirm the original read speed.\n");
	if (!caps.supportedReadSpeeds.empty()) {
		std::cout << "  Supported Read Speeds (CD): ";
		for (size_t i = 0; i < caps.supportedReadSpeeds.size(); i++) {
			if (i > 0) std::cout << ", ";
			std::cout << speedX(caps.supportedReadSpeeds[i], CD_SPEED_1X) << "x";
		}
		std::cout << "\n";
	}

	if (!caps.supportedWriteSpeeds.empty()) {
		// Type 03h reports the list appropriate to the mounted medium (or a
		// drive-selected representative list when no recordable medium exists).
		// It is not a catalog of every rate for every supported media family.
		std::cout << "  Reported Write Speeds";
		if (writeFamily) std::cout << " (" << writeFamily << ")";
		else std::cout << " (media family unavailable)";
		std::cout << ": ";
		for (size_t i = 0; i < caps.supportedWriteSpeeds.size(); i++) {
			if (i > 0) std::cout << ", ";
			if (writeBase > 0)
				std::cout << speedX(caps.supportedWriteSpeeds[i], writeBase) << "x";
			else
				std::cout << caps.supportedWriteSpeeds[i] << " KB/s";
		}
		std::cout << "\n";
	}

    std::cout << "\n--- Audio extraction assessment ---\n";
    const bool unstable = r.readCdAudio && (!r.stableRepeatedReads ||
        (r.seekAttempted && !r.matchingSeekReread));
    if (!r.performed || !r.readCdAudio || unstable || unreliable || r.c2Inconclusive) {
        std::cout << "  Accuracy grade withheld. ";
        if (unstable) std::cout << "Repeat reads disagreed or failed. Verify the audio independently.";
        else if (unreliable || r.c2Inconclusive) std::cout << "C2 evidence is unreliable or incomplete.";
        else std::cout << "No successful standard audio read to assess.";
        std::cout << "\n";
    } else {
        const int stream = caps.supportsAccurateStream ? 25 : 0;
        const int c2 = confirmed ? 20 : 0;
        const int edges = (r.leadInReadableSectors>0 ? 5 : 0) + (r.leadOutReadableSectors>0 ? 5 : 0);
        const int sub = (r.rawSubchannelFunctional ? 3 : 0) + (r.formattedQ ? 3 : 0);
        const int buffer = caps.bufferSizeKB >= 2048 ? 4 : caps.bufferSizeKB >= 512 ? 2 : 0;
        const int score = 35 + stream + c2 + edges + sub + buffer;
        const bool provisional = !caps.modePageAvailable || !confirmed ||
            r.leadInReadableSectors<0 || r.leadOutReadableSectors<0;
        std::cout << "  Audio and raw reads +35, Accurate Stream +" << stream << ", validated C2 +" << c2
            << "\n  Overread +" << edges << ", subchannel +" << sub << ", buffer +" << buffer
            << "\n  " << (provisional ? "Provisional feature score " : "Feature score ") << score << "/100"
            << "  Grade " << (score>=90 ? "A+" : score>=80 ? "A" : score>=65 ? "B" : score>=50 ? "C" : "D")
            << "\n  This score describes features. Verify individual rips separately.\n";
    }

    std::cout << "\n--- Hardware quality scans ---\n";
    if (!caps.hardwareTested) std::cout << "  Not tested. A readable audio track is required.\n";
    else {
        std::cout << "  Hardware quality scan  ";
        if (caps.qcheck) std::cout << "Plextor Q-Check";
        else if (caps.pioneerScan) std::cout << "Pioneer C1/E22 (C2/CU not measured)";
        else if (caps.liteOn) std::cout << (caps.liteOnIntervals ?
            "LiteOn/MediaTek measured intervals" : "LiteOn/MediaTek counter samples (CU unavailable)");
        else std::cout << "NOT CONFIRMED";
        std::cout << "\n  Jitter / beta          " << (caps.liteOn ? seen(caps.jitter) : "NOT TESTED")
            << " (experimental)"
            << "\n  FE/TE servo scan       " << (caps.liteOn ? seen(caps.servo) : "NOT TESTED")
            << " (experimental)\n";
        if (caps.pioneerScan) std::cout << "  C2 and BLER scans use the Pioneer quality backend.\n";
        else if (caps.pioneerBDR || unreliable || !r.c2Functional || r.c2Inconclusive)
            std::cout << "  No reliable software C2 fallback established.\n";
        else std::cout << "  C2 error scan and BLER scan can probe the detected format again.\n";
    }
    std::cout << std::string(60,'=') << "\n";
}

// ============================================================================
// CD-Text Write-Path Probe
// ----------------------------------------------------------------------------
// Inspect write modes only when an exact snapshot can be restored.
namespace {
	struct WriteModeProbe {
		BYTE pageByte2;    // Write Parameters page byte 2 (write type nibble)
		BYTE pageByte4;    // byte 4 (data block type)
		BYTE expectWrite;  // expected write type (low nibble) after readback
		BYTE expectBlock;  // expected block type after readback
		const char* label;
		bool carriesRW;    // block type carries P-W subchannel (CD-Text capable)
	};

	// Read back the Write Parameters page (0x05) and return its write type (low
	// nibble of byte 2) and block type (byte 4). DBD is set (CDB[1] bit 3) so the
	// drive returns no block descriptor and the page is always at offset 8.
	// Returns false if the page couldn't be read or the returned page code isn't
	// 0x05 (i.e. we can't trust the bytes).
	bool ReadWriteParamsPage(ScsiDrive& drive, BYTE& writeType, BYTE& blockType,
		std::vector<BYTE>* pageSnapshot = nullptr) {
		BYTE senseCdb[10] = { 0x5A, 0x08, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x00 };
		BYTE buf[60] = { 0 };
		DWORD transferred = 0;
		if (!drive.SendSCSIWithSense(senseCdb, sizeof(senseCdb), buf, sizeof(buf),
			nullptr,nullptr,nullptr,true,10,&transferred) || transferred != sizeof(buf) ||
			DriveCapabilityParsing::ReadBE16(buf)+2u != transferred)
			return false;
		WORD bdLen = (static_cast<WORD>(buf[6]) << 8) | buf[7];
		size_t pageOff = static_cast<size_t>(8) + bdLen;
		if (pageOff + 5 > sizeof(buf)) return false;
		if ((buf[pageOff] & 0x7F) != 0x05) return false;   // not the page we asked for
		const size_t pageBytes = static_cast<size_t>(buf[pageOff + 1]) + 2;
		if (pageBytes != 52 || pageOff + pageBytes != transferred) return false;
		writeType = buf[pageOff + 2] & 0x0F;
		blockType = buf[pageOff + 4];
		if (pageSnapshot)
			pageSnapshot->assign(buf + pageOff, buf + pageOff + pageBytes);
		return true;
	}

	bool RestoreWriteParamsPage(ScsiDrive& drive,
		const std::vector<BYTE>& pageSnapshot) {
		if (pageSnapshot.size() < 5 || pageSnapshot.size() > 0xFFFF - 8)
			return false;
		std::vector<BYTE> modeData(8 + pageSnapshot.size(), 0);
		std::copy(pageSnapshot.begin(), pageSnapshot.end(), modeData.begin() + 8);
		modeData[8] &= 0x7F; // clear PS; saved pages are not requested here
		const WORD totalLen = static_cast<WORD>(modeData.size());
		BYTE selectCdb[10] = { 0x55, 0x10, 0, 0, 0, 0, 0,
			static_cast<BYTE>(totalLen >> 8), static_cast<BYTE>(totalLen), 0 };
		return drive.SendSCSI(selectCdb, sizeof(selectCdb), modeData.data(),
			totalLen, false);
	}

	// MODE SELECT one Write Parameters combination. Returns false (sense in
	// sk/asc/ascq) if the drive rejected the command outright. Mirrors the byte
	// layout of SetWriteParametersPage() in OpticalDrive_WriteDisc_CueSheet.cpp.
	bool SelectWriteParams(ScsiDrive& drive, const WriteModeProbe& m,
		BYTE& sk, BYTE& asc, BYTE& ascq) {
		BYTE modeData[60] = { 0 };
		BYTE* page = modeData + 8;   // 8-byte MODE SELECT(10) parameter header
		page[0] = 0x05;
		page[1] = 0x32;
		page[2] = m.pageByte2;
		page[3] = 0x00;
		page[4] = m.pageByte4;
		page[5] = 0x00;
		page[8] = 0x00;
		WORD totalLen = 60;
		BYTE selectCdb[10] = { 0x55, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
		selectCdb[7] = static_cast<BYTE>((totalLen >> 8) & 0xFF);
		selectCdb[8] = static_cast<BYTE>(totalLen & 0xFF);
		sk = asc = ascq = 0;
		return drive.SendSCSIWithSense(selectCdb, sizeof(selectCdb), modeData, totalLen,
			&sk, &asc, &ascq, false);
	}
}

bool OpticalDrive::ProbeCDTextWritePaths(const std::function<bool()>& current) {
	// write type: 0x02 = SAO (session-at-once), 0x03 = RAW.
	// block type: 0x00 = none (2352), 0x02 = packed P-W (2448), 0x03 = raw P-W (2448).
	static const WriteModeProbe modes[] = {
		{ 0x42, 0x00, 0x02, 0x00, "SAO       (audio only, 2352)", false },
		{ 0x42, 0x02, 0x02, 0x02, "SAO/R96P  (packed P-W, 2448)", true  },
		{ 0x42, 0x03, 0x02, 0x03, "SAO/R96R  (raw P-W,    2448)", true  },
		{ 0x43, 0x00, 0x03, 0x00, "RAW       (audio only, 2352)", false },
		{ 0x43, 0x02, 0x03, 0x02, "RAW/R96P  (packed P-W, 2448)", true  },
		{ 0x43, 0x03, 0x03, 0x03, "RAW/R96R  (raw P-W,    2448)", true  },
	};

    std::cout << "\n--- CD-Text write modes ---\n";
    auto& drive = m_drive;
    const auto session = drive.OpenSession();
    BYTE previousWrite=0, previousBlock=0;
    std::vector<BYTE> original;
    if (!current()) return false;
    if (!ReadWriteParamsPage(drive,previousWrite,previousBlock,&original)) {
        Console::Info("  No complete write settings page. Skipped mode changes. Retry with a blank CD-R.\n");
        return true;
    }
    original.front() &= 0x7f; // PS cannot be set by MODE SELECT.
    bool attempted=false, changed=false;
    DriveSettingsGuard restore([&] {
        if (!attempted) return true;
        if (!drive.IsOpen() || session != drive.OpenSession()) return false;
        const bool accepted = RestoreWriteParamsPage(drive,original);
        BYTE write=0, block=0;
        std::vector<BYTE> actual;
        if (!ReadWriteParamsPage(drive,write,block,&actual)) return false;
        actual.front() &= 0x7f;
        return (accepted || !changed) && actual == original;
    });
    bool raw=false, packed=false, unresolved=false;
    for (const auto& mode : modes) {
        if (!current()) break;
        std::cout << "  " << mode.label << "  ";
        // Even a rejected or ignored request can leave the state uncertain.
        if (attempted && !ReadWriteParamsPage(drive,previousWrite,previousBlock)) {
            std::cout << "SKIPPED (current mode unavailable)\n";
            unresolved |= mode.carriesRW;
            continue;
        }
        if (!current()) break;
        attempted=true;
        BYTE key=0, asc=0, ascq=0;
        if (!SelectWriteParams(drive,mode,key,asc,ascq)) {
            const bool rejected = key==5 && (asc==0x20 || asc==0x24 || asc==0x26);
            std::cout << (rejected ? "REJECTED" : "UNVERIFIED")
                << " (" << drive.GetSenseDescription(key,asc,ascq) << ")\n";
            unresolved |= mode.carriesRW && !rejected;
            continue;
        }
        if (!current()) break;
        changed=true;
        BYTE write=0, block=0;
        if (!ReadWriteParamsPage(drive,write,block)) {
            std::cout << "UNVERIFIED (readback failed)\n";
            unresolved |= mode.carriesRW;
        } else if (write==previousWrite && block==previousBlock) {
            std::cout << (write==mode.expectWrite && block==mode.expectBlock ?
                "ALREADY SELECTED (no transition to verify)\n" : "UNCHANGED\n");
            unresolved |= mode.carriesRW;
        } else if (write==mode.expectWrite && block==mode.expectBlock) {
            std::cout << "ACCEPTED\n";
            raw |= mode.carriesRW && block==3;
            packed |= mode.carriesRW && block==2;
        } else {
            std::cout << "DIFFERENT MODE RETURNED\n";
            unresolved |= mode.carriesRW;
        }
    }
    if (!restore.Finish()) {
        Console::Error("Could not verify restoration of the original write settings. Check them before any burn.\n");
        return false;
    }
    if (!current()) return false;
    if (raw || packed)
        std::cout << "  " << (raw ? "Raw" : "Packed") << " P-W mode accepted. Actual CD-Text writing was not tested.\n";
    else if (unresolved)
        std::cout << "  CD-Text mode support is inconclusive. Retry with a blank CD-R.\n";
    else
        std::cout << "  The tested P-W modes were rejected under current conditions.\n";
    return true;
}

void OpticalDrive::EnsureCapabilitiesDetected() {
    m_hasAccurateStream = false;
    m_capabilitiesDetected = false;
    DriveCapabilities caps;
    DetectDriveCapabilities(caps);
}

// ============================================================================
// Chipset / Controller Identification
// ============================================================================

bool OpticalDrive::DetectChipset(ChipsetInfo& info) {
	return m_drive.DetectChipset(info);
}

void OpticalDrive::PrintChipsetInfo(const ChipsetInfo& info) {
	auto familyName = [](ChipsetFamily f) -> const char* {
		switch (f) {
		case ChipsetFamily::MediaTek:  return "MediaTek";
		case ChipsetFamily::Renesas:   return "Renesas";
		case ChipsetFamily::Panasonic: return "Panasonic";
		case ChipsetFamily::Sanyo:     return "Sanyo";
		case ChipsetFamily::Philips:   return "Philips";
		case ChipsetFamily::Sony:      return "Sony";
		case ChipsetFamily::Plextor:   return "Plextor";
		case ChipsetFamily::LiteOn:    return "LiteOn";
		case ChipsetFamily::Pioneer:   return "Pioneer";
		case ChipsetFamily::Realtek:   return "Realtek";
		case ChipsetFamily::JMicron:   return "JMicron";
		case ChipsetFamily::ASMedia:   return "ASMedia";
		case ChipsetFamily::VIA:       return "VIA";
		case ChipsetFamily::NEC:       return "NEC/Renesas";
		case ChipsetFamily::Ricoh:     return "Ricoh";
		default:                       return "Unknown";
		}
	};

	std::cout << "\n" << std::string(60, '=') << "\n";
	std::cout << "            CHIPSET / CONTROLLER REPORT\n";
	std::cout << std::string(60, '=') << "\n";

	std::cout << "\n--- Controller Identification ---\n";
	std::cout << "  Chipset Family:     " << familyName(info.family) << "\n";
	std::cout << "  Chipset Name:       " << info.chipsetName << "\n";
	std::cout << "  Detection Method:   " << info.detectionMethod << "\n";
	std::cout << "  Confidence:         " << info.confidencePercent << "%\n";
	if (!info.plextorTLA.empty()) {
		std::cout << "  Plextor TLA:        #" << info.plextorTLA << "\n";
	}

	std::cout << "\n--- Interface ---\n";
	std::cout << "  Interface Type:     " << info.interfaceType << "\n";
	std::cout << "  USB Attached:       " << (info.isUSBAttached ? "YES" : "NO") << "\n";
	if (!info.usbBridge.empty()) {
		std::cout << "  USB Bridge Chip:    " << info.usbBridge << "\n";
	}

	if (info.knownAudioQuirks) {
		std::cout << "\n--- Audio Extraction Quirks ---\n";
		Console::Warning("  Known quirks detected:\n");
		std::cout << "  " << info.quirkDescription << "\n";
	}
	else {
		std::cout << "\n--- Audio Extraction Quirks ---\n";
		Console::Success("  No known audio extraction issues for this chipset.\n");
	}

	// Audio quality recommendation based on chipset
	std::cout << "\n--- Recommendation ---\n";
	switch (info.family) {
	case ChipsetFamily::Plextor:
	{
		Console::Success("  Excellent chipset for audio extraction.\n");
		bool qcheck = m_drive.SupportsQCheck();
		if (qcheck) {
			std::cout << "  Supports hardware C1/C2/CU scanning (Q-Check) and D8 vendor reads.\n";
		}
		else {
			std::cout << "  Supports D8 vendor reads. Q-Check (0xE9) not available on this model.\n";
		}
		break;
	}
	case ChipsetFamily::Pioneer:
		Console::Success("  Very good chipset for audio extraction.\n");
		std::cout << "  Pioneer drives support Accurate Stream; C2 reporting behavior is model-\n"
			<< "  and firmware-dependent and is kept separate from vendor E22 diagnostics.\n";
		if (m_drive.SupportsPioneerScan()) {
			std::cout << "  Supports hardware BLER/E22 scanning (0x3B/0x3C vendor commands).\n";
		}
		break;
	case ChipsetFamily::LiteOn:
		Console::Info("  Good chipset for audio extraction.\n");
		std::cout << "  MediaTek-based; supports D8 vendor reads on many models.\n";
		break;
	case ChipsetFamily::MediaTek:
		Console::Info("  Adequate chipset for audio extraction.\n");
		std::cout << "  Check C2 reporting with the C2 Validation Test (menu option 22).\n";
		break;
	case ChipsetFamily::Panasonic:
		Console::Warning("  Mixed results for audio extraction.\n");
		std::cout << "  Laptop/slim drives may have limited C2 accuracy. Use secure rip mode.\n";
		break;
	default:
		Console::Info("  Unknown chipset quality rating.\n");
		std::cout << "  Run C2 Validation and Drive Capabilities tests for more information.\n";
		break;
	}

	std::cout << std::string(60, '=') << "\n";
}
