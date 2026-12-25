// ============================================================================
// ScsiDrive.Read.cpp - SCSI sector reading and C2 handling
// ============================================================================
#include "ScsiDrive.h"
#include "DriveCapabilityParsing.h"
#include "ScsiFieldPointer.h"
#include <algorithm>
#include <climits>
#include <cstring>
#include <cstdio>
#include <vector>

namespace {
bool ReadExact(ScsiDrive& drive, BYTE* cdb, BYTE length, void* data, DWORD wanted,
    BYTE* sense = nullptr, BYTE* asc = nullptr, BYTE* ascq = nullptr, DWORD timeout = 60,
    bool* shortTransfer = nullptr) {
    DWORD actual = 0;
    const bool ok=data && wanted && drive.SendSCSIWithSense(cdb, length, data, wanted,
        sense, asc, ascq, true, timeout, &actual);
    if (shortTransfer) *shortTransfer=ok && actual!=wanted;
    return ok && actual==wanted;
}

// A transfer can span several sectors, each with its own subchannel tail.
// Only the PCM in each slot is evidence that the audio command worked.
bool IsAllZeroAudio(const BYTE* buffer, DWORD bufferSize, DWORD count = 1) {
	if (!buffer || !count || bufferSize % count) return false;
	const DWORD stride = bufferSize / count;
	if (stride < AUDIO_SECTOR_SIZE) return false;
	for (DWORD i = 0; i < count; ++i) {
		const BYTE* pcm = buffer + i * stride;
		if (std::any_of(pcm, pcm + AUDIO_SECTOR_SIZE, [](BYTE b) { return b != 0; }))
			return false;
	}
	return true;
}
}

// ── ParseRawSubchannel ──────────────────────────────────────────────────
// De-interleaves the 96-byte raw P–W subchannel block into the 12-byte
// Q channel, validates CRC-16-CCITT, and extracts BCD-encoded track
// number and index from ADR=1 (position) frames.

bool ScsiDrive::ParseRawSubchannel(const BYTE* sub, int& qTrack, int& qIndex) {
    if (!sub) return false;
	BYTE qchannel[12] = {};
	for (int i = 0; i < 96; i++) {
		int byteIdx = i / 8;
		int bitIdx = 7 - (i % 8);
		if (sub[i] & 0x40) {
			qchannel[byteIdx] |= (1 << bitIdx);
		}
	}

	// Validate CRC-16 (bytes 0-9 checked against bytes 10-11)
	uint16_t calcCrc = SubchannelCRC16(qchannel, 10);
	uint16_t storedCrc = (static_cast<uint16_t>(qchannel[10]) << 8) | qchannel[11];
	if (calcCrc != storedCrc &&
		static_cast<uint16_t>(calcCrc ^ 0xFFFF) != storedCrc) {
		return false;  // CRC mismatch — data is unreliable
	}

	// Only ADR=1 frames carry track/index position data
	BYTE adr = qchannel[0] & 0x0F;
	if (adr != 1) {
		return false;  // Not a position frame (MCN or ISRC)
	}

	// Check both BCD digits before converting raw Q positions.
	for (int i = 1; i <= 2; ++i)
		if ((qchannel[i] >> 4) > 9 || (qchannel[i] & 15) > 9) return false;
	if (qchannel[1] == 0) return false;
	qTrack = BcdToBin(qchannel[1]);
	qIndex = BcdToBin(qchannel[2]);
	return true;
}

// ── ReadCdAudio ───────────────────────────────────────────────────────────
// Issues SCSI READ CD (0xBE) for `count` CD-DA sectors at `lba`, requesting the
// caller's subchannel-selection byte (CDB[10]).  The expected sector type
// (CDB[1]) and main-channel byte (CDB[9]) start at the cached CD-DA form
// (0x04 / 0xF8).  On a hard rejection — while the accepted form is still
// unknown — a fallback ladder probes the alternates and caches whatever works
// for the rest of the session:
//   • CDB[9]: 0xF8 (sync+headers+user+EDC/ECC) → 0x10 (user-data-only). Strict
//     firmware (e.g. Hitachi-LG HL-DT-ST) rejects 0xF8 for a CD-DA-typed read.
//   • CDB[1]: 0x04 (CD-DA) → 0x00 (any). Modern Pioneer BD burners (e.g.
//     BDR-S13U) reject a CD-DA-typed READ CD and only accept expected-type 0.
// For an audio track the returned 2352 bytes are identical across these forms.

bool ScsiDrive::ReadCdAudio(DWORD lba, DWORD count, BYTE subSelect,
    BYTE* buffer, DWORD bufferSize, C2ReadTrace* trace) {
    if (trace) *trace = {};
	BYTE cdb[12] = {};
	cdb[0] = SCSI_READ_CD;
	cdb[1] = m_cddaSectorType;
	cdb[2] = (lba >> 24) & 0xFF;
	cdb[3] = (lba >> 16) & 0xFF;
	cdb[4] = (lba >> 8) & 0xFF;
	cdb[5] = lba & 0xFF;
	cdb[6] = (count >> 16) & 0xFF;
	cdb[7] = (count >> 8) & 0xFF;
	cdb[8] = count & 0xFF;
	cdb[9] = m_cddaMainChannelFlags;
	cdb[10] = subSelect;

	// SendSCSIWithSense is equivalent to SendSCSI on the success path (GOOD or
	// sense key <= 0x01 both return true); it additionally surfaces the sense
	// bytes so a hard rejection can be reported and steered, not just guessed.
	BYTE sk = 0, asc = 0, ascq = 0;
    auto readAudio = [&](BYTE* data) {
        if (BalanceReadStopped()) return false;
        // Failed commands can leave bytes behind. Do not mistake stale data
        // for valid PCM when probing a form that may leave the buffer untouched.
        if (data && cdb[9] == 0xF8 && !m_cddaReadFormProbed) std::memset(data, 0, bufferSize);
        bool shortTransfer=false;
        const bool ok = ReadExact(*this, cdb, 12, data, bufferSize, &sk, &asc, &ascq, 60, &shortTransfer);
        if (!ok && m_balanceReads) {
            using Phase=BalanceProbeEvidence::Phase;
            const auto phase=m_liteonScanActive ? Phase::LiteOn : m_balanceReads->audioPhase;
            m_balanceReads->Failure(phase,lba,sk,asc,ascq,shortTransfer);
        }
        if (trace) {
            C2ReadTrace::Command command{cdb[9], ok, sk, asc, ascq};
            command.shortTransfer = shortTransfer;
            trace->Record(command);
        }
        return ok;
    };
	// Some drives accept 0xF8 but return an untouched buffer. Apply the
	// same check whether this was the original form or a fallback. If both
	// forms are silent, leave discovery open for the next non-silent read.
	auto acceptAudio = [&] {
		m_cddaFormDiscovered = true;
		m_cddaSectorType = cdb[1];
		m_cddaMainChannelFlags = cdb[9];
		if (m_cddaReadFormProbed || cdb[9] != 0xF8 ||
			!IsAllZeroAudio(buffer, bufferSize, count)) {
			m_cddaReadFormProbed = true;
			return true;
		}
		cdb[9] = 0x10;
		std::vector<BYTE> alt(bufferSize, 0);
		if (readAudio(alt.data())) {
			std::memcpy(buffer, alt.data(), bufferSize);
			if (!IsAllZeroAudio(buffer, bufferSize, count)) {
				m_cddaMainChannelFlags = 0x10;
				m_cddaReadFormProbed = true;
				OutputDebugStringA("ReadCdAudio: verified audio using 0x10 after a silent 0xF8 read.\n");
			}
		}
		// Keep the successful primary for existing callers. The diagnostic
		// trace distinguishes a failed verification from confirmed silence.
		return true;
	};
	if (readAudio(buffer)) return acceptAudio();

	// Hard failure (CHECK CONDITION with sense key >= 0x02). Record the reason
	// so the workflow can report it instead of guessing.
	m_lastReadSenseKey = sk; m_lastReadASC = asc; m_lastReadASCQ = ascq;

	// Walk a fallback ladder while the accepted CD-DA read form is still
	// unknown. Two CDB dimensions vary:
	//   • CDB[9] main-channel selection: 0xF8 (sync+headers+user+EDC/ECC) vs.
	//     0x10 (user-data-only, the canonical CD-DA form). HL-DT-ST firmware
	//     rejects 0xF8 for a CD-DA-typed read.
	//   • CDB[1] expected sector type: 0x04 (CD-DA) vs. 0x00 (any). Modern
	//     Pioneer BD burners (e.g. BDR-S13U) return CHECK CONDITION for a
	//     CD-DA-typed READ CD and only accept expected-sector-type 0.
	// Once a form is locked in (m_cddaReadFormProbed) a later failure is a
	// genuine medium error, so the ladder only runs until then. Cache the
	// first combination that works for the rest of the session.
	if (!m_cddaReadFormProbed) {
		struct ReadForm { BYTE sectorType; BYTE mainChannel; };
		const ReadForm ladder[] = {
			{ 0x04, 0x10 },   // HL-DT-ST: CD-DA type, user-data-only
			{ 0x00, 0xF8 },   // Pioneer: any type, full selection
			{ 0x00, 0x10 },   // Pioneer: any type, user-data-only
		};
		for (const ReadForm& f : ladder) {
			if (f.sectorType == m_cddaSectorType && f.mainChannel == m_cddaMainChannelFlags) {
				continue;  // identical to the primary attempt already made
			}
			cdb[1] = f.sectorType;
			cdb[9] = f.mainChannel;
			if (readAudio(buffer)) return acceptAudio();
			m_lastReadSenseKey = sk; m_lastReadASC = asc; m_lastReadASCQ = ascq;
		}
	}
	return false;
}

