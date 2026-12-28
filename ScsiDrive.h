// ============================================================================
// ScsiDrive.h - Low-level SCSI drive communication
// ============================================================================
#pragma once

#include "ScsiTypes.h"
#include "DriveTypes.h"
#include "Constants.h"
#include "MediaIdentity.h"
#include "LiteOnScanState.h"
#include "LiteOnJitter.h"
#include <functional>
#include <map>
#include "PlextorScanState.h"
#include <windows.h>
#include "InterruptHandler.h"
#include <winioctl.h>     // DEVICE_TYPE — required by ntddstor.h
#include <ntddcdrm.h>
#include <ntddscsi.h>
#include <vector>
#include <string>
#include <algorithm>
#include <array>
#include <utility>

struct ScsiCommandSense;
class ScsiDrive {
private:
	HANDLE m_handle = INVALID_HANDLE_VALUE;
	bool m_eraseVolumeLocked = false;
	uint64_t m_openSession = 0;
	wchar_t m_driveLetter = 0;   // remembered on Open() so Reopen() can re-target
	WORD m_currentSpeed = CD_SPEED_MAX;
	// Only prior successful SET/readback pairs for one mounted disc. Keep the
	// original command because firmware may round 176 kB/s to 176.4 per 1x.
	std::optional<MediaIdentity> m_rateMedia;
	std::map<WORD, WORD> m_readRequests; // reported kB/s -> accepted command
	void RecordReadRate(MediaIdentity media, WORD request, WORD reported) {
		if (media.openSession != OpenSession()) return;
		if (m_rateMedia != media) {
			m_rateMedia = media;
			m_readRequests.clear();
		}
		std::erase_if(m_readRequests, [request](const auto& p) { return p.second == request; });
		const int mult = request / CD_SPEED_1X;
		if (!mult || request % CD_SPEED_1X || reported == CD_SPEED_MAX) return;
		const int scaled = mult * AUDIO_SECTOR_SIZE * 75;
		if (reported == request || reported == scaled / 1000 || reported == (scaled + 999) / 1000)
			m_readRequests[reported] = request;
	}
	bool ReadCapabilitiesPage(std::vector<BYTE>& page, bool restoring);
	bool ReadCurrentSpeed(WORD& read, WORD& write, bool restoring);
	friend class ScopedBalanceRefresh;
    friend class ScopedMeasurementPrescan;
    bool m_holdPrescanSpeed = false;
    friend class ScopedBalanceReads;
    friend class ScopedLeadAreaReadForm;
    BalanceProbeEvidence* m_balanceReads = nullptr;
    bool BalanceReadStopped() const {
        return m_balanceReads && (m_balanceReads->mediumChanged || g_interrupt.IsInterrupted());
    }
	bool m_balanceRefresh = false;
	bool m_balanceRestoreMax = false;
	bool CheckC2SupportAt(DWORD audioLBA, bool balance, BalanceProbeEvidence* evidence = nullptr);
    // READ CD error field 01b supplies just the bitmap. For 10b skip
    // the summary and undefined pad byte before counting any pointers.
    static const BYTE* BalanceMmcBitmap(const BYTE* data, bool extended, MmcC2Summary& summary) {
        summary = {};
        if (!extended) return data;
        summary.reported = data[0];
        data += 2;
        for (int i = 0; i < C2_POINTER_BYTES; ++i) summary.bitmapOr |= data[i];
        return data;
    }
    static int CountC2Pointers(const BYTE* data, bool countBytes = false) {
        int count = 0;
        for (int i = 0; i < C2_POINTER_BYTES; ++i) {
            if (countBytes) count += data[i] != 0 && data[i] != 0xFF;
            else for (BYTE b = data[i]; b; b >>= 1) count += b & 1;
        }
        return count;
    }
	C2Mode m_c2Mode = C2Mode::NotSupported;
	bool m_c1BlockErrorsAvailable = false;     // Only the vendor D8 packet has separate block counters.
	int m_maxRetries = 5;
	int m_retryDelayMs = 100;
	bool m_c2Functional = true;        // C2 pointer data is actually populated
	int m_doorLockCount = 0;           // Ref-count for PreventMediumRemoval (tray lock)
	bool m_doorLockConfirmed = false;   // Only valid while the count is positive

	// Current Pioneer SET CD SPEED byte-10 mode (bits 0-5 of speed-mode value).
	// Sticky for the lifetime of the open handle so that SetSpeed/Quiet/Perf
	// mode choices made via SetCdSpeedPioneer survive subsequent plain
	// SetSpeed calls from the rip workflow. Zero = default/no mode override.
	BYTE m_pioneerSpeedMode = 0;

	// Main-channel selection byte (READ CD CDB[9]) used for CD-DA reads.
	// Starts at 0xF8 (sync + headers + user data + EDC/ECC). Some drives —
	// notably Hitachi-LG (HL-DT-ST) — reject that combination for a CD-DA
	// typed read and return CHECK CONDITION instantly without touching the
	// disc, producing an all-zero rip. When 0xF8 is refused we fall back to
	// 0x10 (user-data-only — the canonical CD-DA read) and cache it for the
	// rest of the session so every later read uses the accepted form. The
	// audio bytes are identical between the two forms for CD-DA, so the
	// switch is transparent to offset/CRC/AccurateRip. Reset on Open().
	BYTE m_cddaMainChannelFlags = 0xF8;

