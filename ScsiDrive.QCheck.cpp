// ============================================================================
// ScsiDrive.QCheck.cpp - Plextor Q-Check vendor command implementation
// ============================================================================
// Uses 0xE9 (start quality scan) and 0xEB (poll C1/C2/CU results) to perform
// the same hardware-driven CIRC error measurement that QPXTool uses.  The
// drive scans at ~1x internally and reports aggregate error statistics per
// time slice without transferring audio data.
//
// Different Plextor generations return the 0xEB response in different layouts.
// We request a large buffer and auto-detect the field positions by locating
// the advancing LBA within the response across complete replies.
// ============================================================================
#include "ScsiDrive.h"
#include "QualityScanSession.h"
#include <iostream>

bool ScsiDrive::SupportsQCheck(DWORD firstAudio, DWORD lastAudio) {
    if (firstAudio > lastAudio || MonitoredReadStopped()) return false;
    if (m_qcheckProbed >= 0) return m_qcheckProbed == 1;
    if (!IsPlextor()) {
        m_qcheckProbed = 0;
        return false;
    }
    const DWORD last = firstAudio + (std::min)(149UL, lastAudio - firstAudio);
    for (BYTE mode : {BYTE(0), BYTE(1)}) {
        if (MonitoredReadStopped()) return false;
        BYTE cdb[12] = {0xE9, mode};
        for (int i=0; i<4; ++i) {
            cdb[5-i] = BYTE(firstAudio >> (i*8));
            cdb[9-i] = BYTE(last >> (i*8));
        }
        BYTE key=0, asc=0, ascq=0;
        const bool ok=SendSCSIWithSense(cdb,12,nullptr,0,&key,&asc,&ascq);
        // LiteOn drives also enter this probe. A rejected opcode never
        // started a session and its stop command would be rejected too.
        if (!ok && key==5 && !ascq && (asc==0x20 || asc==0x24)) {
            if (asc==0x20) return false;
            continue;
        }
        QualityScanSession probe([&] { return PlextorQCheckStop(); });
        if (!probe.StopOrClose([&] { CloseAfterScanFailure(); })) return false;
        if (ok && !MonitoredReadStopped()) {
            m_qcheckProbed = 1;
            return true;
        }
    }
    return false;
}

bool ScsiDrive::PlextorQCheckStart(DWORD startLBA, DWORD endLBA) {
    if (startLBA > endLBA || MonitoredReadStopped()) return false;
    m_qcheck.Begin(startLBA, endLBA);

	BYTE cdb[12] = {};
	cdb[0] = 0xE9;

	cdb[2] = static_cast<BYTE>((startLBA >> 24) & 0xFF);
	cdb[3] = static_cast<BYTE>((startLBA >> 16) & 0xFF);
	cdb[4] = static_cast<BYTE>((startLBA >> 8) & 0xFF);
	cdb[5] = static_cast<BYTE>(startLBA & 0xFF);

	cdb[6] = static_cast<BYTE>((endLBA >> 24) & 0xFF);
	cdb[7] = static_cast<BYTE>((endLBA >> 16) & 0xFF);
	cdb[8] = static_cast<BYTE>((endLBA >> 8) & 0xFF);
	cdb[9] = static_cast<BYTE>(endLBA & 0xFF);

	// Try subcommand 0x00 first (C1 scan — most Plextor models)
	cdb[1] = 0x00;
	BYTE senseKey = 0, asc = 0, ascq = 0;
	bool ok = SendSCSIWithSense(cdb, 12, nullptr, 0, &senseKey, &asc, &ascq);
	if (ok) {
		std::cout << "  [QCheck] Started with subcommand 0x00 (C1 mode)\n" << std::flush;
		return true;
	}

	// Fall back to subcommand 0x01 (C2 scan / combined mode)
    if (MonitoredReadStopped()) return false;
    cdb[1] = 0x01;
	senseKey = 0; asc = 0; ascq = 0;
	ok = SendSCSIWithSense(cdb, 12, nullptr, 0, &senseKey, &asc, &ascq);
	if (ok) {
		std::cout << "  [QCheck] Started with subcommand 0x01 (C2/combined mode)\n" << std::flush;
		return true;
	}

	std::cout << "  [QCheck] Both subcommands rejected (SK=0x"
		<< std::hex << static_cast<int>(senseKey) << std::dec << ")\n" << std::flush;
	return false;
}

bool ScsiDrive::PlextorQCheckPoll(int& c1, int& c2, int& cu,
	DWORD& currentLBA, bool& scanDone) {
    c1 = c2 = cu = 0;
    currentLBA = 0;
    scanDone = false;
    if (MonitoredReadStopped()) return false;
    if (!m_qcheck.Ready()) {
        PlextorScanState::Packet packet{};
        BYTE cdb[12] = {0xEB, 0x01};
        cdb[8] = BYTE(packet.size());
        BYTE key=0, asc=0, ascq=0;
        DWORD bytes=0;
        if (!SendSCSIWithSense(cdb,12,packet.data(),DWORD(packet.size()),
                               &key,&asc,&ascq,true,60,&bytes) ||
            !m_qcheck.Push(packet,bytes)) return false;
        if (!m_qcheck.Ready()) return true; // waiting for layout evidence
    }
    m_qcheck.Pop(c1,c2,cu,currentLBA,scanDone);
    return true;
}

bool ScsiDrive::PlextorQCheckStop() {
	BYTE cdb[12] = {};
	cdb[0] = 0xE9;
	cdb[1] = 0x00;

	BYTE senseKey = 0, asc = 0, ascq = 0;
	bool ok = SendSCSIWithSense(cdb, 12, nullptr, 0, &senseKey, &asc, &ascq);
	return ok;
}