// ── EnsureCddaReadForm ────────────────────────────────────────────────────
// Lazily discovers the READ CD form (expected sector type CDB[1] + main-channel
// selection CDB[9]) the drive accepts for CD-DA, via a throwaway 1-sector read
// at `lba`, and caches it in m_cddaSectorType / m_cddaMainChannelFlags. This
// lets the subchannel, pregap, and C2 read paths use the same form ReadCdAudio
// would (e.g. expected sector type 0x00 on Pioneer BD burners that reject the
// CD-DA-typed 0x04 form) instead of hard-coding 0x04/0xF8.
//
// Gated by m_cddaFormDiscovered (set on the first GOOD read here OR in
// ReadCdAudio), so it runs at most until one form succeeds — a no-op after.
// Unlike ReadCdAudio it does not resolve the HL-DT-ST GOOD-but-zero ambiguity;
// any GOOD status means the CDB form is accepted, which is all these callers
// need. Failure leaves the defaults unchanged for the next caller to retry.
void ScsiDrive::EnsureCddaReadForm(DWORD lba) {
	if (m_cddaFormDiscovered) return;

	struct ReadForm { BYTE sectorType; BYTE mainChannel; };
	const ReadForm forms[] = {
		{ m_cddaSectorType, m_cddaMainChannelFlags },  // current best guess first
		{ 0x04, 0xF8 }, { 0x04, 0x10 },                // CD-DA type (standard drives)
		{ 0x00, 0xF8 }, { 0x00, 0x10 },                // any type (Pioneer BD burners)
	};

	BYTE tmp[AUDIO_SECTOR_SIZE];
	BYTE sk = 0, asc = 0, ascq = 0;
	for (const ReadForm& f : forms) {
        if (BalanceReadStopped()) return;
        if (m_balanceReads && &f!=forms && f.sectorType==forms[0].sectorType &&
            f.mainChannel==forms[0].mainChannel) continue;
		BYTE cdb[12] = {};
		cdb[0] = SCSI_READ_CD;
		cdb[1] = f.sectorType;
		cdb[2] = (lba >> 24) & 0xFF;
		cdb[3] = (lba >> 16) & 0xFF;
		cdb[4] = (lba >> 8) & 0xFF;
		cdb[5] = lba & 0xFF;
		cdb[8] = 1;
		cdb[9] = f.mainChannel;
		cdb[10] = 0x00;  // main channel only — no subchannel needed to probe form
        bool shortTransfer=false;
		if (ReadExact(*this, cdb, 12, tmp, AUDIO_SECTOR_SIZE, &sk, &asc, &ascq, 60, &shortTransfer)) {
            if (m_balanceReads && sk==1)
                m_balanceReads->recoveries.push_back({BalanceProbeEvidence::Phase::AudioForm,lba,asc,ascq});
			m_cddaSectorType = f.sectorType;
			m_cddaMainChannelFlags = f.mainChannel;
			m_cddaFormDiscovered = true;
			return;
		}
        if (m_balanceReads)
            m_balanceReads->Failure(BalanceProbeEvidence::Phase::AudioForm,lba,sk,asc,ascq,shortTransfer);
		m_lastReadSenseKey = sk; m_lastReadASC = asc; m_lastReadASCQ = ascq;
	}
}

// A focused reread must preserve P and R-W from the same slot as the Q vote.
bool ScsiDrive::ReadRawPWAt(DWORD first, DWORD count, DWORD at, BYTE* subchannel) {
	if (!subchannel || !count || count > 7 || first > MAXDWORD - (count - 1) ||
		at < first || at - first >= count) return false;
	const DWORD bytes = count * RAW_SECTOR_SIZE;
	std::vector<BYTE> buffer(bytes);
	if (!ReadCdAudio(first, count, 0x01, buffer.data(), bytes)) return false;
	const auto* slot = buffer.data() + (at - first) * RAW_SECTOR_SIZE;
	std::copy_n(slot + AUDIO_SECTOR_SIZE, SUBCHANNEL_SIZE, subchannel);
	return true;
}

// ── ReadSector ──────────────────────────────────────────────────────────
// Reads one CD-DA sector plus its raw P–W subchannel (CDB[10] = 0x01) and
// copies 2352 bytes of audio and 96 bytes of subchannel into the caller's
// buffers.

bool ScsiDrive::ReadSector(DWORD lba, BYTE* audio, BYTE* subchannel) {
    return ReadSectorTraced(lba, audio, subchannel, nullptr);
}

