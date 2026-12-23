#pragma once

enum class BurnMode { Playback, Archival, RawAsSaved };

namespace WriteDiscInternal {
    // A workflow that has already handled erase consent must never trigger
    // another erase if the medium changes on the way to the writer.
    enum class ErasePolicy { PromptIfNeeded, RequireBlank };
    enum class WriteMethod { RawPW, SAO, ImapiFallback };
}

// Recording is irreversible. Readback status is separate from the decision
// to attempt a write, and never causes a second attempt on the same disc.
enum class Recording { Failed, Simulated, Verified, VerifiedWithOffset, ReferenceMismatch, Differences,
    Inconclusive, SaoLayoutMatch, FinalizationUnconfirmed, EraseCancelled, ErasePending, EraseCleanupFailed };

enum class EraseResult { Failed, Cancelled, Unconfirmed, Verified, AlreadyBlank, CleanupFailed };

// These terminal erase outcomes must survive late interrupts in the GUI and batch worker.
inline constexpr int EraseUnconfirmed = 7;
inline constexpr int EraseCleanupFailed = 8;
inline constexpr int EraseOnlyVerified = 9;
inline constexpr int RecordingUnconfirmed = 10;

constexpr int EraseOutcome(EraseResult result) {
    switch (result) {
    case EraseResult::AlreadyBlank:
    case EraseResult::Verified: return 0;
    case EraseResult::Cancelled: return 2;
    case EraseResult::Unconfirmed: return EraseUnconfirmed;
    case EraseResult::CleanupFailed: return EraseCleanupFailed;
    default: return 1;
    }
}

constexpr bool CanWriteAfterErase(EraseResult result) {
    return result == EraseResult::Verified || result == EraseResult::AlreadyBlank;
}

// The input files may still fail to burn. Publish only a stopped erase here.
inline bool ContinueAfterErase(EraseResult result, int* outcome) {
    if (CanWriteAfterErase(result)) return true;
    if (outcome) *outcome = EraseOutcome(result);
    return false;
}

constexpr Recording StoppedByErase(EraseResult result) {
    switch (result) {
    case EraseResult::Cancelled: return Recording::EraseCancelled;
    case EraseResult::Unconfirmed: return Recording::ErasePending;
    case EraseResult::CleanupFailed: return Recording::EraseCleanupFailed;
    default: return Recording::Failed;
    }
}

constexpr int RecordingOutcome(Recording result) {
    switch (result) {
    case Recording::Verified:
    case Recording::VerifiedWithOffset:
    case Recording::Simulated: return 0;
    case Recording::ReferenceMismatch:
    case Recording::Differences: return 3;
    case Recording::Inconclusive: return 4;
    case Recording::SaoLayoutMatch: return 5;
    case Recording::FinalizationUnconfirmed: return RecordingUnconfirmed;
    case Recording::EraseCancelled: return 2;
    case Recording::ErasePending: return EraseUnconfirmed;
    case Recording::EraseCleanupFailed: return EraseCleanupFailed;
    default: return 1;
    }
}

// A cancelled verification cannot undo recording. Ordinary jobs still cancel.
constexpr bool HasRecordedDisc(int outcome) {
    return outcome == RecordingOutcome(Recording::Differences) ||
           outcome == RecordingOutcome(Recording::Inconclusive) ||
           outcome == RecordingOutcome(Recording::SaoLayoutMatch);
}
constexpr bool EraseStoppedWork(int outcome) {
    return outcome == EraseUnconfirmed || outcome == EraseCleanupFailed;
}
constexpr int CompletionOutcome(int outcome, bool interrupted) {
    return interrupted && outcome != RecordingUnconfirmed && !HasRecordedDisc(outcome) && !EraseStoppedWork(outcome) &&
        outcome != EraseOnlyVerified ? 2 : outcome;
}

void ReportRecording(Recording result, int* outcome);
