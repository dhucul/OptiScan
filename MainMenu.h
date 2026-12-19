#pragma once
#include "OpticalDrive.h"
#include "Recording.h"
#include <iostream>
#include <string>

namespace MenuOutcome {
// 0 completed, 1 failed, 2 cancelled, 3-5 recording outcomes (Recording.h).
inline constexpr int CompletedWithWarnings = 6;

constexpr int LeadArea(OpticalDrive::LeadAreaResult result) {
    switch (result) {
    case OpticalDrive::LeadAreaResult::Completed: return 0;
    case OpticalDrive::LeadAreaResult::CompletedWithWarnings: return CompletedWithWarnings;
    default: return 1;
    }
}

// Publish the final warning only after the drive's read settings are restored.
inline int Finish(int status, bool settingsRestored, bool interrupted) {
    const int result = CompletionOutcome(settingsRestored ? status : 1, interrupted);
    if (result == CompletedWithWarnings)
        std::cout << "  [WARN] COMPLETED WITH WARNINGS\n";
    return result;
}

constexpr bool Completed(int status) {
    return status == 0 || status == CompletedWithWarnings;
}

constexpr const wchar_t* BatchLabel(int status) {
    switch (status) {
    case 0: return L"COMPLETED";
    case CompletedWithWarnings: return L"COMPLETED WITH WARNINGS";
    case 2: return L"CANCELLED";
    case 3: return L"RECORDED WITH DIFFERENCES";
    case 4: return L"RECORDED, VERIFICATION INCONCLUSIVE";
    case 5: return L"SAO LAYOUT AND COMPARED AUDIO MATCH, ARCHIVE UNVERIFIED";
    default: return L"FAILED";
    }
}

// Preserve an earlier warning across successful steps. A later failure,
// cancellation or recording outcome takes precedence and stops the batch.
constexpr int AfterStep(int previous, int step) {
    return step == 0 ? previous : step;
}
}

// The GUI maps displayed button numbers onto stable operation IDs.
int DispatchMenuChoice(OpticalDrive& copier, DiscInfo& disc,
                       const std::wstring& workDir, wchar_t& audioDrive,
                       bool& hasTOC, int choice);