	// True once a CD-DA read has succeeded, fixing m_cddaMainChannelFlags to a
	// form the drive accepts. After that a read failure is a genuine medium
	// error (bad sector), so we must NOT waste a second attempt with the
	// alternate form — the 0xF8->0x10 probe only runs until the form is known.
	bool m_cddaReadFormProbed = false;

	// Expected Sector Type used in the READ CD CDB[1] for CD-DA reads. Starts
	// at 0x04 (CD-DA). Some drives — notably modern Pioneer BD burners (e.g.
	// BDR-S13U) — return CHECK CONDITION for a CD-DA-typed READ CD and only
	// accept expected-sector-type 0 (any). When the 0x04 forms are refused the
	// fallback ladder switches to 0x00 and caches it for the session. For an
	// audio track the returned 2352 bytes are identical. Reset on Open().
	BYTE m_cddaSectorType = 0x04;

	// True once any READ CD form has returned GOOD this session, fixing the
	// accepted (m_cddaSectorType, m_cddaMainChannelFlags) pair. Gates the lazy
	// EnsureCddaReadForm() probe so subchannel/pregap/C2 reads can adopt the
	// same form ReadCdAudio discovers, without re-probing every sector. Distinct
	// from m_cddaReadFormProbed, which additionally resolves the HL-DT-ST
	// GOOD-but-zero ambiguity for the audio main channel. Reset on Open().
	bool m_cddaFormDiscovered = false;
	// Some firmware returns READ CD + C2 + raw subchannel as data/sub/C2
	// instead of the MMC data/C2/sub order. Characterization validates the
	// Q-channel CRC and caches the observed layout for extraction.
	RawSectorLayout m_rawSectorLayout = RawSectorLayout::Unknown;
	RawSectorLayout m_compactLayout = RawSectorLayout::Unknown;
	RawSectorLayout LayoutFor(int c2Bytes) const {
		return c2Bytes == C2_POINTER_BYTES ? m_compactLayout : m_rawSectorLayout;
	}

	// Sense (key/ASC/ASCQ) of the most recent failed CD-DA read. Lets the
	// copy workflow report *why* a drive rejected extraction instead of
	// guessing. Populated by ReadCdAudio; reset on Open().
	BYTE m_lastReadSenseKey = 0;
	BYTE m_lastReadASC = 0;
	BYTE m_lastReadASCQ = 0;

	// Sense of the most recent SEEK(10) (see SeekToLBA). SeekToLBA returns a
	// bare bool, so without this an empty tray (ASC 0x3A) is indistinguishable
	// from a disc still spinning up (ASC 0x04). Reset on Open().
	BYTE m_lastSeekSenseKey = 0;
	BYTE m_lastSeekASC = 0;
	BYTE m_lastSeekASCQ = 0;
	bool m_lastSeekUnsupported = false;

	// ── Cached capability probe results ─────────────────────
	PlextorScanState m_qcheck;
    int m_qcheckProbed = -1;           // -1 = not probed, 0 = unsupported, 1 = supported
	int m_liteonScanProbed = -1;       // -1 = not probed, 0 = unsupported, 1 = supported
	LiteOnScanMethod m_liteonScanMethod = LiteOnScanMethod::Unknown;
	DWORD m_liteonLBA = 0, m_liteonEndLBA = 0;
	LiteOnPositionGuard m_liteonPosition;
    int m_liteonLastC2 = 0;
	bool m_liteonScanActive = false;
    LiteOnJitterState m_jitter;
    bool JitterReady(const std::function<bool()>& current);
    bool JitterCommand(BYTE variant, DWORD at, JitterSample& sample, bool& rejected);
    bool JitterPacket(DWORD at, DWORD count, JitterSample& sample, const std::function<bool()>& current);
    LiteOnFeTeState m_feTe;
    bool FeTeReady(const std::function<bool()>& current);
    bool FeTeCommand(bool init, DWORD address, FeTeSample& packet);
    bool FeTeInit(DWORD address, const std::function<bool()>& current);
    bool FeTePacket(DWORD first, DWORD count, FeTeSample& sample, const std::function<bool()>& current);
	int m_pioneerScanProbed = -1;      // -1 = not probed, 0 = unsupported, 1 = supported

	// Lowest read-speed multiplier the drive will actually honor, discovered by
	// GetLowestHonoredSpeed(): request 1x, read back what MODE SENSE 0x2A reports
	// the drive clamped to. -1 = not yet probed. Cached for the open handle
	// since the floor is a fixed drive/media property; reset on Open().
	int m_lowestHonoredSpeed = -1;

	void LoadCachedCharacterization();

public:
	// ── Type aliases for backward compatibility ──────────────
	using C2ReadOptions = ::C2ReadOptions;  // Re-export from ScsiTypes.h

	ScsiDrive() = default;
	~ScsiDrive() { Close(); }

	// Non-copyable
	ScsiDrive(const ScsiDrive&) = delete;
	ScsiDrive& operator=(const ScsiDrive&) = delete;

	// ── Core operations ──────────────────────────────────────
	bool Open(wchar_t driveLetter);
	void Close();
    // A failed end-session command has already been attempted. Close must
    // not issue another vendor command while the device state is unknown.
    void CloseAfterScanFailure() { m_liteonScanActive=false; Close(); }
	// Close and re-Open the same drive letter. Drops the OS handle and all
	// per-handle driver state carried over from the prior (read) session, so the
	// next operation runs on a clean handle. Returns false (handle left closed)
	// if the re-Open fails.
	bool Reopen();
	bool IsOpen() const { return m_handle != INVALID_HANDLE_VALUE; }
    bool MonitoredReadStopped() const { return g_interrupt.IsInterrupted() || BalanceReadStopped(); }
	wchar_t GetDriveLetter() const { return m_driveLetter; }

