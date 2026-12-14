#pragma once

// Recording is irreversible. Readback status is separate from the decision
// to attempt a write, and never causes a second attempt on the same disc.
enum class Recording { Failed, Simulated, Verified, Differences, Inconclusive };

constexpr int RecordingOutcome(Recording result) {
    switch (result) {
    case Recording::Verified:
    case Recording::Simulated: return 0;
    case Recording::Differences: return 3;
    case Recording::Inconclusive: return 4;
    default: return 1;
    }
}

void ReportRecording(Recording result, int* outcome);