bool ScsiDrive::ReadSectorTraced(DWORD lba, BYTE* audio, BYTE* subchannel, C2ReadTrace* trace) {
    if (!audio || !subchannel) return false;
	std::vector<BYTE> buffer(RAW_SECTOR_SIZE);

	if (!ReadCdAudio(lba, 1, 0x01, buffer.data(), RAW_SECTOR_SIZE, trace)) return false;

	memcpy(audio, buffer.data(), AUDIO_SECTOR_SIZE);
	memcpy(subchannel, buffer.data() + AUDIO_SECTOR_SIZE, SUBCHANNEL_SIZE);
	return true;
}

// ── ReadSectorWithC2 ────────────────────────────────────────────────────
// Thin wrapper that delegates to ReadSectorWithC2Ex so the current
// m_c2Mode (ErrorPointers vs. ErrorFlags vs. Plextor D8) is respected
// everywhere, fixing several scan functions that previously hard-coded
// the C2 layout.

// Keep the original bitmap here. Scans which resolve contradictory MMC
// summaries use QuickC2::ReadSweepSector.
bool ScsiDrive::ReadSectorWithC2(DWORD lba, BYTE* audio, BYTE* subchannel, int& c2Errors) {
	C2ReadOptions opts;
	return ReadSectorWithC2Ex(lba, audio, subchannel, c2Errors, nullptr, opts);
}