	// ── Speed control ────────────────────────────────────────
	void SetSpeed(int multiplier, int writeMultiplier = -1);
	// Command status only. Disc Balance verifies the read speed independently
	// because a read-only drive may not report a matching write speed.
	bool RequestSpeed(int multiplier, int writeMultiplier = -1);

	// Non-breaking helper: attempts set + best-effort verify using MODE SENSE 2Ah.
	// Returns true when command was accepted and (for explicit speed requests) verification matched.
	bool TrySetSpeedAndVerify(int multiplier, int writeMultiplier = -1,
		WORD* outActualRead = nullptr, WORD* outActualWrite = nullptr);

	WORD GetCurrentSpeed() const { return m_currentSpeed; }
	std::map<WORD, WORD> VerifiedReadRates(std::optional<MediaIdentity>& media) const {
		media.reset();
		if (m_readRequests.empty() || !m_rateMedia || m_rateMedia->openSession != OpenSession())
			return {};
		if (ReadMediaIdentity() != m_rateMedia) return {};
		media = m_rateMedia;
		return m_readRequests;
	}
	void ForgetReadRate(MediaIdentity media, WORD reported) {
		if (m_rateMedia == media) m_readRequests.erase(reported);
	}
	bool GetActualSpeed(WORD& readSpeed, WORD& writeSpeed);
	// A started firmware scan must verify both rates even after Cancel.
	// This is a read-only check. It never requests a speed change.
	bool ReadCleanupSpeed(WORD& readSpeed, WORD& writeSpeed) {
		return ReadCurrentSpeed(readSpeed, writeSpeed, true);
	}

	// Discovers the lowest read speed the drive will actually honor. Requests 1x
	// and reads back what the drive clamped to via MODE SENSE 0x2A; many drives
	// refuse 1x for CD-DA and silently run at 4x/8x/10x, so the clamped value is
	// the true floor. Returns a multiplier (>=1); falls back to 1 if the speed
	// can't be read back. Only cache a measured floor. Even a probe without
	// apply can change the speed, so preserve the prior setting when needed.
	int GetLowestHonoredSpeed(bool apply = false);
    bool LowestSpeedKnown() const { return m_lowestHonoredSpeed > 0; }

	// ── Sector reading ───────────────────────────────────────
	bool ReadSector(DWORD lba, BYTE* audio, BYTE* subchannel);
	bool ReadSectorTraced(DWORD lba, BYTE* audio, BYTE* subchannel, C2ReadTrace* trace);
	// Extract one complete raw P-W response from a focused audio reread.
	bool ReadRawPWAt(DWORD first, DWORD count, DWORD at, BYTE* subchannel);
	bool ReadSectorWithC2(DWORD lba, BYTE* audio, BYTE* subchannel, int& c2Errors);
	bool ReadSectorAudioOnly(DWORD lba, BYTE* audio, C2ReadTrace* trace = nullptr);
	bool ReadSectorsAudioOnly(DWORD startLBA, DWORD count, BYTE* audio);
	bool ReadSectorsAudioOnly(DWORD startLBA, DWORD count, BYTE* audio, C2ReadTrace* trace);
	bool ReadDataSector(DWORD lba, BYTE* data);
	bool ReadDataSectorWithSubchannel(DWORD lba, BYTE* data, BYTE* subchannel);
	bool ReadSectorQ(DWORD lba, int& qTrack, int& qIndex);
	bool ReadSectorQSingle(DWORD lba, int& qTrack, int& qIndex);
	bool ReadSectorQAdaptive(DWORD lba, int& qTrack, int& qIndex,
		DWORD pregapLBA, DWORD startLBA);
	bool ReadSectorQAnyType(DWORD lba, int& qTrack, int& qIndex, bool* metadata = nullptr);
	// One READ CD command. Only position records with usable absolute times
	// are returned. A drive can report a different LBA than the one requested.
	enum class PregapRead { RawPW, QOnly, AudioQ };
	struct QPosition {
		DWORD lba;
		int track, index, displacement;
		int relativeFrames = -1; // Invalid relative time does not invalidate the absolute position.
		bool crcChecked = false;
		BYTE control = 0;
	};
	struct PregapReadStats {
		unsigned failed = 0, shortReads = 0, badCrc = 0, nonPosition = 0, invalid = 0, stale = 0;
		// P is independent of the Q CRC. Keep the last command's reliable
		// levels in request coordinates until a timestamp offset is known.
		struct PLevel { DWORD requested; bool pause; };
		std::vector<PLevel> levels;
		// Requested slots with bad position CRCs or invalid position encoding
		// in the last transfer. Failed commands supply no position evidence.
		std::vector<DWORD> damagedPositions;
		// Capture only the requested slot during a focused boundary read.
		// The payload is diagnostic even when the position fails validation.
		struct Trace {
			DWORD requested = MAXDWORD;
			std::array<BYTE, 12> bytes{};
			uint16_t stored = 0, calculated = 0;
			bool present = false;
			const char* result = "not returned";
		} trace;
	};
	// Discover the supported CD-DA request before the normal pregap scan.
	std::vector<QPosition> ReadInitialPregapQBlock(DWORD first, DWORD count, PregapRead form,
		PregapReadStats& stats);
	std::vector<QPosition> ReadPregapQBlock(DWORD first, DWORD count, PregapRead form,
		PregapReadStats& stats);
	// Reads the Q-subchannel CONTROL nibble (bit0=pre-emphasis, bit1=copy
	// permitted, bit2=data track, bit3=4-channel) from an ADR=1 position frame.
	// This is the authoritative *in-track* copy of the flags; the TOC's lead-in
	// copy can disagree. Returns false if no CRC-valid ADR=1 frame is read.
	bool ReadSectorQControl(DWORD lba, int& control);

