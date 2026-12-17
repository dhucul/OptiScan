// Speed and CD read probes shared by the drive and transport tests.
#include "ScsiDrive.h"
#include "DriveCapabilityParsing.h"
#include "InterruptHandler.h"
#include <cctype>
#include <cstdio>

void ScsiDrive::SetSpeed(int multiplier, int writeMultiplier) {
	// TOC and hidden-track detection normally reset to maximum. Hold the
	// drive at 4x through the metadata reads preceding Disc Balance.
	if (m_balanceRefresh && multiplier == 0) {
		m_balanceRestoreMax = true;
		multiplier = 4;
	}
	(void)TrySetSpeedAndVerify(multiplier, writeMultiplier, nullptr, nullptr);
}

bool ScsiDrive::GetModePage2A(std::vector<BYTE>& pageData) {
	pageData.clear();
	// Validate both the transport and the response header. Padding in the
	// receive buffer must never supply a missing byte of a speed field.
	for (bool ten : {true, false}) {
		const DWORD size = ten ? 512 : 255;
		const size_t header = ten ? 8 : 4;
		std::vector<BYTE> response(size, 0);
		BYTE cdb[10] = { static_cast<BYTE>(ten ? 0x5A : 0x1A), 0x08, 0x2A };
		if (ten) cdb[7] = static_cast<BYTE>(size >> 8);
		cdb[ten ? 8 : 4] = static_cast<BYTE>(size);
		DWORD transferred = 0;
		if (!SendSCSIWithSense(cdb, ten ? 10 : 6, response.data(), size,
				nullptr, nullptr, nullptr, true, 60, &transferred) ||
			transferred < header || transferred > size) continue;
		const size_t declared = ten ? DriveCapabilityParsing::ReadBE16(response.data()) + 2 : response[0] + 1;
		const size_t available = (std::min)(static_cast<size_t>(transferred), declared);
		const size_t offset = header + (ten ? DriveCapabilityParsing::ReadBE16(response.data()+6) : response[3]);
		if (offset + 2 > available || (response[offset] & 0x3F) != 0x2A) continue;
		const size_t pageSize = response[offset+1] + 2;
		if (offset + pageSize > available) continue;
		pageData.assign(response.begin()+offset, response.begin()+offset+pageSize);
		return true;
	}
	return false;
}

bool ScsiDrive::GetActualSpeed(WORD& readSpeed, WORD& writeSpeed) {
	std::vector<BYTE> page;
	if (!GetModePage2A(page) || page.size() < 16)
		return false;

	readSpeed = (page[14] << 8) | page[15];   // Legacy current read speed (kB/s)

	// Page 2Ah has two layouts in the field:
	//   legacy (20h-byte page): Current Write Speed at bytes 20-21
	//   MMC-3+ extended page:   Current Write Speed at bytes 28-29
	// Bytes 18-19 are Maximum Write Speed in the legacy layout and must never
	// be presented as the speed the drive selected.
	if (page.size() >= 30)
		writeSpeed = (page[28] << 8) | page[29];
	else if (page.size() >= 22)
		writeSpeed = (page[20] << 8) | page[21];
	else
		writeSpeed = 0;

	return true;
}

bool ScsiDrive::SupportsC1BlockErrors() const {
	return m_c1BlockErrorsAvailable;
}

namespace {
std::string ToUpperAscii(std::string value) {
	std::transform(value.begin(), value.end(), value.begin(),
		[](unsigned char c) { return static_cast<char>(std::toupper(c)); });
	return value;
}
}

bool ScsiDrive::CheckC2Support() {
	return CheckC2SupportAt(0, false);
}

