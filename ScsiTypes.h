// ============================================================================
// ScsiTypes.h - SCSI drive-related type definitions
// ============================================================================
#pragma once

#include <array>
#include <string>
#include <vector>

// Drive offset detection structures
struct DriveOffsetInfo {
	int readOffset = 0;
	int writeOffset = 0;
	bool fromDatabase = false;
	bool supportsAccurateStream = false;
	std::string source;
};

enum class OffsetDetectionMethod {
	Unknown,
	Database,              // From AccurateRip drive database
	AccurateRipCalibration, // Auto-detected via disc verification
	PregapAnalysis,        // Estimated from pregap silence
	Manual                 // User-provided
};

struct OffsetDetectionResult {
	int offset = 0;
	int confidence = 0;  // 0-100
	OffsetDetectionMethod method = OffsetDetectionMethod::Unknown;
	std::string details;
};

enum class C2Mode {
	NotSupported,
	ErrorBlock,      // MMC 01b, 294-byte bitmap
	ErrorPointers,   // MMC 10b, summary and pad followed by the same bitmap
	PlextorD8       // Plextor vendor command
};

// MMC-3 table 150, READ CD error field 10b. The summary is a bitwise
// OR, never a count. An absent summary (01b or vendor D8) is distinct
// from a zero summary. Keep both values for anomalous firmware replies.
struct MmcC2Summary {
    int reported = -1, bitmapOr = 0;
    bool Mismatch() const { return reported >= 0 && reported != bitmapOr; }
};

// A capability probe may read real media before a transport is selected.
// Keep preliminary observations separate from the timed and target samples.
struct BalanceProbeEvidence {
    unsigned long lba = 0;
    int mediumErrors = 0, pointers = 0, blocks = -1;
    MmcC2Summary mmc;
    unsigned char asc = 0, ascq = 0;
    int liteOnC2 = 0, liteOnCu = 0;
    enum class Phase { LiteOn, AudioForm, C2, Fingerprint, Eviction, Positioning, Sweep };
    struct Fault {
        Phase phase;
        unsigned long at;
        unsigned char key, asc, ascq;
        bool shortTransfer;
    };
    std::vector<Fault> faults;
    // A successful probe can carry recovered-error sense. Keep that separate
    // from failed commands and from the subsequent sector sweep.
    struct Recovery {
        Phase phase;
        unsigned long at;
        unsigned char asc, ascq;
    };
    std::vector<Recovery> recoveries;
    Phase audioPhase = Phase::Sweep;
    bool mediumChanged = false;
    bool incompleteHead = false, headReadFailed = false, invalidPosition = false;
    static bool MediaInvalidated(unsigned char key,unsigned char code) {
        return (key==6 && code==0x28) || (key==2 && code==0x3a);
    }
    void Failure(Phase phase,unsigned long at,unsigned char key,unsigned char code,
                 unsigned char qualifier,bool shortTransfer=false) {
        // Unsupported opcode or field during negotiation is not a media fault.
        if (!shortTransfer && key==5 && (code==0x20 || code==0x24) && !qualifier) return;
        if (phase==Phase::C2 && key==3 && !shortTransfer) {
            ++mediumErrors;
            asc=code;
            ascq=qualifier;
            return;
        }
        headReadFailed |= phase==Phase::LiteOn;
        mediumChanged |= !shortTransfer && MediaInvalidated(key,code);
        // Ordinary sampled errors are already owned by the per-command trace.
        if (phase!=Phase::Sweep || mediumChanged)
            faults.push_back({phase,at,key,code,qualifier,shortTransfer});
    }
    bool ReadWarning() const { return mediumErrors || pointers || blocks > 0 || mmc.Mismatch() || !faults.empty(); }
    bool HardwareWarning() const { return liteOnC2 || liteOnCu || incompleteHead || headReadFailed || invalidPosition; }
};

// Optional per-read evidence for diagnostics. A successful retry must not
// conceal a failed command or supply a single-command timing.
struct C2ReadTrace {
    // A compact cross-check is evidence about a contradictory MMC response.
    // It never replaces the original PCM or the bitmap used for secure reads.
    enum class Recheck { None, SameAudio, DifferentAudio, Unavailable };
    Recheck recheck = Recheck::None;
    int counted = 0, unconfirmed = 0; // distinct bit positions after a recheck
    struct Command {
        unsigned char flags;
        bool ok;
        unsigned char key, asc, ascq;
        int pointers = 0, blocks = -1; // Vendor D8 only.
        MmcC2Summary mmc;
        bool shortTransfer = false;
        bool AudioOnly() const { return (flags & 6) == 0; }
        bool ErrorBlock() const { return (flags & 6) == 2; }
    };
    // Up to four CD-DA forms, or two main-channel forms per MMC C2 format.
    std::array<Command,4> commands{};
    int attempts = 0, failures = 0, lastSuccess = -1;
    bool conflictingCounters = false;
    void Record(Command cmd) {
        commands.at(attempts++) = cmd;
        if (!cmd.ok) { ++failures; return; }
        lastSuccess = attempts - 1;
        if (cmd.mmc.Mismatch() || (cmd.blocks >= 0 && (cmd.pointers > 0) != (cmd.blocks > 0)))
            conflictingCounters = true;
    }
    // Unsupported opcode/field during negotiation is benign. A recovered
    // media fault, short transfer or unconfirmed silent buffer is not.
    bool Usable(int pointers) const {
        if (conflictingCounters || lastSuccess < 0 || lastSuccess != attempts - 1) return false;
        for (int i = 0; i < attempts; ++i) {
            const auto& cmd = commands[i];
            if (cmd.ok) {
                if (cmd.pointers != pointers) return false;
            } else if (cmd.shortTransfer || cmd.key != 5 || (cmd.asc != 0x20 && cmd.asc != 0x24) || cmd.ascq) {
                return false;
            }
        }
        return true;
    }
    bool Recovered() const {
        for (int i=0; i<attempts; ++i)
            if (commands[i].ok && commands[i].key==1) return true;
        return false;
    }
    bool ChangedFormat() const {
        const int primary = attempts - (recheck != Recheck::None);
        return primary > 1 && commands.front().ErrorBlock() != commands[primary-1].ErrorBlock();
    }
};

// Enhanced C2 reading options
struct C2ReadOptions {
	bool multiPass = false;
	int passCount = 3;
	bool defeatCache = false;
	bool countBytes = false;  // true = PlexTools-style byte counting
    C2ReadTrace* trace = nullptr;  // single-pass diagnostics only
    bool recheckMmc = false;      // bit-counting sweeps only, preserve raw extraction data
};