	// ── Enhanced C2 reading ──────────────────────────────────
	bool ReadSectorWithC2Ex(DWORD lba, BYTE* audio, BYTE* subchannel, int& c2Errors,
		BYTE* c2Raw, const C2ReadOptions& options,
		BYTE* outSenseKey = nullptr, BYTE* outASC = nullptr, BYTE* outASCQ = nullptr,
		int* outC1BlockErrors = nullptr, int* outC2BlockErrors = nullptr);
	bool ReadSectorWithC2ExMultiPass(DWORD lba, BYTE* audio, BYTE* subchannel,
		int& c2Errors, BYTE* c2Raw, const C2ReadOptions& options,
		BYTE* outSenseKey = nullptr, BYTE* outASC = nullptr, BYTE* outASCQ = nullptr);
	bool PlextorReadC2(DWORD lba, BYTE* audio, int& c2Errors, BYTE* c2Raw, bool countBytes,
		BYTE* outSenseKey = nullptr, BYTE* outASC = nullptr, BYTE* outASCQ = nullptr,
		int* outC1BlockErrors = nullptr, int* outC2BlockErrors = nullptr,
		bool* shortTransfer = nullptr);
	// Validation and rip decisions need the negotiated bitmap and every
	// command outcome. A fallback may have replaced a damaged response.
	bool ReadCheckedC2(DWORD lba, BYTE* audio, BYTE* sub, int& pointers, BYTE* bitmap = nullptr,
		C2ReadTrace* recorded = nullptr) {
		C2ReadTrace local;
		C2ReadOptions options;
		options.trace = recorded ? recorded : &local;
		return ReadSectorWithC2Ex(lba, audio, sub, pointers, bitmap, options) &&
			options.trace->Usable(pointers) && !BalanceReadStopped();
	}
	bool IsPlextor();
	bool IsPioneer();
	bool SupportsC1BlockErrors() const;

	// ── Plextor Q-Check hardware quality scan ────────────────
	// Uses vendor commands 0xE9 (start scan) and 0xEB (poll results) to
	// perform the same C1/C2/CU measurement that QPXTool uses.  The drive
	// scans at ~1x internally; no audio data is transferred.
	bool PlextorQCheckStart(DWORD startLBA, DWORD endLBA);
	bool PlextorQCheckPoll(int& c1, int& c2, int& cu, DWORD& currentLBA, bool& scanDone);
	bool PlextorQCheckStop();
    bool PlextorHasBufferedPoll() const { return m_qcheck.Ready(); }
	bool SupportsQCheck(DWORD firstAudio = 0, DWORD lastAudio = 149);

	// ── LiteOn/MediaTek quality scan (0xDF vendor command) ───
	// Used by QPXTool for MediaTek-based LiteOn, ASUS, and Plextor OEM
	// drives.  Similar to Q-Check but uses a different command set.
	bool SupportsLiteOnScan(DWORD firstAudio = 0, DWORD lastAudio = 224,
        BalanceProbeEvidence* evidence = nullptr, const std::function<bool()>& current = {});
	// A managed sweep owns the stop budget even if initialization fails.
    bool LiteOnScanStart(DWORD startLBA, DWORD endLBA, bool callerOwnsStop = false,
        const std::function<bool()>& current = {});
	bool LiteOnScanPoll(int& c1, int& c2, int& cu, DWORD& currentLBA, bool& scanDone,
		DWORD* measuredSectors = nullptr, bool* sampleValid = nullptr, DWORD* requestedSectors = nullptr,
        const std::function<bool()>& current = {});
	bool LiteOnScanStop();
	bool LiteOnScanMeasuresCu() const { return LiteOnMethodMeasuresCu(m_liteonScanMethod); }
	const char* LiteOnScanMethodName() const {
		return LiteOnScanMeasuresCu() ? "LiteOn/MediaTek (measured intervals)"
			: "LiteOn/MediaTek (counter samples; CU unavailable)";
	}

	// ── LiteOn/MediaTek jitter & beta scan (0xDF/0x1B vendor command) ─
    // Experimental raw observations. A probe never contributes to scan totals.
    bool SupportsLiteOnJitter(DWORD first, DWORD last, const std::function<bool()>& current = {});
    bool LiteOnJitterStart(DWORD first, DWORD last, const std::function<bool()>& current = {});
    bool LiteOnJitterPoll(JitterSample& sample, bool& done, const std::function<bool()>& current = {});
    void LiteOnJitterStop();
    const LiteOnJitterState& JitterState() const { return m_jitter; }