bool ScsiDrive::ReadSectorWithC2Ex(DWORD lba, BYTE* audio, BYTE* subchannel,
	int& c2Errors, BYTE* c2Raw, const C2ReadOptions& options,
	BYTE* outSenseKey, BYTE* outASC, BYTE* outASCQ,
	int* outC1BlockErrors, int* outC2BlockErrors) {

	c2Errors = 0;
    if (options.trace) *options.trace = {};
    if (!audio) return false;
	if (c2Raw) memset(c2Raw, 0, C2_ERROR_SIZE);
	if (outC1BlockErrors) *outC1BlockErrors = 0;
	if (outC2BlockErrors) *outC2BlockErrors = 0;

	if (m_c2Mode == C2Mode::NotSupported || !m_c2Functional) {
		if (outSenseKey) *outSenseKey = 0;
		if (outASC) *outASC = 0;
		if (outASCQ) *outASCQ = 0;
		return false;
	}

	// Adopt the drive's accepted CD-DA READ CD form (sector type + main
	// channel) before issuing the C2 read, so C2-based scans work on drives
	// that reject the CD-DA-typed 0x04 form (e.g. Pioneer BD burners).
	// Skipped for Plextor D8 mode, which uses a different opcode entirely.
	if (m_c2Mode != C2Mode::PlextorD8) {
		EnsureCddaReadForm(lba);
	}

	if (options.multiPass && options.passCount > 1) {
		return ReadSectorWithC2ExMultiPass(lba, audio, subchannel, c2Errors, c2Raw, options,
			outSenseKey, outASC, outASCQ);
	}

	if (m_c2Mode == C2Mode::PlextorD8) {
        int blocks = 0;
        BYTE key=0, a=0, aq=0;
        bool shortTransfer=false;
        const bool ok=PlextorReadC2(lba, audio, c2Errors, c2Raw, options.countBytes,
            &key, &a, &aq, outC1BlockErrors, &blocks, &shortTransfer);
        if (outSenseKey) *outSenseKey=key;
        if (outASC) *outASC=a;
        if (outASCQ) *outASCQ=aq;
        if (options.trace) {
            C2ReadTrace::Command cmd{0x02, ok, key, a, aq, c2Errors, ok ? blocks : -1};
            cmd.shortTransfer=shortTransfer;
            options.trace->Record(cmd);
        }
        if (!ok) return false;
        if (outC2BlockErrors) *outC2BlockErrors = blocks;
        if (subchannel) {
            BYTE ignoredAudio[AUDIO_SECTOR_SIZE]{};
            if (!ReadSector(lba, ignoredAudio, subchannel)) return false;
        }
        return true;
	}

	BYTE cdb[12] = {};
	int c2Bytes = 0, bufferSize = 0;
	std::vector<BYTE> buffer;
	RawSectorLayout layout = RawSectorLayout::Unknown;

	cdb[0] = SCSI_READ_CD;
	cdb[1] = m_cddaSectorType;
	cdb[2] = (lba >> 24) & 0xFF;
	cdb[3] = (lba >> 16) & 0xFF;
	cdb[4] = (lba >> 8) & 0xFF;
	cdb[5] = lba & 0xFF;
	cdb[8] = 1;

	bool useErrorBlock = false;
	BYTE senseKey = 0, asc = 0, ascq = 0;

    // A sweep may receive two successful main-channel forms on silent audio.
    // Keep the bit positions from both until the final PCM has been selected.
    const bool review = options.recheckMmc && options.trace && !options.countBytes &&
        !subchannel && m_c2Mode == C2Mode::ErrorPointers;
    bool mismatch = false, replacedAudio = false;
    bool rejectedFormat = true;
    std::array<BYTE,C2_POINTER_BYTES> disputed{}, supported{};
    auto readC2 = [&](BYTE* data, BYTE* key, BYTE* a, BYTE* aq) {
        if (BalanceReadStopped()) return false;
        bool shortTransfer=false;
        bool ok = ReadExact(*this, cdb, 12, data, bufferSize, key, a, aq, 60, &shortTransfer);
        if (ok && subchannel && LayoutFor(c2Bytes) == RawSectorLayout::Unknown) {
            // Resolve this packet only. Persistent layouts require independent
            // corroboration during characterization, separately for each form.
            const BYTE* tail = data + AUDIO_SECTOR_SIZE;
            bool before = RawQValid(tail, lba), after = RawQValid(tail + c2Bytes, lba);
            if (!before && !after && !MonitoredReadStopped()) {
                // A boundary, ISRC or catalog frame may lack a matching
                // position. Compare all 96 bytes to a P-W-only reference
                // at this LBA, requiring identical PCM and a unique match.
                BYTE refCdb[12];
                memcpy(refCdb, cdb, sizeof(cdb));
                refCdb[9] &= ~6;
                BYTE reference[RAW_SECTOR_SIZE]{};
                BYTE sk=0, ascRef=0, ascqRef=0;
                if (ReadExact(*this, refCdb, 12, reference, sizeof(reference),
                        &sk, &ascRef, &ascqRef, 60, &shortTransfer) &&
                    !memcmp(data, reference, AUDIO_SECTOR_SIZE)) {
                    const BYTE* pw = reference + AUDIO_SECTOR_SIZE;
                    before = !memcmp(pw, tail, SUBCHANNEL_SIZE);
                    after = !memcmp(pw, tail + c2Bytes, SUBCHANNEL_SIZE);
                }
                if (sk) { *key=sk; *a=ascRef; *aq=ascqRef; }
            }
            const auto order = before ? RawSectorLayout::DataSubC2 : RawSectorLayout::DataC2Sub;
            ok = before != after && (layout == RawSectorLayout::Unknown || layout == order);
            if (ok) layout = order;
            else rejectedFormat = false; // The combined opcode itself succeeded.
        }
        if (!ok && (shortTransfer || *key != 5 || (*a != 0x20 && *a != 0x24) || *aq))
            rejectedFormat = false;
        if (!ok && m_balanceReads)
            m_balanceReads->Failure(BalanceProbeEvidence::Phase::Sweep,lba,*key,*a,*aq,shortTransfer);
        // Decode each successful response before a second form can replace it.
        if (options.trace) {
            C2ReadTrace::Command cmd{cdb[9], ok, *key, *a, *aq};
            cmd.shortTransfer=shortTransfer;
            if (ok) {
                const BYTE* counters = data + AUDIO_SECTOR_SIZE;
                if (subchannel && layout == RawSectorLayout::DataSubC2)
                    counters += SUBCHANNEL_SIZE;
                const BYTE* bitmap = BalanceMmcBitmap(counters, !cmd.ErrorBlock(), cmd.mmc);
                cmd.pointers = CountC2Pointers(bitmap, options.countBytes);
                if (review && !cmd.ErrorBlock()) {
                    mismatch |= cmd.mmc.Mismatch();
                    auto& seen = cmd.mmc.Mismatch() ? disputed : supported;
                    for (int i=0; i<C2_POINTER_BYTES; ++i) seen[i] |= bitmap[i];
                }
            }
            options.trace->Record(cmd);
        }
        return ok;
    };

	// Negotiate the combined command independently. Standalone support
	// proves neither P-W ordering nor support for C2 and P-W together.
	auto tryFormat = [&](bool compact) {
		useErrorBlock = compact;
		c2Bytes = compact ? C2_POINTER_BYTES : C2_ERROR_SIZE;
		layout = LayoutFor(c2Bytes);
		bufferSize = AUDIO_SECTOR_SIZE + c2Bytes + (subchannel ? SUBCHANNEL_SIZE : 0);
		buffer.assign(bufferSize, 0);
		const BYTE bits = compact ? 0x02 : 0x04;
		cdb[9] = m_cddaMainChannelFlags | bits;
		cdb[10] = subchannel ? 0x01 : 0x00;
		rejectedFormat = true;
		bool ok = readC2(buffer.data(), &senseKey, &asc, &ascq);
		if (m_cddaReadFormProbed || m_cddaMainChannelFlags != 0xF8 || MonitoredReadStopped())
			return ok;
		if (ok && !IsAllZeroAudio(buffer.data(), bufferSize)) {
			m_cddaReadFormProbed = true;
			return true;
		}
		if (subchannel && !ok && !rejectedFormat) return false;

		cdb[9] = 0x10 | bits;
		std::vector<BYTE> alt(bufferSize, 0);
		BYTE key = 0, a = 0, aq = 0;
		if (!readC2(alt.data(), &key, &a, &aq)) {
			if (ok) return true; // retain the original silent response
			senseKey = key; asc = a; ascq = aq;
			return false;
		}
		if (ok && options.trace) {
			const int offset = AUDIO_SECTOR_SIZE +
				(subchannel && layout == RawSectorLayout::DataSubC2 ? SUBCHANNEL_SIZE : 0) +
				(compact ? 0 : 2);
			if (memcmp(buffer.data() + offset, alt.data() + offset, C2_POINTER_BYTES))
				options.trace->conflictingCounters = true;
			// A compact check against only the replacement cannot verify
			// the PCM that accompanied the first disputed bitmap.
			replacedAudio = review && memcmp(buffer.data(), alt.data(), AUDIO_SECTOR_SIZE) != 0;
		}
		buffer.swap(alt);
		senseKey = key; asc = a; ascq = aq;
		if (!ok || !IsAllZeroAudio(buffer.data(), bufferSize)) {
			m_cddaMainChannelFlags = 0x10;
			m_cddaReadFormProbed = true;
		}
		return true;
	};

	bool compactFirst = m_c2Mode == C2Mode::ErrorBlock;
	if (subchannel && m_compactLayout == RawSectorLayout::Unknown &&
		m_rawSectorLayout != RawSectorLayout::Unknown)
		compactFirst = false;
	bool received = tryFormat(compactFirst);
	// At most two forms per format. Only unsupported commands/fields
	// justify switching combined formats. Keep all failures in the trace.
	if (!received && !MonitoredReadStopped() && (subchannel ? rejectedFormat : !compactFirst))
		received = tryFormat(!compactFirst);
	if (!received) {
		if (outSenseKey) *outSenseKey = senseKey;
		if (outASC) *outASC = asc;
		if (outASCQ) *outASCQ = ascq;
		return false;
	}

	memcpy(audio, buffer.data(), AUDIO_SECTOR_SIZE);

	const BYTE* c2Data = buffer.data() + AUDIO_SECTOR_SIZE;
	const BYTE* subData = buffer.data() + AUDIO_SECTOR_SIZE + c2Bytes;
	if (subchannel && layout == RawSectorLayout::DataSubC2) {
		subData = buffer.data() + AUDIO_SECTOR_SIZE;
		c2Data = subData + SUBCHANNEL_SIZE;
	}

    // Trace collection must never change which audio bytes appear damaged.
    // Both MMC forms end in a 294-byte bitmap. Vendor D8 returned above.
    MmcC2Summary summary;
    const BYTE* bitmap = BalanceMmcBitmap(c2Data, !useErrorBlock, summary);
    c2Errors = CountC2Pointers(bitmap, options.countBytes);
    if (c2Raw) memcpy(c2Raw, bitmap, C2_POINTER_BYTES);

    if (mismatch && !MonitoredReadStopped()) {
        // One same-LBA READ CD, using the successful main-channel form.
        // The 294-byte bitmap has no summary or pad. A short reply or a
        // different PCM buffer cannot resolve the original observation.
        auto& trace = *options.trace;
        cdb[9] = BYTE((trace.commands[trace.lastSuccess].flags & ~6) | 2);
        c2Bytes = C2_POINTER_BYTES;
        bufferSize = AUDIO_SECTOR_SIZE + C2_POINTER_BYTES;
        std::array<BYTE,AUDIO_SECTOR_SIZE+C2_POINTER_BYTES> check{};
        BYTE key=0, a=0, aq=0;
        const bool ok = readC2(check.data(),&key,&a,&aq);
        const bool same = ok && !replacedAudio && !memcmp(audio,check.data(),AUDIO_SECTOR_SIZE);
        trace.recheck = replacedAudio ? C2ReadTrace::Recheck::DifferentAudio :
            !ok ? C2ReadTrace::Recheck::Unavailable :
            same ? C2ReadTrace::Recheck::SameAudio : C2ReadTrace::Recheck::DifferentAudio;
        for (int i=0; i<C2_POINTER_BYTES; ++i) {
            if (ok) (same ? supported : disputed)[i] |= check[AUDIO_SECTOR_SIZE+i];
            disputed[i] &= BYTE(~supported[i]);
        }
        trace.counted = CountC2Pointers(supported.data());
        trace.unconfirmed = CountC2Pointers(disputed.data());
    }

	if (outSenseKey) *outSenseKey = senseKey;
	if (outASC) *outASC = asc;
	if (outASCQ) *outASCQ = ascq;

	if (subchannel) {
		memcpy(subchannel, subData, SUBCHANNEL_SIZE);
	}

	return true;
}

