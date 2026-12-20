// ============================================================================
// ScsiDrive.Core.cpp - Core SCSI drive communication
// ============================================================================
#include "ScsiDrive.h"
#include "ScsiFieldPointer.h"
#include "EraseIdentity.h"
#include "DriveCapabilityParsing.h"
#include "WorkflowChecks.h"
#include <chrono>
#include <atomic>
#include <thread>
#include <vector>
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {
	// Allow reasonable tolerance because many drives quantize/approximate speed.
	static bool IsSpeedClose(WORD actualKbPerSec, WORD requestedKbPerSec) {
		if (requestedKbPerSec == 0 || actualKbPerSec == 0) return false;

		int requested = static_cast<int>(requestedKbPerSec);
		int actual = static_cast<int>(actualKbPerSec);
		int delta = std::abs(actual - requested);

		// Max of 1x (~176 KB/s) or 25% tolerance
		int tolerance = (std::max<int>)(static_cast<int>(CD_SPEED_1X), requested / 4);
		return delta <= tolerance;
	}

	static void DebugSpeedMessage(const char* msg) {
		OutputDebugStringA(msg);
	}

	// Logs the speed the drive actually reported (from MODE SENSE 0x2A, in
	// KB/s) alongside the requested multiplier, converting KB/s to approximate
	// x via CD_SPEED_1X (~176 KB/s). `verified` selects the wording: a matched
	// set vs. a quantized mismatch. A non-positive `multiplier` is a "max"
	// request, printed as "max" rather than "0x". The write half is omitted
	// when the drive reports 0 KB/s (common on a read-only operation) to avoid
	// noisy "~0x".
	static void LogActualSpeed(int multiplier, int writeMultiplier,
		WORD actualRead, WORD actualWrite, bool verified) {
		// Round to nearest, not truncate: drives report e.g. 700 KB/s for 4x,
		// and 700/176 truncates to 3. Round so 700 -> ~4x.
		auto kbpsToX = [](WORD kbps) -> int {
			if (CD_SPEED_1X == 0) return 0;
			return (static_cast<int>(kbps) + CD_SPEED_1X / 2) / CD_SPEED_1X;
		};

		// The drive may report the MMC "maximum" sentinel (0xFFFF) as the current
		// speed before it settles; show it as "max" instead of a bogus ~372x.
		const bool readIsMax = (actualRead == CD_SPEED_MAX);
		const bool writeIsMax = (actualWrite == CD_SPEED_MAX);
		const int readX = kbpsToX(actualRead);
		const int writeX = kbpsToX(actualWrite);

		char requested[24];
		if (multiplier <= 0)
			snprintf(requested, sizeof(requested), "max (write=%d)", writeMultiplier);
		else
			snprintf(requested, sizeof(requested), "%dx (write=%d)", multiplier, writeMultiplier);

		const char* verb = verified ? "drive set" : "drive reported";

		char readField[32];
		if (readIsMax)
			snprintf(readField, sizeof(readField), "read max");
		else
			snprintf(readField, sizeof(readField), "read ~%dx (%u KB/s)",
				readX, static_cast<unsigned>(actualRead));

		char dbg[256];
		if (actualWrite == 0) {
			// Read-only operation: drive reports no write speed. Omit the write half.
			snprintf(dbg, sizeof(dbg),
				"TrySetSpeedAndVerify: requested %s; %s %s.\n",
				requested, verb, readField);
		}
		else if (writeIsMax) {
			snprintf(dbg, sizeof(dbg),
				"TrySetSpeedAndVerify: requested %s; %s %s, write max.\n",
				requested, verb, readField);
		}
		else {
			snprintf(dbg, sizeof(dbg),
				"TrySetSpeedAndVerify: requested %s; %s %s, write ~%dx (%u KB/s).\n",
				requested, verb, readField,
				writeX, static_cast<unsigned>(actualWrite));
		}
		DebugSpeedMessage(dbg);
	}
}

// ── Open (lines 30–42) ──────────────────────────────────────────────────
// Opens \\.\X: as a raw device handle with GENERIC_READ | GENERIC_WRITE,
// enabling IOCTL_SCSI_PASS_THROUGH_DIRECT.  Resets cached capability
// probes (Q-Check, LiteOn scan) because the handle may target a
// different physical drive than last time.
//
// ── SendSCSI (lines 51–77) ──────────────────────────────────────────────
// Sends an arbitrary SCSI CDB via SCSI_PASS_THROUGH_DIRECT.  Allocates
// a buffer for the SPT structure plus 32 bytes of sense data, fills in
// the CDB, transfer direction, timeout, and data pointer, then calls
// DeviceIoControl.  Returns true on SCSI status GOOD (0x00); on CHECK
// CONDITION (0x02) the sense bytes are available to callers that use
// SendSCSIWithSense.

