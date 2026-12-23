#pragma once
#include "OpticalDrive.h"
#include "RecoveryCheckpoint.h"
#include "Preservation.h"
#include <string>

// Keep the insertion seen by the prescan bound to the reads, including Q
// repairs. Unit attention can arrive on speed changes or other non-read I/O.
class RecoverySource {
	ScsiDrive& drive;
	DiscInfo& disc;
	BalanceProbeEvidence evidence;
	ScopedBalanceReads monitor;
public:
	RecoverySource(ScsiDrive& d, DiscInfo& layout)
		: drive(d), disc(layout), monitor(d, &evidence, true) {}
	bool Stopped() const { return drive.MonitoredReadStopped() || evidence.mediumChanged; }
	bool Current() {
		if (Stopped()) return false;
		const auto identity = drive.ReadMediaIdentity();
		if (disc.mediaIdentity) {
			if (identity != disc.mediaIdentity) evidence.mediumChanged = true;
		} else if (!identity && !drive.TestUnitReady()) {
			evidence.mediumChanged = true;
		}
		if (Stopped()) return false;
		disc.mediaIdentity = identity;
		return true;
	}
	~RecoverySource() {
		if (evidence.mediumChanged) disc.mediaIdentity.reset();
	}
};

inline uint64_t RecoverySpaceRequired(DWORD sectors, bool subchannel) {
	// Include staged BIN/SUB and room for the per-sector recovery, Q and
	// validation reports, manifest and CUE. Existing output stays in place.
	constexpr uint64_t metadata = 1024 * 1024;
	const uint64_t reportsPerSector = subchannel ? 256 : 96;
	const uint64_t image = subchannel ? RAW_SECTOR_SIZE : AUDIO_SECTOR_SIZE;
	return RecoveryCheckpoint::RequiredBytes(sectors, subchannel) +
		uint64_t{sectors} * (image + reportsPerSector) + metadata;
}

inline bool RecoveryComplete(const RecoveryRipResult& result, const DataValidationSummary& data,
	bool unresolvedQ) {
	return !result.partial && !result.unrecovered && !result.subchannelFailures &&
		!unresolvedQ && (!data.sectors || data.AllValid());
}

// Drive-independent recovery rip: reads the disc with the consensus engine
// (per-byte majority voting + jitter alignment, hybrid C2 tie-break) and writes
// a .bin/.cue(/.sub) image plus a recovery report. Modeled on RunCopyWorkflow.
bool RunRecoveryRipWorkflow(OpticalDrive& copier, DiscInfo& disc,
	const std::wstring& workDir);