	// ── LiteOn/MediaTek focus/tracking-error scan (0xDF/0x08 vendor command) ─
    // Experimental DF 08 01 initialization, DF 08 02 readback. A fresh
    // positioned trial is required for each scan, even on the same handle.
    // With a sweep plan, CL9P stays in one guarded session across all ranges.
    Cl99Servo::Snapshot ReadIhasServo(const DriveCapabilities& caps, const std::function<bool()>& current,
                                     Cl99Servo::Sweep* sweep = nullptr, Cl99Servo::BlankSweep* blank = nullptr);
    bool SupportsLiteOnFeTe(DWORD first, DWORD last, const std::function<bool()>& current = {});
    bool LiteOnFeTeStart(DWORD first, DWORD last, const std::function<bool()>& current = {});
    bool LiteOnFeTePoll(FeTeSample& sample, bool& done, const std::function<bool()>& current = {});
    void LiteOnFeTeStop();
    const LiteOnFeTeState& FeTeState() const { return m_feTe; }

	// ── Pioneer quality scan (0x3B/0x3C vendor commands) ─────
	// Uses Pioneer's two-phase WRITE/READ BUFFER protocol to perform
	// hardware-driven BLER/E22 error scanning. The drive scans internally and
	// reports C1 (BLER) plus a raw E22 diagnostic count per time slice. E22 is
	// not exposed as verified C2/E32 or CU.
	//   Send scan request: CDB 3B 02 E1 (WRITE BUFFER)
	//   Read scan results: CDB 3C 02 E1 (READ BUFFER)
	bool SupportsPioneerScan(const std::vector<std::pair<DWORD,DWORD>>& audio = {});
	bool PioneerScanStart(DWORD startLBA, DWORD endLBA);
	bool PioneerScanPoll(int& c1, int& e22, int& cu, DWORD& currentLBA,
		bool& scanDone, bool* outValid = nullptr, DWORD* measuredSectors = nullptr);
	bool PioneerScanStop();

	// ── Drive capabilities ───────────────────────────────────────
	bool CheckC2Support();
	bool CheckBalanceC2Support(DWORD audioLBA, BalanceProbeEvidence* evidence = nullptr) {
        return CheckC2SupportAt(audioLBA, true, evidence);
    }
	bool BalanceRestorePending() const { return m_balanceRestoreMax; }
    uint64_t OpenSession() const { return m_openSession; }
    C2Mode ActiveC2Mode() const {
        return m_c2Functional ? m_c2Mode : C2Mode::NotSupported;
    }
	bool GetDriveInfo(std::string& vendor, std::string& model);
	// Device identity, advertised features and buffer size only. No speed
	// commands or active media probes.
	bool ReadDriveMetadata(DriveCapabilities& caps);
	bool ReadDriveIdentity(DriveCapabilities& caps);
	struct SpeedSnapshot {
		uint64_t session = 0;
		WORD read = 0, write = 0;
		bool writer = false;
		bool CanRestore() const { return read && (!writer || write); }
	};
	SpeedSnapshot CaptureInspectionSpeeds(DriveCapabilities& caps);
	bool RequestInspectionSpeed(const SpeedSnapshot& saved, WORD read);
	SpeedSnapshot ReadDrivePerformance(DriveCapabilities& caps, bool probeCD);
	bool VerifyInspectionSpeeds(const SpeedSnapshot& saved, DriveCapabilities& caps);
	bool DetectCapabilities(DriveCapabilities& caps);
	bool GetModePage2A(std::vector<BYTE>& pageData);
	bool TestOverread(bool leadIn);
	bool Characterize(const std::vector<std::pair<DWORD,DWORD>>& audio, DWORD leadOutLBA,
		const DriveCapabilities& caps, DriveCharacterization& result,
		const std::function<bool()>& current);
	void ApplyCharacterization(const DriveCharacterization& profile);
	RawSectorLayout GetRawSectorLayout() const {
		return m_c2Mode == C2Mode::ErrorBlock ? m_compactLayout : m_rawSectorLayout;
	}

	// ── Chipset / controller identification ──────────────────────
	bool DetectChipset(ChipsetInfo& info);

	// ── Drive offset detection ───────────────────────────────
	bool DetectDriveOffset(OffsetDetectionResult& result);
	bool LookupAccurateRipOffset(DriveOffsetInfo& info);
	bool DetectOffsetFromPregap(int trackStartLBA, int& estimatedOffset);

	// ── Plextor "Hide CDR Media" (vendor mode page 0x31) ─────
	// When enabled, a Plextor drive reports inserted CD-R / CD-RW media
	// as pressed CD on subsequent disc-info queries. Useful for working
	// around audio copy-protection schemes whose behaviour changes when
	// the inserted disc is detected as CD-R, and for re-ripping CD-R
	// backups of protected pressings.
	bool SupportsHideCDRMedia();
	bool SetHideCDRMedia(bool enable);

	// ── Plextor PoweRec (0xED) ───────────────────────────────
	// Optimal write-power calibration. Smarter than generic SEND OPC (0x54)
	// on supported Plextor writers; query state or toggle on/off.
	bool GetPoweRec(bool& enabled);
	bool SetPoweRec(bool enable);

	// ── Plextor SpeedRead (0xE9 / 0xBB) ──────────────────────
	// Lifts the RPC-derived read-speed cap on CD-ROM media so the drive
	// runs at its true physical maximum. Apply once at session start.
	bool SetSpeedRead(bool enable);

	// ── Plextor SilentMode (0xE9 / 0xD8) ─────────────────────
	// Reduces drive noise by capping spin-up speed and softening seeks.
	// Useful for long unattended secure / paranoid rip sessions.
	bool GetSilentMode(bool& enabled);
	bool SetSilentMode(bool enable);