bool ScsiDrive::Open(wchar_t driveLetter) {
	std::wstring path = L"\\\\.\\" + std::wstring(1, driveLetter) + L":";
	HANDLE newHandle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
		FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);

	if (newHandle != INVALID_HANDLE_VALUE) {
		// Commit only after the new open succeeds. This preserves an existing
		// usable handle when a retarget attempt fails and prevents handle leaks
		// when Open() is called twice without an intervening Close().
		if (m_handle != INVALID_HANDLE_VALUE) {
			if (m_liteonScanActive) LiteOnScanStop();
			CloseHandle(m_handle);
		}
		m_handle = newHandle;
		m_eraseVolumeLocked = false;
		static std::atomic<uint64_t> nextOpenSession{0};
		m_openSession = nextOpenSession.fetch_add(1) + 1;
		m_driveLetter = driveLetter;   // remember so Reopen() can re-target
		m_doorLockCount = 0;
		// Reset cached probe results — new handle may be a different drive
		m_qcheckProbed = -1;
		m_liteonScanProbed = -1;
		m_liteonScanMethod = LiteOnScanMethod::Unknown;
		m_liteonLBA = m_liteonEndLBA = 0;
		m_liteonPosition = {};
		m_liteonScanActive = false;
		m_jitter = {};
        m_feTe = {};
		m_pioneerScanProbed = -1;
		m_pioneerSpeedMode = 0;
		m_cddaMainChannelFlags = 0xF8;  // Re-probe the CD-DA read form per drive
		m_cddaSectorType = 0x04;        // Re-probe the expected sector type too
		m_cddaReadFormProbed = false;
		m_cddaFormDiscovered = false;
		m_rawSectorLayout = RawSectorLayout::DataC2Sub;
		m_compactLayout = RawSectorLayout::DataC2Sub;
		m_lastReadSenseKey = 0;
		m_lastReadASC = 0;
		m_lastReadASCQ = 0;
		m_lastSeekSenseKey = 0;
		m_lastSeekASC = 0;
		m_lastSeekASCQ = 0;
		m_lastSeekUnsupported = false;
		m_lowestHonoredSpeed = -1;       // Re-probe the speed floor per drive/media
		m_c2Functional = true;
		m_c2Mode = C2Mode::NotSupported;
		m_c1BlockErrorsAvailable = false;
		m_currentSpeed = CD_SPEED_MAX;
		m_balanceRestoreMax = false;
		// Apply the per-firmware C2/subchannel layout before any menu workflow
		// can issue a combined raw read. This keeps rip and scan paths aligned
		// even when Drive Capabilities is not the first operation this session.
		LoadCachedCharacterization();
	}

	return newHandle != INVALID_HANDLE_VALUE;
}

void ScsiDrive::Close() {
    m_eraseVolumeLocked = false;
	m_jitter = {};
    m_feTe = {};
	if (m_handle != INVALID_HANDLE_VALUE && m_liteonScanActive)
		LiteOnScanStop();
	if (m_handle != INVALID_HANDLE_VALUE) {
		CloseHandle(m_handle);
		m_handle = INVALID_HANDLE_VALUE;
	}
	// Closing the handle releases any drive-held door lock; drop the ref-count so
	// a stale value can't suppress the lock CDB after the next Open().
	m_doorLockCount = 0;
	m_liteonScanActive = false;
	m_liteonScanMethod = LiteOnScanMethod::Unknown;
	m_liteonScanProbed = -1;
}

bool ScsiDrive::Reopen() {
	if (m_driveLetter == 0) return false;   // never opened — nothing to re-target
	wchar_t letter = m_driveLetter;          // Close() leaves m_driveLetter intact,
	Close();                                 // but capture it first to be safe
	return Open(letter);
}

bool ScsiDrive::SendSCSI(void* cdb, BYTE cdbLength, void* buffer, DWORD bufferSize,
	bool dataIn, DWORD timeoutSec) {
    return SendSCSIWithSense(cdb, cdbLength, buffer, bufferSize,
        nullptr, nullptr, nullptr, dataIn, timeoutSec);
}

bool ScsiDrive::SendSCSIWithSense(void* cdb, BYTE cdbLength, void* buffer, DWORD bufferSize,
	BYTE* senseKey, BYTE* asc, BYTE* ascq, bool dataIn, DWORD timeoutSec, DWORD* transferredBytes) {
	ScsiCommandSense details;
	const bool accepted = SendSCSIWithDetails(cdb, cdbLength, buffer, bufferSize, details,
		dataIn, timeoutSec, transferredBytes);
	if (senseKey) *senseKey = details.key;
	if (asc) *asc = details.asc;
	if (ascq) *ascq = details.ascq;
	return accepted;
}