// FIX B: Cache defeat between multi-pass reads
bool ScsiDrive::ReadSectorWithC2ExMultiPass(DWORD lba, BYTE* audio, BYTE* subchannel,
	int& c2Errors, BYTE* c2Raw, const C2ReadOptions& options,
	BYTE* outSenseKey, BYTE* outASC, BYTE* outASCQ) {

    if (!audio || options.passCount <= 0) return false;
    BYTE passSub[SUBCHANNEL_SIZE]{}, bestSub[SUBCHANNEL_SIZE]{};
    std::vector<BYTE> bestAudio(AUDIO_SECTOR_SIZE);
	std::vector<BYTE> aggregatedC2(C2_ERROR_SIZE, 0);
	int minPassErrors = INT_MAX;
	BYTE worstSenseKey = 0x00;
	BYTE worstASC = 0x00;
	BYTE worstASCQ = 0x00;

	for (int pass = 0; pass < options.passCount; pass++) {
		// Cache defeat: seek to a distant sector between passes
		if (options.defeatCache && pass > 0) {
			BYTE dummy[AUDIO_SECTOR_SIZE];
			DWORD cacheBustLBA = (lba > 10000) ? lba - 10000 : lba + 10000;
			ReadSectorAudioOnly(cacheBustLBA, dummy);
		}

		BYTE passAudio[AUDIO_SECTOR_SIZE];
		BYTE passC2[C2_ERROR_SIZE];
		int passErrors = 0;
		BYTE passSenseKey = 0, passASC = 0, passASCQ = 0;

		C2ReadOptions singleOpts;
		singleOpts.multiPass = false;
		singleOpts.passCount = 1;
		singleOpts.defeatCache = false;
		singleOpts.countBytes = options.countBytes;

		if (!ReadSectorWithC2Ex(lba, passAudio, subchannel ? passSub : nullptr, passErrors, passC2, singleOpts,
			&passSenseKey, &passASC, &passASCQ)) {
			if (outSenseKey) *outSenseKey = passSenseKey;
			if (outASC) *outASC = passASC;
			if (outASCQ) *outASCQ = passASCQ;
			return false;
		}

		// Keep the worst sense key across passes (0x03 > 0x01 > 0x00)
		if (passSenseKey > worstSenseKey) {
			worstSenseKey = passSenseKey;
			worstASC = passASC;
			worstASCQ = passASCQ;
		}

		// Only merge the actual C2 pointer bytes, not the block error stats
		for (int i = 0; i < C2_POINTER_BYTES; i++) {
			if (!options.countBytes) {
                aggregatedC2[i] |= passC2[i];
            } else if (passC2[i] != 0 && passC2[i] != 0xFF && aggregatedC2[i] == 0) {
                // In byte-count mode retain one actual error observation at each position.
                aggregatedC2[i] = passC2[i];
            }
		}

		if (passErrors < minPassErrors) {
			if (subchannel) memcpy(bestSub, passSub, SUBCHANNEL_SIZE);
			memcpy(bestAudio.data(), passAudio, AUDIO_SECTOR_SIZE);
			minPassErrors = passErrors;
		}
	}

	// Recount over 294 pointer bytes only — excludes block error stats.
	// In countBytes (PlexTools-style) mode, 0xFF means "no error sample
	// pointer" — only non-0xFF, non-zero bytes indicate actual errors.
	c2Errors = 0;
	for (int i = 0; i < C2_POINTER_BYTES; i++) {
		if (options.countBytes) {
			if (aggregatedC2[i] != 0 && aggregatedC2[i] != 0xFF) c2Errors++;
		}
		else {
			BYTE b = aggregatedC2[i];
			while (b) { c2Errors += b & 1; b >>= 1; }
		}
	}

	if (outSenseKey) *outSenseKey = worstSenseKey;
	if (outASC) *outASC = worstASC;
	if (outASCQ) *outASCQ = worstASCQ;

	if (subchannel) memcpy(subchannel, bestSub, SUBCHANNEL_SIZE);
	memcpy(audio, bestAudio.data(), AUDIO_SECTOR_SIZE);
	if (c2Raw) memcpy(c2Raw, aggregatedC2.data(), C2_POINTER_BYTES);

	return true;
}

bool ScsiDrive::PlextorReadC2(DWORD lba, BYTE* audio, int& c2Errors, BYTE* c2Raw, bool countBytes,
	BYTE* outSenseKey, BYTE* outASC, BYTE* outASCQ,
	int* outC1BlockErrors, int* outC2BlockErrors, bool* shortTransfer) {
	if (!audio) return false;
	BYTE cdb[12] = {};
	std::vector<BYTE> buffer(SECTOR_WITH_C2_SIZE);

	cdb[0] = 0xD8;
	cdb[2] = (lba >> 24) & 0xFF;
	cdb[3] = (lba >> 16) & 0xFF;
	cdb[4] = (lba >> 8) & 0xFF;
	cdb[5] = lba & 0xFF;
	cdb[8] = 1;
	cdb[9] = 0x02;

	BYTE senseKey = 0, asc = 0, ascq = 0;
    if (BalanceReadStopped()) return false;
	bool ok = ReadExact(*this, cdb, 12, buffer.data(), SECTOR_WITH_C2_SIZE,
		&senseKey, &asc, &ascq, 60, shortTransfer);
    if (!ok && m_balanceReads)
        m_balanceReads->Failure(BalanceProbeEvidence::Phase::Sweep,lba,senseKey,asc,ascq,
            shortTransfer && *shortTransfer);

	if (outSenseKey) *outSenseKey = senseKey;
	if (outASC) *outASC = asc;
	if (outASCQ) *outASCQ = ascq;

	// Accept No Sense (0x00) and Recovered Error (0x01) — many Plextor
	// drives return CHECK CONDITION with sense key 0x00 on vendor D8 reads.
	// The data buffer is valid in both cases.
	if (!ok) {
		return false;
	}

	memcpy(audio, buffer.data(), AUDIO_SECTOR_SIZE);

	// Count only 294 pointer bytes — Plextor D8 also returns block
	// error stats in the trailing bytes that must not inflate the count.
	// In countBytes (PlexTools-style) mode, 0xFF means "no error sample
	// pointer" and must be excluded — consistent with ReadSectorWithC2Ex
	// and ReadSectorWithC2ExMultiPass.
	const BYTE* c2Data = buffer.data() + AUDIO_SECTOR_SIZE;
    c2Errors = CountC2Pointers(c2Data, countBytes);

	if (c2Raw) {
		memcpy(c2Raw, c2Data, C2_POINTER_BYTES);
	}

	// Plextor D8 returns C1/C2 block error statistics in bytes 294-295
	// of the 296-byte C2 region.  These are hardware ECC decoder counts
	// per sector — the true BLER values that PlexTools reports.
	if (outC1BlockErrors) *outC1BlockErrors = static_cast<int>(c2Data[294]);
	if (outC2BlockErrors) *outC2BlockErrors = static_cast<int>(c2Data[295]);

	return true;
}