	// ── Plextor TLA / hardware revision (0xF1 mode 9) ────────
	// Board-revision string stored in EEPROM (e.g. "0301"). Disambiguates
	// firmware-identical drives with different hardware silicon.
	bool GetPlextorTLA(std::string& tla);

	// ── Plextor TestWrite (0xE9 / 0xBE) ──────────────────────
	// When enabled, the drive simulates writes (laser stays at read power)
	// so the next WriteDisc pass dry-runs the full pipeline without burning
	// anything. Always pair an enable with a disable after the write.
	bool SetPlextorTestWrite(bool enable);

	// ── Plextor VariRec for CD (0xE9 / 0x02) ─────────────────
	// Variable write-strategy: lets the host nudge laser power off the
	// firmware default to tune burn quality on stubborn CD-R media.
	// powerOffset is signed (-4..+4 on most generations); 0 = factory.
	bool GetVariRecCD(bool& enabled, int& powerOffset);
	bool SetVariRecCD(bool enable, int powerOffset);

	// ── Media control ────────────────────────────────────────
	bool Eject();
	bool SpinDown();
	// PREVENT ALLOW MEDIUM REMOVAL (0x1E): lock (prevent=true) or unlock the
	// tray. Locking during a long rip/scan stops an accidental eject-button or
	// OS eject from interrupting the operation. Reference-counted so nested
	// guards compose; the physical lock is issued only on the outermost lock and
	// released only on the outermost unlock. Harmless no-op on drives that reject
	// it. Eject() force-clears the lock first, so an intentional eject always works.
	bool PreventMediumRemoval(bool prevent);
	bool GetMediaProfile(WORD& profileCode, std::string& profileName);
	bool LockEraseTarget(const MediaIdentity& expected);
	bool ReleaseEraseTarget();
    std::optional<MediaIdentity> ReadEraseIdentity(DWORD budgetMs);

	// ── MMC disc structure queries (no sector I/O) ───────────
	bool ReadDiscStructure(int& sessions, int& lastTrack);
	bool ReadTrackInfo(int trackNumber, DWORD& startLBA, DWORD& trackLength,
		bool& isAudio, int& session, int& mode);

	// ── Raw SCSI access ──────────────────────────────────────
	bool SendSCSI(void* cdb, BYTE cdbLength, void* buffer, DWORD bufferSize,
		bool dataIn = true, DWORD timeoutSec = 60);
	// Optional data length is zero on failure; callers must validate the fields
	// they consume even when the SCSI status indicates success.
	bool SendSCSIWithSense(void* cdb, BYTE cdbLength, void* buffer, DWORD bufferSize,
		BYTE* senseKey, BYTE* asc, BYTE* ascq, bool dataIn = true,
		DWORD timeoutSec = 60, DWORD* transferredBytes = nullptr);
	bool SendSCSIWithDetails(void* cdb, BYTE cdbLength, void* buffer, DWORD bufferSize,
		ScsiCommandSense& details, bool dataIn, DWORD timeoutSec, DWORD* transferredBytes);
	bool SeekToLBA(DWORD lba);
	// Only a current, complete Invalid Command Operation Code response.
	bool LastSeekUnsupported() const { return m_lastSeekUnsupported; }
	// True when the last SeekToLBA() failed because the tray holds no disc.
	// Lets callers say "no disc" instead of the useless "could not seek".
	bool LastSeekFoundNoMedium() const {
		return m_lastSeekSenseKey == 0x02 && m_lastSeekASC == 0x3A;
	}

	// ── Read Error Recovery mode page (0x01) — EXPERIMENTAL ──
	// MODE SENSE(10)/MODE SELECT(10) accessors for the drive's Read Error Recovery
	// parameters. ReadErrorRecoveryPage returns the raw page bytes (>= 4) plus the
	// Read Retry Count (byte 3); WriteErrorRecoveryPage writes a modified page back.
	// Used by ReadErrorRecoveryGuard to cap the drive's internal retries so the host
	// controls recovery during a secure rip. `page` buffers must be >= 32 bytes.
	bool ReadErrorRecoveryPage(BYTE* page, int& pageBytes, BYTE& retryCount);
	bool WriteErrorRecoveryPage(const BYTE* page, int pageBytes);

	// ── Enhanced error handling ──────────────────────────────
	bool GetMediaStatus(DriveHealthCheck& status);
	bool TestUnitReady();
	std::optional<MediaIdentity> ReadMediaIdentity() const;
	bool WaitForDriveReady(int timeoutSeconds = 30);
	std::string GetSenseDescription(BYTE senseKey, BYTE asc, BYTE ascq);

	// Sense of the most recent failed CD-DA read (see m_lastReadSenseKey).
	// Returns false if no read failure has been recorded this session.
	bool GetLastReadSense(BYTE& senseKey, BYTE& asc, BYTE& ascq) const {
		senseKey = m_lastReadSenseKey;
		asc = m_lastReadASC;
		ascq = m_lastReadASCQ;
		return m_lastReadSenseKey != 0 || m_lastReadASC != 0 || m_lastReadASCQ != 0;
	}

	// ── Retry configuration ──────────────────────────────────
	void SetMaxRetries(int retries) { m_maxRetries = retries; }
	void SetRetryDelay(int delayMs) { m_retryDelayMs = delayMs; }

	// Get drive-specific configuration if available
	bool GetDriveSpecificConfig(DriveSpecificConfig& config) const;

