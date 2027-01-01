// ============================================================================
// AnalysisTypes.h - Analysis and testing result structures
// ============================================================================
#pragma once

#include <windows.h>
#include <vector>
#include <string>
#include "DiscAdvice.h"

// ── Speed comparison test result ────────────────────────────────────────────
// Only paired rows contribute to the comparison. Negative C2 means the
// sector was unreadable. Conflicting counters are reported separately.
struct SpeedComparisonResult {
	DWORD lba = 0;
	int lowSpeedC2 = -1, highSpeedC2 = -1;
	bool inconsistent = false;
	WORD lowKB = 0, highKB = 0;
	bool paired = false;
	bool lowRecovered = false, highRecovered = false;
	bool lowConflict = false, highConflict = false;
};

struct SpeedComparisonSummary {
	enum class Status { NotRun, Aborted, Unsupported, Incomplete, Complete };
	Status status = Status::NotRun;
	int planned = 0, paired = 0;
	bool warning = false;
	std::string report;
	bool Complete() const { return status == Status::Complete; }
};

// ── Multi-pass verification result ──────────────────────────────────────────
enum class MultiPassMode { Quick, Adaptive, Full };
enum class AudioVerdict { Identical, Majority, Unresolved, Unreadable, Unconfirmed };
struct MultiPassResult {
    DWORD lba=0;
    int passesMatched=0, totalPasses=0;
    bool allMatch=false;
    unsigned majorityHash=0; // display only, never a vote
    AudioVerdict verdict=AudioVerdict::Unconfirmed;
    int failures=0, c2Reads=0, independent=0;
    int independentFailures=0, missingC2=0;
    bool confirmationConflict=false, confirmationFailed=false, confirmationDifferent=false;
    bool expanded=false, different=false, recurring=false, confirmedFailure=false;
    bool speedDependent=false, confirmationLimited=false;
    unsigned q=0;
    // The requested passes remain available even if confirmation invalidates them.
    AudioVerdict FinalVerdict() const {
        if (verdict==AudioVerdict::Unreadable) return verdict;
        return confirmationConflict || confirmedFailure ? AudioVerdict::Unresolved : verdict;
    }
    bool Unresolved() const {
        return FinalVerdict()==AudioVerdict::Unresolved || FinalVerdict()==AudioVerdict::Unreadable;
    }
};

// Indexed by LBA to preserve holes in sampled subchannel evidence.
struct MultiPassQ {
    DiscAdvice::Starts starts;
    enum Flag : unsigned { Selected=1, Checked=2, Original=4, Reread=8, Inferred=16, Unresolved=32, Missing=64 };
    std::vector<unsigned char> sites;
    unsigned planned=0, scanned=0, affected=0, crc=0, missing=0, reread=0, inferred=0, unresolved=0;
    bool complete=false;
};

struct MultiPassSummary {
    bool started=false, complete=false, limited=false;
    bool saveFailed=false; // Independent of audio and Q measurement quality.
    unsigned confirmedFailures=0, unresolved=0, warnings=0;
    DiscAdvice::Recommendation advice;
    std::string report;
};

// ── Seek time analysis result ───────────────────────────────────────────────
// One direction of a seek test. Only successful destination commands are timed.
struct SeekTimeResult {
	DWORD fromLBA = 0;           // Source sector
	DWORD toLBA = 0;             // Destination sector
	double seekTimeMs = 0;       // Median of the successful attempts, in milliseconds
	int successfulAttempts = 0;
	int failedAttempts = 0;
	bool timingAvailable = false;
	bool abnormal = false;       // Failure, intermittent spike or unusually slow median
	std::vector<double> timingsMs; // Successful destination commands in acquisition order
	double maximumMs = 0;
	int spikes = 0;

	void Summarize(int attempts);
};

// ── Audio content analysis result ───────────────────────────────────────────
// Flags sectors with anomalous audio content (silence, clipping, DC offset).
struct AudioAnalysisResult {
	int sampledSectors = 0;
	int analyzedSectors = 0;
	int readFailures = 0;
	bool complete = false;
	int unverifiedSectors = 0;      // Subset of readFailures with an unresolved zero-buffer check
	int retriedWindows = 0;         // Blocks that needed individual sector reads
	int recoveredWindows = 0;       // Fully recovered after a read fault, excluding format negotiation
	int silentSectors = 0;          // Peak <= 10 on both channels
	int clippedSectors = 0;         // Consecutive samples on one channel at the same signed rail
	int lowLevelSectors = 0;        // Non-silent with RMS below 1000 on both channels
	int dcAnalyzedSectors = 0;      // Only complete, contiguous windows are eligible
	int dcOffsetSectors = 0;        // Sectors in windows with persistent per-channel bias
	std::vector<DWORD> suspiciousLBAs; // LBAs flagged for further inspection
};