bool ScsiDrive::TestOverread(bool leadIn) {
	BYTE audio[AUDIO_SECTOR_SIZE];

	// General discovery learns the drive's CD-DA command form at LBA 0.
	// A monitored lead-in check must use the form learned on verified audio.
	// LBA 0 could be a data track or an unconfirmed pregap.
	const bool monitored = leadIn && m_balanceReads;
	if (!monitored) EnsureCddaReadForm(0);
	else if (!m_cddaFormDiscovered || BalanceReadStopped()) return false;

	BYTE cdb[12] = {};
	cdb[0] = SCSI_READ_CD;
	cdb[1] = m_cddaSectorType;
	cdb[8] = 1;
	cdb[9] = 0x10;

	if (leadIn) {
		// The sector immediately before LBA 0 is enough to prove lead-in
		// overread. Testing -150 instead wrongly rejects drives that expose the
		// boundary needed for offset correction but not two full lead-in seconds.
		DWORD negLBA = static_cast<DWORD>(-1);
		cdb[2] = (negLBA >> 24) & 0xFF;
		cdb[3] = (negLBA >> 16) & 0xFF;
		cdb[4] = (negLBA >> 8) & 0xFF;
		cdb[5] = negLBA & 0xFF;
	}
	else {
		// Read actual lead-out LBA from TOC (format 0, track 0xAA)
		// Request LBA format. With MSF=1 (the old 0x02 value in byte 1), bytes
		// 8..11 are 00/MM/SS/FF and cannot be parsed as a 32-bit LBA.
		BYTE tocCdb[10] = { 0x43, 0x00, 0, 0, 0, 0, 0xAA, 0, 12, 0 };
		BYTE tocBuf[12] = {};
		if (!ReadExact(*this, tocCdb, 10, tocBuf, sizeof(tocBuf)) ||
			DriveCapabilityParsing::ReadBE16(tocBuf) != 10 || tocBuf[6] != 0xAA)
			return false;
		DWORD leadOutLBA = DriveCapabilityParsing::ReadBE32(tocBuf + 8);
		if (!leadOutLBA || leadOutLBA > 450000) return false;
		// The TOC lead-out address is already the first sector beyond program
		// area; do not skip another sector before testing the boundary.
		cdb[2] = (leadOutLBA >> 24) & 0xFF;
		cdb[3] = (leadOutLBA >> 16) & 0xFF;
		cdb[4] = (leadOutLBA >> 8) & 0xFF;
		cdb[5] = leadOutLBA & 0xFF;
	}

	if (monitored) {
		if (BalanceReadStopped()) return false;
		BYTE key = 0, asc = 0, ascq = 0;
		return ReadExact(*this, cdb, 12, audio, AUDIO_SECTOR_SIZE, &key, &asc, &ascq);
	}
	return ReadExact(*this, cdb, 12, audio, AUDIO_SECTOR_SIZE);
}

bool ScsiDrive::ReadSectorAudioOnly(DWORD lba, BYTE* audio, C2ReadTrace* trace) {
    return ReadCdAudio(lba, 1, 0x00, audio, AUDIO_SECTOR_SIZE, trace);
}

bool ScsiDrive::ReadDataSector(DWORD lba, BYTE* data) {
	BYTE cdb[12] = {};
	cdb[0] = SCSI_READ_CD;
	cdb[1] = 0x00;
	cdb[2] = (lba >> 24) & 0xFF;
	cdb[3] = (lba >> 16) & 0xFF;
	cdb[4] = (lba >> 8) & 0xFF;
	cdb[5] = lba & 0xFF;
	cdb[8] = 1;
	cdb[9] = 0xF8;
	cdb[10] = 0x00;
	return ReadExact(*this, cdb, 12, data, AUDIO_SECTOR_SIZE);
}

bool ScsiDrive::ReadDataSectorWithSubchannel(DWORD lba, BYTE* data, BYTE* subchannel) {
    if (!data || !subchannel) return false;
	BYTE cdb[12] = {};
	std::vector<BYTE> buffer(RAW_SECTOR_SIZE);
	cdb[0] = SCSI_READ_CD;
	cdb[1] = 0x00; // any sector type; required for mixed-mode data tracks
	cdb[2] = (lba >> 24) & 0xFF;
	cdb[3] = (lba >> 16) & 0xFF;
	cdb[4] = (lba >> 8) & 0xFF;
	cdb[5] = lba & 0xFF;
	cdb[8] = 1;
	cdb[9] = 0xF8;
	cdb[10] = 0x01; // raw P-W
	if (!ReadExact(*this, cdb, 12, buffer.data(), static_cast<DWORD>(buffer.size())))
		return false;
	memcpy(data, buffer.data(), AUDIO_SECTOR_SIZE);
	memcpy(subchannel, buffer.data() + AUDIO_SECTOR_SIZE, SUBCHANNEL_SIZE);
	return true;
}

bool ScsiDrive::ReadSectorQRaw(DWORD lba, int& qTrack, int& qIndex) {
	// Adopt the READ CD form the drive accepts for CD-DA (sector type +
	// main channel) so subchannel reads work on drives that reject the
	// CD-DA-typed 0x04 form (e.g. Pioneer BD burners).
	EnsureCddaReadForm(lba);

	BYTE cdb[12] = {};
	BYTE buffer[RAW_SECTOR_SIZE];

	cdb[0] = SCSI_READ_CD;
	cdb[1] = m_cddaSectorType;
	cdb[2] = (lba >> 24) & 0xFF;
	cdb[3] = (lba >> 16) & 0xFF;
	cdb[4] = (lba >> 8) & 0xFF;
	cdb[5] = lba & 0xFF;
	cdb[8] = 1;
	cdb[9] = m_cddaMainChannelFlags;
	cdb[10] = 0x01;  // Raw subchannel

	// Retry once on CRC failure — transient subchannel errors are common
	for (int attempt = 0; attempt < 2; attempt++) {
		// In ReadSectorQRaw — subchannel reads should complete in <5 seconds
		if (!ReadExact(*this, cdb, 12, buffer, RAW_SECTOR_SIZE, nullptr, nullptr, nullptr, 5)) return false;
		if (ParseRawSubchannel(buffer + AUDIO_SECTOR_SIZE, qTrack, qIndex)) return true;
	}
	return false;
}

// Reads the Q-subchannel CONTROL nibble from a raw P-W subchannel read at `lba`.
// Mirrors ReadSectorQRaw's read + de-interleave + CRC check, but keeps the high
// nibble of Q byte 0 (the control field) instead of the ADR/position. Returns
// false if the read fails, the CRC is bad on both attempts, or the frame is not
// an ADR=1 position frame (control only accompanies position frames).
bool ScsiDrive::ReadSectorQControl(DWORD lba, int& control) {
	control = 0;
	EnsureCddaReadForm(lba);
	BYTE buffer[RAW_SECTOR_SIZE];

	BYTE cdb[12] = {};
	cdb[0] = SCSI_READ_CD;
	cdb[1] = m_cddaSectorType;
	cdb[2] = (lba >> 24) & 0xFF;
	cdb[3] = (lba >> 16) & 0xFF;
	cdb[4] = (lba >> 8) & 0xFF;
	cdb[5] = lba & 0xFF;
	cdb[8] = 1;
	cdb[9] = m_cddaMainChannelFlags;
	cdb[10] = 0x01;  // Raw subchannel

	// Retry once on CRC failure — transient subchannel errors are common.
	for (int attempt = 0; attempt < 2; attempt++) {
		if (!ReadExact(*this, cdb, 12, buffer, RAW_SECTOR_SIZE, nullptr, nullptr, nullptr, 5)) return false;

		// De-interleave the 96-byte raw P-W block into the 12-byte Q channel
		// (same bit extraction ParseRawSubchannel uses).
		const BYTE* sub = buffer + AUDIO_SECTOR_SIZE;
		BYTE qchannel[12] = {};
		for (int i = 0; i < 96; i++) {
			int byteIdx = i / 8;
			int bitIdx = 7 - (i % 8);
			if (sub[i] & 0x40) qchannel[byteIdx] |= (1 << bitIdx);
		}

		uint16_t calcCrc = SubchannelCRC16(qchannel, 10);
		uint16_t storedCrc = (static_cast<uint16_t>(qchannel[10]) << 8) | qchannel[11];
		if (calcCrc != storedCrc &&
			static_cast<uint16_t>(calcCrc ^ 0xFFFF) != storedCrc)
			continue;   // unreliable — retry once

		if ((qchannel[0] & 0x0F) != 1) return false;  // not a position frame
		control = (qchannel[0] >> 4) & 0x0F;           // high nibble = CONTROL
		return true;
	}
	return false;
}

