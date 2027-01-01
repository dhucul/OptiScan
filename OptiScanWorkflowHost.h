#pragma once

#include "framework.h"
#include "OpticalDrive.h"
#include "DriveSelection.h"
#include "LiteOnMeasurement.h"
#include <string>
#include <vector>

// Disc / drive state retained across GUI button clicks.
extern OpticalDrive g_copier;
extern DiscInfo g_disc;
extern std::wstring g_workDir;
extern wchar_t g_audioDrive;
extern bool g_hasTOC;
extern bool g_driveOpen;

constexpr DriveInspection InspectionForOperation(int operation) {
    // Stable dispatcher IDs for buttons 20, 25 and 33.
    if (operation == FeTeMenuOperation) return DriveInspection::Servo;
    if (operation == 18) return DriveInspection::Capabilities;
    if (operation == 23) return DriveInspection::Chipset;
    return DriveInspection::None;
}
bool EnsureDriveOpen(HWND hOwner, bool* outFreshlyScanned = nullptr,
                     bool needAudioDisc = true, bool readToc = true,
                     int operation = 0);
bool ButtonNeedsAudioDisc(int btnIndex);
bool ButtonNeedsDrive(int btnIndex);
bool ButtonDisablesMenu(int btnIndex);
bool ButtonNeedsPrescan(int btnIndex);
void Prescan();
bool RefreshDisc();
bool ReselectSourceDriveIfMultiple();
int ButtonToMenuChoice(int btnIndex);
struct BatchFindings;
int DispatchWithAdvice(DiscAdvice::ConsoleSummary& advice, int operation, bool prescanned,
                       std::shared_ptr<const SurfaceMapPlot>* finalMap = nullptr, BatchFindings* batch = nullptr);
// File-based writers choose their destination after inspecting the input files.
constexpr bool FileWriter(int operation) { return operation == 3 || operation == 33; }
constexpr bool OwnsDriveSelection(int operation) {
    return FileWriter(operation) || operation == 25 || operation == 31;
}
std::vector<int> ParseBatchChoices(const std::string& input, std::string* error = nullptr);
void RunMenuBatch(HWND owner, const std::string& raw);