bool ScsiDrive::CheckC2SupportAt(DWORD audioLBA, bool balance, BalanceProbeEvidence* evidence) {
    BalanceProbeEvidence local;
    if (balance && !evidence) evidence=&local;
    ScopedBalanceReads scope(*this,balance ? evidence : nullptr);
	auto stopped = [&] { return balance && BalanceReadStopped(); };
	if (stopped()) return false;
	// Disc Balance needs only the read transport at a known audio address.
	// Keep the general capability check's C1 characterization separate.
	auto probe = [&](BYTE* cdb, BYTE* data, DWORD size, BYTE* sk, BYTE* asc, BYTE* ascq) {
		if (stopped()) return false;
		cdb[2] = static_cast<BYTE>(audioLBA >> 24);
		cdb[3] = static_cast<BYTE>(audioLBA >> 16);
		cdb[4] = static_cast<BYTE>(audioLBA >> 8);
		cdb[5] = static_cast<BYTE>(audioLBA);
		DWORD transferred = 0;
		const bool ok = SendSCSIWithSense(cdb, 12, data, size, sk, asc, ascq, true, 60, &transferred);
        if (balance && evidence) {
            evidence->lba = audioLBA;
            if (!ok || transferred!=size) {
                evidence->Failure(BalanceProbeEvidence::Phase::C2,audioLBA,*sk,*asc,*ascq,ok);
            } else {
                const BYTE* counters = data + AUDIO_SECTOR_SIZE;
                evidence->pointers = CountC2Pointers(counters);
                evidence->blocks = size == SECTOR_WITH_C2_SIZE ? counters[295] : -1;
            }
        }
		if (balance) return ok && transferred == size && !stopped();
		return ok || *sk == 0x01;
	};
	std::string vendor, model;
	GetDriveInfo(vendor, model);

	char dbg[256];
	snprintf(dbg, sizeof(dbg), "CheckC2Support: vendor='%s' model='%s'\n", vendor.c_str(), model.c_str());
	OutputDebugStringA(dbg);

	const std::string vendorUpper = ToUpperAscii(vendor);
	const std::string modelUpper = ToUpperAscii(model);

	// HL-DT-ST/LG slim USB GP-series drives accept MMC READ CD with C2
	// requested, but some firmware returns a non-audio status/padding pattern
	// in the 296-byte C2 area for every clean sector.  That makes OptiScan
	// report a whole disc as C2-damaged while audio-only rippers like
	// cdparanoia complete cleanly.  Treat MMC C2 as unavailable on this family
	// and let secure/paranoid reads rely on reread consensus instead.
	if (vendorUpper.find("HL-DT-ST") != std::string::npos &&
		modelUpper.find("DVDRAM GP") != std::string::npos) {
		m_c2Mode = C2Mode::NotSupported;
		m_c1BlockErrorsAvailable = false;
		m_c2Functional = false;
		OutputDebugStringA("CheckC2Support: HL-DT-ST DVDRAM GP-series reports unreliable MMC C2; disabling C2.\n");
		return false;
	}

	// Try Plextor D8 vendor command — works on genuine Plextor drives and
	// many Lite-On drives that share the same chipset/firmware (rebrands).
	// QPXTools uses the same approach: probe D8 on both vendors.
	if (vendorUpper.find("PLEXTOR") != std::string::npos ||
		vendorUpper.find("LITE-ON") != std::string::npos ||
		vendorUpper.find("LITEON") != std::string::npos) {
		BYTE cdb[12] = { 0xD8, 0, 0, 0, 0, 0, 0, 0, 1, 0x02, 0, 0 };
		std::vector<BYTE> buffer(SECTOR_WITH_C2_SIZE);
		BYTE sk = 0, a = 0, aq = 0;
		bool ok = probe(cdb, buffer.data(), SECTOR_WITH_C2_SIZE, &sk, &a, &aq);

		snprintf(dbg, sizeof(dbg), "CheckC2Support: D8 probe ok=%d sk=0x%02X asc=0x%02X ascq=0x%02X\n",
			ok, sk, a, aq);
		OutputDebugStringA(dbg);

		if (ok) {
			m_c2Mode = C2Mode::PlextorD8;
			m_c1BlockErrorsAvailable = true;
			OutputDebugStringA("CheckC2Support: PlextorD8 mode, C1 available\n");
			return true;
		}

		OutputDebugStringA("CheckC2Support: D8 rejected, falling through to standard MMC\n");
	}
	else {
		OutputDebugStringA("CheckC2Support: Not a Plextor/LiteOn vendor, skipping D8\n");
	}

	// Discover the accepted CD-DA read form at a normal sector before the C2
	// probe, so drives that reject the CD-DA-typed 0x04 form (e.g. Pioneer BD
	// burners) are probed with the form they actually accept (sector type 0x00)
	// rather than being mis-reported as having no C2 support.
	if (stopped()) return false;
	EnsureCddaReadForm(audioLBA);
	if (stopped()) return false;

	// C2 + block error bits (byte 9 bits 2:1 = 10b -> 0xFC)
	// MMC spec: ErrorPointers returns 296 bytes — 294 C2 pointers + C1/C2
	// block error counts in bytes 294-295.  The drive accepted the 296-byte
	// layout, so bytes 294-295 are structurally present.  A short probe
	// cannot distinguish "drive doesn't populate the field" from "disc is
	// pristine and C1 genuinely = 0".  Enable C1 collection and let the
	// full scan (200k+ sectors) validate — if the drive reports C1, we will
	// see it over a full disc.
	BYTE cdb1[12] = { SCSI_READ_CD, m_cddaSectorType, 0, 0, 0, 0, 0, 0, 1, static_cast<BYTE>(m_cddaMainChannelFlags | 0x04), 0x00, 0 };
	std::vector<BYTE> buffer(SECTOR_WITH_C2_SIZE);
	BYTE sk = 0, a = 0, aq = 0;
	bool ok = probe(cdb1, buffer.data(), SECTOR_WITH_C2_SIZE, &sk, &a, &aq);
	if (!ok && !stopped() && !m_cddaReadFormProbed && m_cddaMainChannelFlags == 0xF8) {
		cdb1[9] = 0x10 | 0x04;
		ok = probe(cdb1, buffer.data(), SECTOR_WITH_C2_SIZE, &sk, &a, &aq);
		if (ok) {
			m_cddaMainChannelFlags = 0x10;
			m_cddaReadFormProbed = true;
			OutputDebugStringA("CheckC2Support: 0xF8+C2 rejected; using 0x10+C2.\n");
		}
	}

	snprintf(dbg, sizeof(dbg), "CheckC2Support: ErrorPointers probe ok=%d sk=0x%02X\n", ok, sk);
	OutputDebugStringA(dbg);

	if (ok) {
		// A previous D8 probe says nothing about the MMC block counters.
		const bool knownMmcCounters = m_c2Mode == C2Mode::ErrorPointers && m_c1BlockErrorsAvailable;
		m_c2Mode = C2Mode::ErrorPointers;
		// ErrorPointers defines bytes 294-295 as C1/C2 block error counts,
		// but many drives (especially MediaTek-based) accept the 296-byte
		// layout without populating these fields.  Use heuristic probe;
		// for reliable C1 data, use Q-Check (0xE9/0xEB) instead.
		m_c1BlockErrorsAvailable = balance ? knownMmcCounters : ProbeC1BlockErrors();
		snprintf(dbg, sizeof(dbg), "CheckC2Support: ErrorPointers mode, C1=%d\n",
			m_c1BlockErrorsAvailable);
		OutputDebugStringA(dbg);
		return true;
	}

	// C2 error block (byte 9 bits 2:1 = 01b -> 0xFA)
	BYTE cdb2[12] = { SCSI_READ_CD, m_cddaSectorType, 0, 0, 0, 0, 0, 0, 1, static_cast<BYTE>(m_cddaMainChannelFlags | 0x02), 0x00, 0 };
	ok = probe(cdb2, buffer.data(), balance ? AUDIO_SECTOR_SIZE + C2_POINTER_BYTES : SECTOR_WITH_C2_SIZE, &sk, &a, &aq);
	if (!ok && !stopped() && !m_cddaReadFormProbed && m_cddaMainChannelFlags == 0xF8) {
		cdb2[9] = 0x10 | 0x02;
		ok = probe(cdb2, buffer.data(), balance ? AUDIO_SECTOR_SIZE + C2_POINTER_BYTES : SECTOR_WITH_C2_SIZE, &sk, &a, &aq);
		if (ok) {
			m_cddaMainChannelFlags = 0x10;
			m_cddaReadFormProbed = true;
			OutputDebugStringA("CheckC2Support: 0xF8+C2 block rejected; using 0x10+C2.\n");
		}
	}
	if (ok) {
		m_c2Mode = C2Mode::ErrorBlock;
		m_c1BlockErrorsAvailable = false;  // ErrorBlock has different layout
		OutputDebugStringA("CheckC2Support: ErrorBlock mode, C1 not available\n");
		return true;
	}

    if (stopped()) return false;
	m_c2Mode = C2Mode::NotSupported;
	m_c1BlockErrorsAvailable = false;
	OutputDebugStringA("CheckC2Support: No C2 mode supported\n");
	return false;
}