bool ScsiDrive::SendSCSIWithDetails(void* cdb, BYTE cdbLength, void* buffer, DWORD bufferSize,
	ScsiCommandSense& details, bool dataIn, DWORD timeoutSec, DWORD* transferredBytes) {
	details = {};
	if (transferredBytes) *transferredBytes = 0;
	if (m_handle == INVALID_HANDLE_VALUE || !cdb || cdbLength == 0 ||
        cdbLength > sizeof(SCSI_PASS_THROUGH_DIRECT::Cdb) || (!buffer && bufferSize != 0)) {
        return false;
	}

	constexpr DWORD SENSE_SIZE = 32;
	std::vector<BYTE> sptdBuffer(sizeof(SCSI_PASS_THROUGH_DIRECT) + SENSE_SIZE);
	auto* sptd = reinterpret_cast<SCSI_PASS_THROUGH_DIRECT*>(sptdBuffer.data());
	ZeroMemory(sptd, sptdBuffer.size());

	sptd->Length = sizeof(SCSI_PASS_THROUGH_DIRECT);
	sptd->CdbLength = cdbLength;
	sptd->SenseInfoLength = SENSE_SIZE;

	// FIX: When buffer is null or size is 0, use SCSI_IOCTL_DATA_UNSPECIFIED
	// (no data transfer).  Using DATA_OUT with a null buffer causes some
	// SCSI miniport drivers to silently fail or drop the command entirely.
	if (buffer == nullptr || bufferSize == 0) {
		sptd->DataIn = SCSI_IOCTL_DATA_UNSPECIFIED;
		sptd->DataTransferLength = 0;
		sptd->DataBuffer = nullptr;
	}
	else {
		sptd->DataIn = dataIn ? SCSI_IOCTL_DATA_IN : SCSI_IOCTL_DATA_OUT;
		sptd->DataTransferLength = bufferSize;
		sptd->DataBuffer = buffer;
	}

	sptd->TimeOutValue = timeoutSec;
	sptd->SenseInfoOffset = sizeof(SCSI_PASS_THROUGH_DIRECT);
	memcpy(sptd->Cdb, cdb, cdbLength);

	DWORD bytesReturned;
	BOOL result = DeviceIoControl(m_handle, IOCTL_SCSI_PASS_THROUGH_DIRECT,
		sptd, static_cast<DWORD>(sptdBuffer.size()),
		sptd, static_cast<DWORD>(sptdBuffer.size()),
		&bytesReturned, nullptr);

	BYTE* sense = sptdBuffer.data() + sizeof(SCSI_PASS_THROUGH_DIRECT);
	if (!result) {
		// A transport failure has no valid SCSI sense data.  Preserve that
		// distinction explicitly so callers cannot mistake the zeroed sense
		// buffer for NO SENSE / RECOVERED ERROR and report the command as accepted.
		return false;
	}
    if (bytesReturned < sizeof(*sptd)) return false;
    if (sptd->ScsiStatus == 0) {
        details.key = 0;
    } else if (sptd->ScsiStatus == 0x02) {
        const size_t available = (std::min<size_t>)(sptd->SenseInfoLength,
            (std::min<size_t>)(SENSE_SIZE, bytesReturned - sizeof(*sptd)));
        details = ScsiCommandSense::Decode(sense, available);
        // A speed, seek or vendor command may consume the only notification
        // before a successful fallback. Never reuse this scan's TOC after it.
        if (m_balanceReads && details.hasCodes && BalanceProbeEvidence::MediaInvalidated(details.key,details.asc))
            m_balanceReads->mediumChanged=true;
    }
    const bool accepted = details.key <= 1;
    if (accepted && transferredBytes) *transferredBytes = sptd->DataTransferLength;
    return accepted;
}