// Single-read Q subchannel helper (raw with formatted fallback, no voting)
bool ScsiDrive::ReadSectorQSingle(DWORD lba, int& qTrack, int& qIndex) {
	if (ReadSectorQRaw(lba, qTrack, qIndex)) {
		return true;
	}

	// Fallback: formatted Q subchannel. The accepted CD-DA form was discovered
	// by the ReadSectorQRaw call above, so honor it here too.
	BYTE cdb[12] = {};
	BYTE buffer[AUDIO_SECTOR_SIZE + 16];

	cdb[0] = SCSI_READ_CD;
	cdb[1] = m_cddaSectorType;
	cdb[2] = (lba >> 24) & 0xFF;
	cdb[3] = (lba >> 16) & 0xFF;
	cdb[4] = (lba >> 8) & 0xFF;
	cdb[5] = lba & 0xFF;
	cdb[8] = 1;
	cdb[9] = m_cddaMainChannelFlags;
	cdb[10] = 0x02;  // Formatted Q subchannel

	if (!ReadExact(*this, cdb, 12, buffer, AUDIO_SECTOR_SIZE + 16, nullptr, nullptr, nullptr, 5)) {
		// Both raw and formatted failed — seek away to reset drive
		// head position, then retry raw once more
		DWORD resetLBA = (lba > 150) ? lba - 150 : lba + 150;
		BYTE seekCdb[12] = {};
		seekCdb[0] = SCSI_READ_CD;
		seekCdb[1] = m_cddaSectorType;
		seekCdb[2] = (resetLBA >> 24) & 0xFF;
		seekCdb[3] = (resetLBA >> 16) & 0xFF;
		seekCdb[4] = (resetLBA >> 8) & 0xFF;
		seekCdb[5] = resetLBA & 0xFF;
		seekCdb[8] = 1;
		seekCdb[9] = m_cddaMainChannelFlags;
		seekCdb[10] = 0x01;
		BYTE dummy[RAW_SECTOR_SIZE];
		ReadExact(*this, seekCdb, 12, dummy, RAW_SECTOR_SIZE, nullptr, nullptr, nullptr, 5);

		// Retry the original sector
		return ReadSectorQRaw(lba, qTrack, qIndex);
	}

	const BYTE* qData = buffer + AUDIO_SECTOR_SIZE;

	// Validate ADR mode — only mode 1 carries position data
	BYTE adr = qData[0] & 0x0F;
	if (adr != 1) return false;

	// Validate BCD ranges before conversion
	if ((qData[1] & 0xF0) > 0x90 || (qData[1] & 0x0F) > 0x09) return false;
	if ((qData[2] & 0xF0) > 0x90 || (qData[2] & 0x0F) > 0x09) return false;

	qTrack = BcdToBin(qData[1]);
	qIndex = BcdToBin(qData[2]);
	return true;
}

// Majority-voting Q subchannel read — performs 3 single reads and returns
// the (track, index) pair that at least 2 of 3 reads agree on.  This defeats
// stale subchannel data that many drives return at index transition boundaries.
bool ScsiDrive::ReadSectorQ(DWORD lba, int& qTrack, int& qIndex) {
	constexpr int ROUNDS = 3;
	constexpr int MAJORITY = 2;

	struct QResult { int track; int index; };
	QResult results[ROUNDS];
	int validCount = 0;

	for (int round = 0; round < ROUNDS; round++) {
		int t = 0, idx = -1;
		if (ReadSectorQSingle(lba, t, idx)) {
			results[validCount++] = { t, idx };
		}
	}

	if (validCount == 0) return false;

	// Find a (track, index) pair that appears >= MAJORITY times
	for (int i = 0; i < validCount; i++) {
		int count = 0;
		for (int j = 0; j < validCount; j++) {
			if (results[j].track == results[i].track &&
				results[j].index == results[i].index) {
				count++;
			}
		}
		if (count >= MAJORITY) {
			qTrack = results[i].track;
			qIndex = results[i].index;
			return true;
		}
	}

	// No majority — return first valid result as best-effort
	qTrack = results[0].track;
	qIndex = results[0].index;
	return true;
}

// Adaptive Q subchannel read — uses a single read for sectors deep within a
// track and falls back to majority voting only near index transition points
// (pregap/start boundaries) where drives commonly return stale data.
bool ScsiDrive::ReadSectorQAdaptive(DWORD lba, int& qTrack, int& qIndex,
	DWORD pregapLBA, DWORD startLBA) {
	constexpr DWORD TRANSITION_MARGIN = 75;  // +/- 1 second (75 sectors) around boundaries

	bool nearTransition = false;
	if (lba >= pregapLBA && lba < pregapLBA + TRANSITION_MARGIN) nearTransition = true;
	if (lba >= startLBA && lba < startLBA + TRANSITION_MARGIN)  nearTransition = true;
	if (pregapLBA > TRANSITION_MARGIN && lba >= pregapLBA - TRANSITION_MARGIN && lba < pregapLBA)
		nearTransition = true;

	if (nearTransition) {
		return ReadSectorQ(lba, qTrack, qIndex);  // Full 3-read majority voting
	}

	// Single read for mid-track sectors; fall back to voting on failure
	if (ReadSectorQSingle(lba, qTrack, qIndex)) {
		return true;
	}
	return ReadSectorQ(lba, qTrack, qIndex);
}

// A C2 error is likely recoverable if:
// 1. Re-read at a different speed produces c2Errors == 0 for the same LBA
// 2. Multiple reads return identical audio bytes (matching hash)
// 3. SCSI sense key == 0x01 (Recovered Error)
//
// A C2 error is likely unrecoverable if:
// 1. Every re-read still shows C2 errors
// 2. Audio data differs across reads (hash mismatch)
// 3. SCSI sense key == 0x03 (Medium Error)

// Read multiple consecutive sectors at once
bool ScsiDrive::ReadSectorsAudioOnly(DWORD startLBA, DWORD count, BYTE* audio) {
	return ReadSectorsAudioOnly(startLBA, count, audio, nullptr);
}

