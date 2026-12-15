#pragma once

enum class BurnMode { Playback, Archival, RawAsSaved };

namespace WriteDiscInternal {
    enum class WriteMethod { RawPW, SAO, ImapiFallback };
}

// Recording is irreversible. Readback status is separate from the decision
// to attempt a write, and never causes a second attempt on the same disc.
enum class Recording { Failed, Simulated, Verified, VerifiedWithOffset, ReferenceMismatch, Differences, Inconclusive, SaoLayoutMatch };

constexpr int RecordingOutcome(Recording result) {
    switch (result) {
    case Recording::Verified:
    case Recording::VerifiedWithOffset:
    case Recording::Simulated: return 0;
    case Recording::ReferenceMismatch:
    case Recording::Differences: return 3;
    case Recording::Inconclusive: return 4;
    case Recording::SaoLayoutMatch: return 5;
    default: return 1;
    }
}

// A cancelled verification cannot undo recording. Ordinary jobs still cancel.
constexpr bool HasRecordedDisc(int outcome) {
    return outcome == RecordingOutcome(Recording::Differences) ||
           outcome == RecordingOutcome(Recording::Inconclusive) ||
           outcome == RecordingOutcome(Recording::SaoLayoutMatch);
}
constexpr int CompletionOutcome(int outcome, bool interrupted) {
    return interrupted && !HasRecordedDisc(outcome) ? 2 : outcome;
}

void ReportRecording(Recording result, int* outcome);