	// Classify the drive against knownDriveConfigs / knownDriveFamilies.
	// Curated takes precedence over a family match. `outFamilyName` is set
	// when the result is KnownGoodFamily, left untouched otherwise.
	DriveTier GetDriveTier(std::string* outFamilyName = nullptr) const;

	// Apply drive-specific settings for optimal audio extraction

	// Display user-friendly recommendations for this drive
	static void DisplayDriveRecommendations(const DriveCapabilities& caps,
		const DriveCharacterization& observed);

	// Get recommendation text for current drive
	std::string GetDriveRecommendationText() const;

	// Pioneer-specific SET CD SPEED with vendor byte 10 control.
	// speedModeValue: bits 0-5 speed/session mode (0 = default).
	// eepSave: if true, setting persists to EEPROM across power cycles.
	bool SetCdSpeedPioneer(int multiplier, BYTE speedModeValue = 0,
		bool eepSave = false, int writeMultiplier = -1);

private:
	// Issues one READ CD for `count` CD-DA sectors starting at `lba`, with the
	// given subchannel-selection byte (CDB[10]), into `buffer`. Uses the cached
	// CD-DA main-channel form and transparently falls back from 0xF8 to 0x10
	// (caching the accepted form) when the drive rejects 0xF8. Shared by
	// ReadSector, ReadSectorAudioOnly, and ReadSectorsAudioOnly.
	bool ReadCdAudio(DWORD lba, DWORD count, BYTE subSelect, BYTE* buffer, DWORD bufferSize,
        C2ReadTrace* trace = nullptr);

	// Reads the audio interval [lba, lba+sectors) purely to move the head so a
	// LiteOn vendor scan accumulates real error/servo counts. Chunked <= 16
	// sectors per read (0xFFFE ATAPI transfer ceiling). Read failures are ignored
	// — a defective sector is itself a scan result the drive counts.
    bool LiteOnScanStopped(const std::function<bool()>& current) const {
        return MonitoredReadStopped() || (current && !current());
    }
	bool LiteOnScanDriveHead(DWORD lba, DWORD sectors, const std::function<bool()>& current = {});

	// Lazily probe and cache the READ CD form (expected sector type + main
	// channel) the drive accepts for CD-DA, using a throwaway 1-sector read at
	// `lba`. No-op once m_cddaFormDiscovered is set. Lets subchannel, pregap,
	// and C2 reads adopt the same form ReadCdAudio would (e.g. expected sector
	// type 0x00 on Pioneer BD burners) instead of hard-coding 0x04/0xF8.
	void EnsureCddaReadForm(DWORD lba);

	// Issues one Pioneer WRITE BUFFER (0x3B) scan request for [lba, lba+count)
	// followed immediately by a READ BUFFER (0x3C) to retrieve the result —
	// QPxTool's cmd_cd_errc_read + cmd_cd_errc_getdata performed back-to-back.
	// On success fills c1 (BLER) and e22 with the parsed counters, already
	// passed through the >300 firmware-garbage guard. Shared by the probe and
	// the per-slice poll. Returns false if either transport hard-fails.
	bool PioneerScanReadSlice(DWORD lba, DWORD count, int& c1, int& e22,
		bool* outValid, bool& rejected);

	bool ReadSectorQRaw(DWORD lba, int& qTrack, int& qIndex);
	bool ParseRawSubchannel(const BYTE* sub, int& qTrack, int& qIndex);
	bool ProbeC2Liveness();
};

// Scope low-level command evidence to this drive and this diagnostic, including
// reads made by helpers that normally return only the final buffer.
class ScopedBalanceReads {
    ScsiDrive& drive;
    BalanceProbeEvidence* previous;
    const bool restoreMode;
    const uint64_t session;
    const C2Mode priorMode;
    const bool priorC1;
public:
    ScopedBalanceReads(ScsiDrive& d,BalanceProbeEvidence* evidence,bool isolateMode=false)
        : drive(d), previous(d.m_balanceReads), restoreMode(isolateMode),
          session(d.m_openSession), priorMode(d.m_c2Mode), priorC1(d.m_c1BlockErrorsAvailable) {
        if (evidence) drive.m_balanceReads=evidence;
    }
    ~ScopedBalanceReads() {
        // A nested hardware scan may consume the only unit attention on a
        // drive without a media generation counter. The outer TOC is stale too.
        if (previous && drive.m_balanceReads && drive.m_balanceReads->mediumChanged)
            previous->mediumChanged=true;
        // The outer sweep owns its preferred format. Nested probes must
        // leave it selected until the sweep finishes, including retries.
        if (restoreMode && drive.IsOpen() && drive.m_openSession==session &&
            drive.m_c2Functional && drive.m_balanceReads && !drive.m_balanceReads->mediumChanged) {
            drive.m_c2Mode=priorMode;
            drive.m_c1BlockErrorsAvailable=priorC1;
        }
        drive.m_balanceReads=previous;
    }
    ScopedBalanceReads(const ScopedBalanceReads&)=delete;
    ScopedBalanceReads& operator=(const ScopedBalanceReads&)=delete;
};