bool ScsiDrive::ReadSectorsAudioOnly(DWORD startLBA, DWORD count, BYTE* audio, C2ReadTrace* trace) {
	if (trace) *trace = {};
	constexpr DWORD MAX_BATCH_SECTORS = 0xFFFEu / AUDIO_SECTOR_SIZE;
	if (count == 0 || count > MAX_BATCH_SECTORS) return false;
	return ReadCdAudio(startLBA, count, 0x00, audio, AUDIO_SECTOR_SIZE * count, trace);
}

bool ScsiDrive::SeekToLBA(DWORD lba) {
	BYTE cdb[10] = {};
	cdb[0] = 0x2B; // SEEK(10)
	cdb[2] = (lba >> 24) & 0xFF;
	cdb[3] = (lba >> 16) & 0xFF;
	cdb[4] = (lba >> 8) & 0xFF;
	cdb[5] = lba & 0xFF;

	// Capture sense rather than collapsing every failure to a bare false. A
	// seek can fail because the tray is empty (ASC 0x3A), because the disc is
	// still spinning up (ASC 0x04) or because the drive rejected the address —
	// callers report "could not seek", which named none of them. The Pioneer
	// scan path in particular relies on this seek as its ONLY media check,
	// since the vendor scan CDBs return GOOD with no disc loaded.
	ScsiCommandSense sense;
	const bool ok = SendSCSIWithDetails(cdb, 10, nullptr, 0, sense, false, 60, nullptr);
	m_lastSeekSenseKey = sense.key;
	m_lastSeekASC = sense.asc;
	m_lastSeekASCQ = sense.ascq;
	m_lastSeekUnsupported = !ok && sense.Current() && sense.key == 5 &&
		sense.asc == 0x20 && sense.ascq == 0;
	return ok;
}

// Q subchannel read with Expected Sector Type = 0 (any).  Requests only the
// 16-byte formatted Q subchannel — no user data — so it works on both audio
// and data sectors.  Used by the TOC-less scanner to see through data tracks
// that reject CD-DA-typed reads.
bool ScsiDrive::ReadSectorQAnyType(DWORD lba, int& qTrack, int& qIndex, bool* metadata) {
	if (metadata) *metadata = false;
	BYTE cdb[12] = {};
	BYTE buffer[16] = {};

	cdb[0] = SCSI_READ_CD;
	cdb[1] = 0x00;                  // Expected Sector Type = any
	cdb[2] = (lba >> 24) & 0xFF;
	cdb[3] = (lba >> 16) & 0xFF;
	cdb[4] = (lba >> 8) & 0xFF;
	cdb[5] = lba & 0xFF;
	cdb[8] = 1;
	cdb[9] = 0x00;                  // No user data, no header, no EDC
	cdb[10] = 0x02;                 // Formatted Q subchannel only

	if (!ReadExact(*this, cdb, 12, buffer, 16)) return false;

	BYTE adr = buffer[0] & 0x0F;
	if (adr != 1) {
		// MCN/ISRC carry the absolute frame, but no track/index position.
		if (metadata && (adr == 2 || adr == 3) && buffer[9] == BinToBcd(BYTE(lba % 75)))
			*metadata = true;
		return false;
	}

	if ((buffer[1] & 0xF0) > 0x90 || (buffer[1] & 0x0F) > 0x09) return false;
	if ((buffer[2] & 0xF0) > 0x90 || (buffer[2] & 0x0F) > 0x09) return false;

	qTrack = BcdToBin(buffer[1]);
	qIndex = BcdToBin(buffer[2]);
	return true;
}

// ── MMC structure commands ──────────────────────────────────────────────────
// These query the drive's firmware cache, not the disc surface.  They complete
// in milliseconds and work even on discs with damaged/illegal TOCs — the drive
// has already parsed the lead-in during spin-up and cached the results.

bool ScsiDrive::ReadDiscStructure(int& sessions, int& lastTrack) {
	BYTE cdb[10] = {};
	BYTE buffer[34] = {};

	cdb[0] = 0x51;
	cdb[1] = 0x00;
	cdb[7] = 0x00;
	cdb[8] = sizeof(buffer);

	DWORD got = 0;
	if (!SendSCSIWithSense(cdb, 10, buffer, sizeof(buffer), nullptr, nullptr, nullptr, true, 60, &got)
		|| got < 12 || ((buffer[0] << 8) | buffer[1]) < 10) return false;

	// Last Track Number in Last Session (MSB:LSB)
	lastTrack = (buffer[11] << 8) | buffer[6];

	// Number of Sessions (MSB:LSB)
	sessions = (buffer[9] << 8) | buffer[4];
	if (sessions < 1) sessions = 1;

	// MMC 51h bytes 16..23 are recording limits in MSF. Neither
	// describes the recorded program length. Derive it from track extents.
	if (lastTrack > 99 || lastTrack < 1) {
		lastTrack = 0;
	}
	if (sessions > 99) sessions = 1;

	return lastTrack > 0;
}

bool ScsiDrive::ReadTrackInfo(int trackNumber, DWORD& startLBA, DWORD& trackLength,
	bool& isAudio, int& session, int& mode) {
	// READ TRACK INFORMATION (0x52) — per-track metadata from drive firmware
	BYTE cdb[10] = {};
	BYTE buffer[36] = {};

	cdb[0] = 0x52;                   // READ TRACK INFORMATION
	cdb[1] = 0x01;                   // Address/Number Type = track number
	if (trackNumber < 1 || trackNumber > 99) return false;
	cdb[5] = static_cast<BYTE>(trackNumber); // bytes 2..5, big endian
	cdb[7] = 0x00;
	cdb[8] = sizeof(buffer);         // Allocation length

	DWORD got = 0;
	if (!SendSCSIWithSense(cdb, 10, buffer, sizeof(buffer), nullptr, nullptr, nullptr, true, 60, &got)
		|| got < 28 || got > sizeof(buffer) || (buffer[6] & 0x40) || ((buffer[0] << 8) | buffer[1]) < 26
		|| buffer[2] != trackNumber || !buffer[3] || buffer[3] > 99) return false;
	if (got >= 34 && ((buffer[0] << 8) | buffer[1]) >= 32 && (buffer[32] || buffer[33])) return false;
	session = buffer[3];

	// Byte 5, bits 3-0: track mode
	// The low four bits carry CD CONTROL. Bit 2 identifies data.
	mode = buffer[5] & 0x0F;
	isAudio = (mode & 4) == 0;

	// Bytes 8-11: track start address (LBA, MSB first)
	startLBA = (static_cast<DWORD>(buffer[8]) << 24) |
		(static_cast<DWORD>(buffer[9]) << 16) |
		(static_cast<DWORD>(buffer[10]) << 8) |
		static_cast<DWORD>(buffer[11]);

	// Bytes 24-27: track size in sectors (MSB first)
	trackLength = (static_cast<DWORD>(buffer[24]) << 24) |
		(static_cast<DWORD>(buffer[25]) << 16) |
		(static_cast<DWORD>(buffer[26]) << 8) |
		static_cast<DWORD>(buffer[27]);

	return trackLength != 0 && startLBA < 450000 && trackLength <= 450000 - startLBA;
}