bool ScsiDrive::RequestSpeed(int multiplier, int writeMultiplier) {
	m_currentSpeed = multiplier <= 0 ? CD_SPEED_MAX : static_cast<WORD>(multiplier * CD_SPEED_1X);

	// If no explicit write speed given, mirror the read speed
	WORD writeSpeed = CD_SPEED_MAX;
	if (writeMultiplier > 0)
		writeSpeed = static_cast<WORD>(writeMultiplier * CD_SPEED_1X);
	else if (multiplier > 0)
		writeSpeed = m_currentSpeed;

	BYTE cdb[12] = {};
	cdb[0] = SCSI_SET_CD_SPEED;
	cdb[2] = (m_currentSpeed >> 8) & 0xFF;
	cdb[3] = m_currentSpeed & 0xFF;
	cdb[4] = (writeSpeed >> 8) & 0xFF;
	cdb[5] = writeSpeed & 0xFF;

	// Pioneer vendor extension: byte 10 carries a speed-mode qualifier.
	// Bit 7 is always set; bit 6 is the EEP save flag (off so we don't
	// persist to EEPROM on every speed change). Bits 0-5 carry the current
	// session speed-mode value (0 = default/auto, 1 = Performance, 2 = Quiet,
	// 3 = Persistent Quiet) — kept in m_pioneerSpeedMode so an earlier
	// SetCdSpeedPioneer survives plain SetSpeed calls from the rip workflow.
	if (IsPioneer())
		cdb[10] = PIONEER_SPEED_EXT_FLAG | (m_pioneerSpeedMode & 0x3F);

	// Attempt command, then fallback with explicit sense if needed.
	bool sent = SendSCSI(cdb, 12, nullptr, 0, false);
	if (!sent && !BalanceReadStopped()) {
		BYTE sk = 0, asc = 0, ascq = 0;
		sent = SendSCSIWithSense(cdb, 12, nullptr, 0, &sk, &asc, &ascq, false);

		char dbg[160];
		snprintf(dbg, sizeof(dbg),
			"SetSpeed: initial send failed, fallback=%d SK=0x%02X ASC=0x%02X ASCQ=0x%02X\n",
			sent ? 1 : 0, sk, asc, ascq);
		DebugSpeedMessage(dbg);
	}

	return sent;
}

