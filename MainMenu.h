#pragma once
#include "OpticalDrive.h"
#include "Recording.h"
#include <iostream>
#include <string>

namespace MenuOutcome {
// 0 completed, 1 failed, 2 cancelled, 3-5 recording outcomes (Recording.h).
inline constexpr int CompletedWithWarnings = 6;

// Keep measurement coverage separate from the ability to save its reports.
// Finish applies cancellation and drive cleanup after the scan returns.
constexpr int Diagnostic(bool complete, bool saveFailed) {
    if (!complete) return 1;
    return saveFailed ? CompletedWithWarnings : 0;
}

// Menu 18 reports the outcome of the scan independently of exact SUB fidelity.
inline int SubchannelBurn(const SubchannelBurnResult& result, bool saveFailed) {
    using Execution = SubchannelBurnResult::Execution;
    if (result.execution == Execution::Cancelled) return 2;
    if (result.execution != Execution::Completed || !result.HasRawPW()) return 1;
    if (!result.complete || result.affected || result.IncorrectPStates() ||
        result.compared != result.exactMatches || result.sourceCrcErrors || result.sourceLayoutErrors ||
        result.sourceTracksMissingPositions || result.timingExcludedQ)
        return CompletedWithWarnings;
    return Diagnostic(true, saveFailed);
}

inline void ReportSaveFailed(int& status, const char* message) {
    if (status == 0) status = CompletedWithWarnings;
    std::cout << "[WARN] " << message;
}

constexpr int LeadArea(OpticalDrive::LeadAreaResult result) {
    switch (result) {
    case OpticalDrive::LeadAreaResult::Completed: return 0;
    case OpticalDrive::LeadAreaResult::CompletedWithWarnings: return CompletedWithWarnings;
    default: return 1;
    }
}

// A completed copy, recording, scan, verification or verified erase survives a late Stop.
// A later stop still cancels queued batch steps.
constexpr bool Published(int operation, int status) {
    return (operation == 16 && (status == 0 || status == CompletedWithWarnings)) || // Menu 18
        ((operation == 1 || operation == 2 || operation == 3 || IsLiteOnMeasurement(operation) ||
        operation == 31 || operation == 34) && status == 0) ||
        status == EraseOnlyVerified;
}

constexpr int StepOutcome(int operation, int status, bool interrupted) {
    return CompletionOutcome(status, interrupted && !Published(operation,status));
}

// Publish the final warning only after the drive's read settings are restored.
inline int Finish(int status, bool settingsRestored, bool interrupted, int operation=0) {
    const int result = StepOutcome(operation, settingsRestored ? status : 1, interrupted);
    if (result == CompletedWithWarnings)
        std::cout << "  [WARN] COMPLETED WITH WARNINGS\n";
    return result;
}

constexpr bool Completed(int status) {
    return status == 0 || status == CompletedWithWarnings || status == EraseOnlyVerified;
}

constexpr const wchar_t* BatchLabel(int status) {
    switch (status) {
    case 0: return L"COMPLETED";
    case CompletedWithWarnings: return L"COMPLETED WITH WARNINGS";
    case 2: return L"CANCELLED";
    case EraseUnconfirmed: return L"ERASE UNCONFIRMED - DRIVE MAY STILL BE BUSY";
    case EraseCleanupFailed: return L"ERASE VERIFIED - DRIVE CLEANUP FAILED";
    case EraseOnlyVerified: return L"ERASE VERIFIED";
    case RecordingUnconfirmed: return L"RECORDING SUBMITTED, FINALIZATION UNCONFIRMED";
    case 3: return L"RECORDED WITH DIFFERENCES";
    case 4: return L"RECORDED, VERIFICATION INCONCLUSIVE";
    case 5: return L"SAO LAYOUT AND COMPARED AUDIO MATCH, ARCHIVE UNVERIFIED";
    default: return L"FAILED";
    }
}

// Preserve an earlier warning across successful steps. A later failure,
// cancellation or recording outcome takes precedence and stops the batch.
constexpr int AfterStep(int previous, int step) {
    return step == 0 || step == EraseOnlyVerified ? previous : step;
}
}

int DispatchDiscCheck(OpticalDrive& copier, DiscInfo& disc, bool& hasTOC);

// The GUI maps displayed button numbers onto stable operation IDs.
int DispatchMenuChoice(OpticalDrive& copier, DiscInfo& disc,
                       const std::wstring& workDir, wchar_t& audioDrive,
                       bool& hasTOC, int choice,
                       std::shared_ptr<const SurfaceMapPlot>* finalMap = nullptr);