// The GUI may open or replace the drive during a prescan. Only defer a
// maximum-speed reset actually requested for the current handle. The scope
// also covers cancellation at the mode prompt and failed TOC refreshes.
class ScopedBalanceRefresh {
    ScsiDrive& drive;
    const bool active;
public:
    ScopedBalanceRefresh(ScsiDrive& d, int operation)
        : drive(d), active(operation == 24 && !d.m_balanceRefresh) { // Dispatcher ID for button 26.
        if (active) drive.m_balanceRefresh = true;
    }
    ~ScopedBalanceRefresh() {
        if (!active) return;
        drive.m_balanceRefresh = false;
        const bool restore = drive.m_balanceRestoreMax;
        drive.m_balanceRestoreMax = false;
        if (restore && drive.IsOpen()) drive.SetSpeed(0);
    }
    ScopedBalanceRefresh(const ScopedBalanceRefresh&) = delete;
    ScopedBalanceRefresh& operator=(const ScopedBalanceRefresh&) = delete;
};

// TOC, pregap and hidden-track discovery use SetSpeed, which mirrors the
// read request to the writer. Keep this policy across drive selection and
// reopen. These workflows use separate requests that preserve the write setting.
class ScopedMeasurementPrescan {
    ScsiDrive& drive;
    const bool previous;
public:
    ScopedMeasurementPrescan(ScsiDrive& d, int operation)
        : drive(d), previous(d.m_holdPrescanSpeed) {
        if (IsLiteOnMeasurement(operation) || operation == 34) drive.m_holdPrescanSpeed=true;
    }
    ~ScopedMeasurementPrescan() { drive.m_holdPrescanSpeed=previous; }
    ScopedMeasurementPrescan(const ScopedMeasurementPrescan&)=delete;
    ScopedMeasurementPrescan& operator=(const ScopedMeasurementPrescan&)=delete;
};

// Restores the exact read-speed setting that was active on entry. SetSpeed()
// accepts an x multiplier while GetCurrentSpeed() returns KB/s.
class ScopedDriveSpeed {
public:
    explicit ScopedDriveSpeed(ScsiDrive& drive)
        : m_drive(drive), m_savedSpeed(drive.GetCurrentSpeed()) {}
    ScopedDriveSpeed(ScsiDrive& drive, int multiplier)
        : ScopedDriveSpeed(drive) { m_drive.SetSpeed(multiplier); }
    void Dismiss() { m_restore=false; }
    ~ScopedDriveSpeed() {
        if (!m_restore) return;
        m_drive.SetSpeed(m_savedSpeed == CD_SPEED_MAX
            ? 0
            : (std::max)(1, static_cast<int>(m_savedSpeed / CD_SPEED_1X)));
    }
    ScopedDriveSpeed(const ScopedDriveSpeed&) = delete;
    ScopedDriveSpeed& operator=(const ScopedDriveSpeed&) = delete;
private:
    ScsiDrive& m_drive;
    WORD m_savedSpeed;
    bool m_restore=true;
};

// ── RAII: lock the drive tray for the duration of a scope ───────────────────
// Locks the tray on construction (PREVENT ALLOW MEDIUM REMOVAL) and unlocks it
// on destruction, so a long rip or scan can't be interrupted by an accidental
// eject-button press or an OS eject. Reference-counted in ScsiDrive, so nested
// guards compose correctly. Harmless no-op on drives that reject the command.
class DriveDoorLockGuard {
public:
    // Construction always acquires (increments the ref-count) and destruction
    // always releases (decrements it), so the count stays balanced even when the
    // physical lock CDB is rejected by the drive — otherwise a rejected first
    // lock would leak the count and silently disable locking for the session.
    explicit DriveDoorLockGuard(ScsiDrive& drive) : m_drive(drive),
        m_locked(m_drive.PreventMediumRemoval(true)) {}
    bool Locked() const { return m_locked; }
    ~DriveDoorLockGuard() {
        m_drive.PreventMediumRemoval(false);
    }
    DriveDoorLockGuard(const DriveDoorLockGuard&) = delete;
    DriveDoorLockGuard& operator=(const DriveDoorLockGuard&) = delete;
private:
    ScsiDrive& m_drive;
    bool m_locked;
};

// ── RAII: temporarily override the drive's Read Error Recovery retry count ───
// EXPERIMENTAL. Snapshots mode page 0x01, sets the Read Retry Count (byte 3) to
// `desiredRetry`, and restores the original page on destruction. A low retry
// count makes the drive surface read errors/C2 to the host quickly instead of
// grinding through internal re-reads, so the host's multi-pass/consensus engine
// does the recovery. Drive-dependent: firmware may clamp or ignore the value, so
// the guard reads the page back and records whether the change was honored. Pass
// active=false (or desiredRetry<0) to no-op the whole thing.
class ReadErrorRecoveryGuard {
public:
    ReadErrorRecoveryGuard(ScsiDrive& drive, int desiredRetry, bool active);
    ~ReadErrorRecoveryGuard();
    ReadErrorRecoveryGuard(const ReadErrorRecoveryGuard&) = delete;
    ReadErrorRecoveryGuard& operator=(const ReadErrorRecoveryGuard&) = delete;

    bool applied() const { return m_applied; }         // MODE SELECT was accepted
    bool honored() const { return m_honored; }         // read-back matched desired
    int  originalRetry() const { return m_origRetry; } // -1 if the page couldn't be read
    int  effectiveRetry() const { return m_effRetry; } // read-back value (-1 if unknown)
private:
    ScsiDrive& m_drive;
    bool m_applied = false;
    bool m_honored = false;
    int  m_origRetry = -1;
    int  m_effRetry = -1;
    int  m_savedBytes = 0;
    BYTE m_savedPage[32] = {};
};