bool ScsiDrive::TrySetSpeedAndVerify(int multiplier, int writeMultiplier,
	WORD* outActualRead, WORD* outActualWrite) {
	if (!RequestSpeed(multiplier, writeMultiplier)) return false;

	// For "max" requests, command success is considered success. Only read
	// back the actual speed when a caller wants it (out-pointer supplied), so
	// tight SetSpeed(0) loops don't pay for an extra MODE SENSE each call. When
	// we do read it, log the confirmation line as well since we have the value.
	if (multiplier <= 0) {
		if (outActualRead || outActualWrite) {
			WORD actualRead = 0, actualWrite = 0;
			if (GetActualSpeed(actualRead, actualWrite)) {
				if (outActualRead) *outActualRead = actualRead;
				if (outActualWrite) *outActualWrite = actualWrite;
				LogActualSpeed(multiplier, writeMultiplier, actualRead, actualWrite, true);
			}
		}
		return true;
	}

	const WORD requestedRead = static_cast<WORD>(multiplier * CD_SPEED_1X);
	const WORD requestedWrite = (writeMultiplier > 0)
		? static_cast<WORD>(writeMultiplier * CD_SPEED_1X)
		: requestedRead;

	bool verified = false;
	bool gotAnySpeed = false;
	WORD lastRead = 0, lastWrite = 0;

	for (int attempt = 0; attempt < 3; attempt++) {
		if (BalanceReadStopped()) break;
		WORD actualRead = 0, actualWrite = 0;
		if (GetActualSpeed(actualRead, actualWrite)) {
			gotAnySpeed = true;
			lastRead = actualRead;
			lastWrite = actualWrite;

			bool readOk = IsSpeedClose(actualRead, requestedRead);
			bool writeOk = IsSpeedClose(actualWrite, requestedWrite);
			if (readOk && writeOk) {
				verified = true;
				break;
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(80));
	}

	if (outActualRead) *outActualRead = lastRead;
	if (outActualWrite) *outActualWrite = lastWrite;

	// Log the actual drive-reported speed in both cases: on success to confirm
	// what speed a scan/rip will run at, and on mismatch to show how the drive
	// quantized the request. If every GetActualSpeed call failed, lastRead/
	// lastWrite are still 0 — that's "couldn't read it back," not "drive
	// reported 0," so say so distinctly rather than logging a bogus ~0x.
	if (gotAnySpeed) {
		LogActualSpeed(multiplier, writeMultiplier, lastRead, lastWrite, verified);
	}
	else {
		char dbg[160];
		snprintf(dbg, sizeof(dbg),
			"TrySetSpeedAndVerify: requested %dx (write=%d); command sent but "
			"could not read back actual speed (MODE SENSE 0x2A failed).\n",
			multiplier, writeMultiplier);
		DebugSpeedMessage(dbg);
	}

	return verified;
}

// PREVENT ALLOW MEDIUM REMOVAL (0x1E). Reference-counted: the physical lock CDB
// is sent only when the count transitions 0->1, and the unlock CDB only when it
// returns 1->0, so nested DriveDoorLockGuard scopes compose. Prevent=1 sets the
// door-locked bit. A drive that doesn't support it answers CHECK CONDITION,
// which we swallow — locking is best-effort convenience, never a hard gate.
bool ScsiDrive::PreventMediumRemoval(bool prevent) {
	if (m_handle == INVALID_HANDLE_VALUE) return false;

	bool issue;
	BYTE preventBit;
	if (prevent) {
		issue = (m_doorLockCount++ == 0);   // send lock only on the first acquire
		preventBit = 0x01;
	}
	else {
		if (m_doorLockCount == 0) return true;          // already unlocked
		issue = (--m_doorLockCount == 0);   // send unlock only on the last release
		preventBit = 0x00;
	}
	if (!issue) return true;

	BYTE cdb[6] = { 0x1E, 0x00, 0x00, 0x00, preventBit, 0x00 };
	BYTE sk = 0, asc = 0, ascq = 0;
	SendSCSIWithSense(cdb, 6, nullptr, 0, &sk, &asc, &ascq, /*dataIn=*/false);
	return (sk == 0);
}

bool ScsiDrive::Eject() {
	if (m_handle == INVALID_HANDLE_VALUE) return false;
	// Force the tray unlocked first: a scan/rip guard may still hold a lock, and
	// an intentional eject must always win. Reset the ref-count and send the raw
	// unlock so the OS eject below isn't blocked by a door-locked drive.
	if (m_doorLockCount > 0) {
		m_doorLockCount = 0;
		BYTE unlockCdb[6] = { 0x1E, 0x00, 0x00, 0x00, 0x00, 0x00 };
		BYTE sk = 0, asc = 0, ascq = 0;
		SendSCSIWithSense(unlockCdb, 6, nullptr, 0, &sk, &asc, &ascq, /*dataIn=*/false);
	}
	DWORD bytesReturned;
	return DeviceIoControl(m_handle, IOCTL_STORAGE_EJECT_MEDIA,
		nullptr, 0, nullptr, 0, &bytesReturned, nullptr) != 0;
}

// ── Read Error Recovery mode page (0x01) — EXPERIMENTAL ─────────────────────
// Reads mode page 0x01 via MODE SENSE(10) with block descriptors disabled, so the
// page sits at a fixed offset. Copies the whole page (page code..end) into `page`,
// sets `pageBytes` to the total page size, and returns the Read Retry Count (byte
// 3). Returns false if the drive won't return the page or it looks malformed.
bool ScsiDrive::ReadErrorRecoveryPage(BYTE* page, int& pageBytes, BYTE& retryCount) {
	pageBytes = 0;
	retryCount = 0;
	if (m_handle == INVALID_HANDLE_VALUE) return false;

	// MODE SENSE(10): DBD=1 (no block descriptors), PC=0 (current values), page 0x01.
	BYTE cdb[10] = { 0x5A, 0x08, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 64, 0x00 };
	BYTE buf[64] = {};
	if (!SendSCSI(cdb, 10, buf, sizeof(buf), /*dataIn=*/true)) return false;

	// 8-byte header; block-descriptor length is bytes 6-7 (0 when DBD honored).
	int blockDescLen = (static_cast<int>(buf[6]) << 8) | buf[7];
	int off = 8 + blockDescLen;
	if (off + 2 > static_cast<int>(sizeof(buf))) return false;
	if ((buf[off] & 0x3F) != 0x01) return false;          // not the Read Error Recovery page

	int total = static_cast<int>(buf[off + 1]) + 2;        // page length field + the 2-byte header
	if (total < 4 || total > 32 || off + total > static_cast<int>(sizeof(buf)))
		return false;

	memcpy(page, buf + off, total);
	pageBytes = total;
	retryCount = buf[off + 3];                             // byte 3 = Read Retry Count
	return true;
}

// Writes a modified mode page 0x01 back via MODE SELECT(10). `page` is `pageBytes`
// long (as returned by ReadErrorRecoveryPage). The 8-byte parameter-list header is
// zeroed and the PS/SPF bits are cleared (both must be 0 on MODE SELECT).
bool ScsiDrive::WriteErrorRecoveryPage(const BYTE* page, int pageBytes) {
	if (m_handle == INVALID_HANDLE_VALUE) return false;
	if (pageBytes < 4 || pageBytes > 32) return false;

	BYTE param[8 + 32] = {};
	memcpy(param + 8, page, pageBytes);
	param[8] &= 0x3F;                    // clear PS/SPF — reserved as 0 on MODE SELECT
	int total = 8 + pageBytes;

	BYTE cdb[10] = {};
	cdb[0] = 0x55;                       // MODE SELECT(10)
	cdb[1] = 0x10;                       // PF=1 (page format), SP=0 (do not save to NV)
	cdb[7] = static_cast<BYTE>((total >> 8) & 0xFF);
	cdb[8] = static_cast<BYTE>(total & 0xFF);

	BYTE sk = 0, asc = 0, ascq = 0;
	return SendSCSIWithSense(cdb, 10, param, total, &sk, &asc, &ascq, /*dataIn=*/false)
		&& sk == 0;
}

// ── ReadErrorRecoveryGuard ──────────────────────────────────────────────────
ReadErrorRecoveryGuard::ReadErrorRecoveryGuard(ScsiDrive& drive, int desiredRetry, bool active)
	: m_drive(drive) {
	if (!active || desiredRetry < 0 || desiredRetry > 255) return;

	BYTE page[32] = {};
	int bytes = 0;
	BYTE origRetry = 0;
	if (!m_drive.ReadErrorRecoveryPage(page, bytes, origRetry)) return;  // page unavailable
	m_origRetry = origRetry;
	memcpy(m_savedPage, page, bytes);
	m_savedBytes = bytes;

	if (static_cast<int>(origRetry) == desiredRetry) {
		// Already at the requested value — nothing to change, nothing to restore.
		m_effRetry = origRetry;
		m_honored = true;
		return;
	}

	page[3] = static_cast<BYTE>(desiredRetry);            // byte 3 = Read Retry Count
	if (!m_drive.WriteErrorRecoveryPage(page, bytes)) return;
	m_applied = true;

	// Read back so we can report whether the drive honored (or clamped) the value.
	BYTE verify[32] = {};
	int vbytes = 0;
	BYTE effRetry = 0;
	if (m_drive.ReadErrorRecoveryPage(verify, vbytes, effRetry)) {
		m_effRetry = effRetry;
		m_honored = (static_cast<int>(effRetry) == desiredRetry);
	}
}

ReadErrorRecoveryGuard::~ReadErrorRecoveryGuard() {
	if (m_applied && m_savedBytes > 0) {
		m_drive.WriteErrorRecoveryPage(m_savedPage, m_savedBytes);  // restore original page
	}
}

// The storage driver supplies a media-change count even when the replacement
// disc is already ready. Zero is a valid count; a missing/short response is not.
static std::optional<MediaIdentity> QueryMediaIdentity(HANDLE handle, uint64_t session) {
	if (handle == INVALID_HANDLE_VALUE) return std::nullopt;
	ULONG count = 0;
	DWORD returned = 0;
	if (!DeviceIoControl(handle, IOCTL_STORAGE_CHECK_VERIFY,
		nullptr, 0, &count, sizeof(count), &returned, nullptr)
		|| returned != sizeof(count)) return std::nullopt;
	return MediaIdentity{session, static_cast<uint32_t>(count)};
}

std::optional<MediaIdentity> ScsiDrive::ReadMediaIdentity() const {
    return QueryMediaIdentity(m_handle, m_openSession);
}

std::optional<MediaIdentity> ScsiDrive::ReadEraseIdentity(DWORD budgetMs) {
    try {
        const auto result = EraseIdentity::Read(m_handle, budgetMs,
            [session = m_openSession](HANDLE handle) { return QueryMediaIdentity(handle, session); });
        if (!IsOpen()) Close(); // worker retained the original handle, clear only cached state
        return result;
    } catch (const std::system_error&) {
        // No worker could be started. Never fall back to unbounded synchronous I/O.
        return std::nullopt;
    } catch (const std::bad_alloc&) {
        return std::nullopt;
    }
}

bool ScsiDrive::TestUnitReady() {
	BYTE cdb[6] = { 0x00 };
	BYTE dummy[4] = {};
	BYTE sk = 0, asc = 0, ascq = 0;
	const bool commandOk = SendSCSIWithSense(
		cdb, 6, dummy, 0, &sk, &asc, &ascq, true);
	// sense 0/0/0 = ready. sense 02/3A/xx = Medium Not Present (caller should
	// prompt). 02/04/xx = becoming ready (not ready *yet*, but media is there).
	return commandOk;
}

bool ScsiDrive::WaitForDriveReady(int timeoutSeconds) {
	const auto deadline = std::chrono::steady_clock::now()
		+ std::chrono::seconds((std::max)(0, timeoutSeconds));

	while (true) {
		BYTE cdb[6] = { 0x00 };
		BYTE dummy[4] = {};
		BYTE senseKey = 0, asc = 0, ascq = 0;

		const bool commandOk = SendSCSIWithSense(
			cdb, 6, dummy, 0, &senseKey, &asc, &ascq, true);

		if (commandOk) return true;

		// Always make one readiness attempt, including for a zero-second
		// non-blocking check, then enforce the deadline on every retry path.
		if (std::chrono::steady_clock::now() >= deadline)
			return false;

		if (senseKey == 0x06) {
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			continue;
		}

		if (senseKey == 0x02 && asc == 0x04) {
			std::this_thread::sleep_for(std::chrono::milliseconds(250));
			continue;
		}

		if (senseKey == 0x02 && asc != 0x3A) {
			std::this_thread::sleep_for(std::chrono::milliseconds(250));
			continue;
		}

		std::this_thread::sleep_for(std::chrono::milliseconds(500));
	}
}

bool ScsiDrive::GetMediaStatus(DriveHealthCheck& status) {
	status = DriveHealthCheck{};
	status.driveResponding = IsOpen();
	if (!status.driveResponding) return false;

	BYTE cdb[6] = { 0x00 };
	BYTE dummy[4] = {};
	BYTE senseKey = 0, asc = 0, ascq = 0;

	const bool commandOk = SendSCSIWithSense(
		cdb, 6, dummy, 0, &senseKey, &asc, &ascq, true);
    // Only explicit readiness/no-medium/spin-up responses establish media
    // state. Transport errors and unknown sense data remain unavailable.
	if (!WorkflowChecks::MediaStateKnown(commandOk, senseKey, asc))
		return false;

	status.mediaReady = commandOk;
	status.mediaPresent = (senseKey != 0x02 || asc != 0x3A);
	status.trayOpen = (senseKey == 0x02 && asc == 0x3A && ascq == 0x02);
	status.spinningUp = (senseKey == 0x02 && asc == 0x04);

	if (status.mediaPresent && status.mediaReady) {
		BYTE tocCdb[10] = { 0x43, 0x00, 0, 0, 0, 0, 0, 0, 4, 0 };
		std::vector<BYTE> toc(4);
		if (SendSCSI(tocCdb, 10, toc.data(), 4)) {
			status.mediaType = "CD";
		}
	}

	return true;
}

bool ScsiDrive::GetMediaProfile(WORD& profileCode, std::string& profileName) {
	// GET CONFIGURATION (0x46) — request current profile only
	BYTE cdb[10] = { 0x46, 0x01, 0, 0, 0, 0, 0, 0, 16, 0 };
	BYTE buf[16] = {};

	if (!SendSCSI(cdb, 10, buf, 16)) {
		profileCode = 0;
		profileName = "Unknown";
		return false;
	}

	// Current profile is at bytes 6-7 of the feature header
	profileCode = (static_cast<WORD>(buf[6]) << 8) | buf[7];

	profileName = DriveCapabilityParsing::MediaProfileName(profileCode);

	return true;
}

std::string ScsiDrive::GetSenseDescription(BYTE senseKey, BYTE asc, BYTE ascq) {
	switch (senseKey) {
	case 0x00: return "No Sense";
	case 0x01: return "Recovered Error";
	case 0x02:
		if (asc == 0x04) return "Drive Not Ready (spinning up)";
		if (asc == 0x3A) return "Medium Not Present";
		return "Not Ready";
	case 0x03:
		if (asc == 0x02) return "No Seek Complete";
		if (asc == 0x11) return "Unrecovered Read Error";
		if (asc == 0x14) return "Track Following Error";
		return "Medium Error";
	case 0x04: return "Hardware Error";
	case 0x05:
		if (asc == 0x20) return "Illegal Request (invalid command opcode)";
		if (asc == 0x24) return "Illegal Request (invalid field in CDB)";
		if (asc == 0x26) return "Illegal Request (invalid field in parameter list)";
		return "Illegal Request";
	case 0x06: return "Unit Attention (media changed)";
	case 0x0B: return "Aborted Command";
	default: {
		char buf[8];
		snprintf(buf, sizeof(buf), "0x%02X", senseKey);
		return std::string("Unknown Error (") + buf + ")";
	}
	}
}

// Use the same handle for removal prevention, exclusive access and SCSI.
bool ScsiDrive::LockEraseTarget(const MediaIdentity& expected) {
    DWORD returned = 0;
    PREVENT_MEDIA_REMOVAL removal{TRUE};
    if (!IsOpen() || !DeviceIoControl(m_handle, IOCTL_STORAGE_EJECTION_CONTROL,
        &removal, sizeof(removal), nullptr, 0, &returned, nullptr)) return false;

    // A swap during lock acquisition must not even dismount the replacement.
    if (g_interrupt.IsInterrupted() || ReadMediaIdentity() != expected) {
        Close();
        return false;
    }

    CDROM_EXCLUSIVE_LOCK request{};
    request.Access.RequestType = ExclusiveAccessLockDevice;
    memcpy(request.CallerName, "OptiScan", sizeof("OptiScan"));
    auto acquire = [&] {
        return DeviceIoControl(m_handle, IOCTL_CDROM_EXCLUSIVE_ACCESS,
            &request, sizeof(request), nullptr, 0, &returned, nullptr) != FALSE;
    };
    if (acquire()) return true;

    // ERROR_BAD_COMMAND indicates a mounted file system. Never bypass it with
    // CDROM_LOCK_IGNORE_VOLUME. Dismount only after an exclusive volume lock
    // succeeds (no open files), and only after explicit erase confirmation.
    if (GetLastError() == ERROR_BAD_COMMAND &&
        DeviceIoControl(m_handle, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &returned, nullptr)) {
        m_eraseVolumeLocked = true;
        if (!g_interrupt.IsInterrupted() && ReadMediaIdentity() == expected &&
            DeviceIoControl(m_handle, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &returned, nullptr)
            && acquire()) return true;
    }
    // The locks are per handle. Close also releases them on partial acquisition.
    Close();
    return false;
}

bool ScsiDrive::ReleaseEraseTarget() {
    DWORD returned = 0;
    CDROM_EXCLUSIVE_ACCESS release{};
    release.RequestType = ExclusiveAccessUnlockDevice;
    const bool unlocked = DeviceIoControl(m_handle, IOCTL_CDROM_EXCLUSIVE_ACCESS,
        &release, sizeof(release), nullptr, 0, &returned, nullptr) != FALSE;
    const bool volume = !m_eraseVolumeLocked || DeviceIoControl(m_handle, FSCTL_UNLOCK_VOLUME,
        nullptr, 0, nullptr, 0, &returned, nullptr);
    m_eraseVolumeLocked = false;
    PREVENT_MEDIA_REMOVAL removal{FALSE};
    const bool ejectable = DeviceIoControl(m_handle, IOCTL_STORAGE_EJECTION_CONTROL,
        &removal, sizeof(removal), nullptr, 0, &returned, nullptr) != FALSE;
    if (unlocked && volume && ejectable) return true;
    Close();
    return false;
}

bool ScsiDrive::SpinDown() {
	if (m_handle == INVALID_HANDLE_VALUE) return false;

	// START STOP UNIT (0x1B): Start=0, LoEj=0 → spin down without ejecting
	BYTE cdb[6] = {};
	cdb[0] = 0x1B;   // START STOP UNIT
	// cdb[4] bits: LoEj=0, Start=0 → stop the motor
	BYTE dummy[4] = {};
	return SendSCSI(cdb, 6, dummy, 0, false);
}

bool ScsiDrive::SetCdSpeedPioneer(int multiplier, BYTE speedModeValue,
	bool eepSave, int writeMultiplier) {
	// Remember the chosen mode so plain SetSpeed calls preserve it for the
	// rest of the session (or persist via EEPROM when eepSave is set).
	m_pioneerSpeedMode = speedModeValue & 0x3F;

	m_currentSpeed = multiplier <= 0 ? CD_SPEED_MAX : static_cast<WORD>(multiplier * CD_SPEED_1X);

	WORD writeSpeed = CD_SPEED_MAX;
	if (writeMultiplier > 0)
		writeSpeed = static_cast<WORD>(writeMultiplier * CD_SPEED_1X);
	else if (multiplier > 0)
		writeSpeed = m_currentSpeed;

	BYTE cdb[12] = {};
	cdb[0] = SCSI_SET_CD_SPEED;
	cdb[2] = (m_currentSpeed >> 8) & 0xFF;
	cdb[3] = m_currentSpeed & 0xFF;
	cdb[4] = (writeSpeed >> 8) & 0xFF;
	cdb[5] = writeSpeed & 0xFF;

	// Pioneer vendor byte 10: bit 7 always set, bit 6 = EEP save,
	// bits 0-5 = speed/session mode value (masked to 6 bits).
	cdb[10] = PIONEER_SPEED_EXT_FLAG | (speedModeValue & 0x3F);
	if (eepSave)
		cdb[10] |= PIONEER_SPEED_EEP_SAVE;

	BYTE sk = 0, asc = 0, ascq = 0;
	bool sent = SendSCSIWithSense(cdb, 12, nullptr, 0, &sk, &asc, &ascq, false);

	char dbg[192];
	snprintf(dbg, sizeof(dbg),
		"SetCdSpeedPioneer: %dx mode=0x%02X eep=%d -> sent=%d SK=0x%02X ASC=0x%02X ASCQ=0x%02X\n",
		multiplier, cdb[10], eepSave ? 1 : 0, sent ? 1 : 0, sk, asc, ascq);
	DebugSpeedMessage(dbg);

	return sent;
}
