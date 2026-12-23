// Link the actual GUI menu routing, batch worker and lead scan to the same
// simulated drive as MenuDiagnosticTests. No windows or hardware are opened.
#include "../OptiScanWorkflowHost.h"
#include "../OptiScanUi.h"
#include "../Drive.h"
#include "../GuiWorker.h"
#include "../MainMenu.h"
#include <sstream>
#include <stdexcept>

OpticalDrive g_copier;
DiscInfo g_disc;
std::wstring g_workDir;
wchar_t g_audioDrive = L'D';
bool g_hasTOC = true;
bool g_driveOpen = true;
HWND hInfoEdit = nullptr;

namespace {
enum class Scenario { Normal, FailNext, CancelNext, RestoreFailure, OpenFailure, CapabilityWarning, CapabilityFailure,
                      Chipset, CancelChipset, FailChipset, Erase, EraseUnknown, EraseLateStop, EraseStopQueue,
                      EraseUnlock, WriteUnlock, WritePending, TracksPending, CuePending, WriteEraseOnly };
Scenario scenario;
std::vector<int> dispatched;
std::wstring boundaries;
int scans;
int genericOpens;
bool selectedHardware;
DiscInfo insertedDisc;
}

void AppendInfoText(HWND, LPCWSTR text) { boundaries += text; }
void PrintDriveIdentity(wchar_t, const char*) {}
std::string DriveIdentityLine(wchar_t, const char*) { return {}; }
bool EnsureDriveOpen(HWND, bool* freshlyScanned, bool audio, bool toc, int operation) {
    const auto inspection = InspectionForOperation(operation);
    ++genericOpens;
    if (inspection!=DriveInspection::None) {
        selectedHardware = !audio && !toc;
        g_hasTOC = false;
        g_disc = {};
        if (inspection==DriveInspection::Chipset && scenario==Scenario::CancelChipset) {
            GuiWorker::RequestCancel();
            return false;
        }
    }
    *freshlyScanned = false;
    return scenario != Scenario::OpenFailure || dispatched.size() != 2;
}
bool ReselectSourceDriveIfMultiple() { return true; }
bool RefreshDisc() {
    ++scans;
    g_disc = insertedDisc;
    g_disc.mediaIdentity = g_copier.GetDriveRef().ReadMediaIdentity();
    g_hasTOC = true;
    return true;
}

// Replace unrelated menu operations and supply the outcome of drive cleanup.
int DispatchMenuChoice(OpticalDrive& drive, DiscInfo& disc, const std::wstring&, wchar_t&, bool&, int op,
                       std::shared_ptr<const SurfaceMapPlot>*) {
    dispatched.push_back(op);
    if (op == 31) {
        g_hasTOC = false;
        if (scenario != Scenario::Erase) GuiWorker::RequestCancel();
        if (scenario == Scenario::EraseUnlock) return EraseCleanupFailed;
        return scenario == Scenario::EraseUnknown ? EraseUnconfirmed : 0;
    }
    if (op == 3 || op == 4 || op == 33) {
        GuiWorker::RequestCancel();
        if (scenario == Scenario::WriteEraseOnly) return EraseOnlyVerified;
        int outcome = 1;
        ContinueAfterErase(scenario == Scenario::WriteUnlock ? EraseResult::CleanupFailed :
                                                              EraseResult::Unconfirmed, &outcome);
        return outcome;
    }
    if (op == 23) return scenario==Scenario::FailChipset || g_hasTOC ? 1 : 0;
    if (op == 18) return scenario == Scenario::CapabilityFailure ? 1 : MenuOutcome::CompletedWithWarnings;
    if (op == 14) {
        const auto result = drive.CheckLeadAreas(disc, 4);
        return MenuOutcome::Finish(MenuOutcome::LeadArea(result),
            scenario != Scenario::RestoreFailure, g_interrupt.IsInterrupted());
    }
    if (op == 15) {
        if (scenario == Scenario::FailNext) return 1;
        if (scenario == Scenario::CancelNext) GuiWorker::RequestCancel();
    }
    return 0;
}

int RunMenuBatchTests(const DiscInfo& disc, bool c2Only) {
    int failures = 0;
    auto check = [&](bool ok, const char* label) {
        std::cout << (ok ? "[PASS] " : "[FAIL] ") << label << '\n';
        if (!ok) ++failures;
    };
    auto run = [&](Scenario test) {
        scenario = test;
        dispatched.clear();
        boundaries.clear();
        scans = 0;
        genericOpens = 0;
        selectedHardware = false;
        insertedDisc = g_disc = disc;
        int outcome = -1;
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        const bool started = GuiWorker::RunAsync(
            [] {
                if (scenario == Scenario::WriteUnlock || scenario == Scenario::WritePending)
                    RunMenuBatch(nullptr, "3,17");
                else if (scenario == Scenario::TracksPending)
                    RunMenuBatch(nullptr, "4,17");
                else if (scenario == Scenario::CuePending)
                    RunMenuBatch(nullptr, "5,17");
                else if (scenario == Scenario::WriteEraseOnly)
                    RunMenuBatch(nullptr, "3");
                else if (scenario == Scenario::EraseLateStop)
                    RunMenuBatch(nullptr, "32");
                else if (scenario == Scenario::Erase || scenario == Scenario::EraseUnknown ||
                         scenario == Scenario::EraseStopQueue || scenario == Scenario::EraseUnlock)
                    RunMenuBatch(nullptr, "32,17");
                else if (scenario==Scenario::Chipset || scenario==Scenario::CancelChipset || scenario==Scenario::FailChipset)
                    RunMenuBatch(nullptr,"25,17");
                else RunMenuBatch(nullptr, scenario == Scenario::CapabilityWarning ||
                    scenario == Scenario::CapabilityFailure ? "20,17" : "15, 16 17, 18 19");
            },
            [&](uint64_t, int status) { outcome = status; });
        if (started && !GuiWorker::WaitAndJoin(5000)) {
            GuiWorker::RequestCancel();
            while (!GuiWorker::WaitAndJoin(1000)) {}
        }
        std::cout.rdbuf(previous);
        g_interrupt.SetInterrupted(false);
        if (!started || outcome == -1) throw std::runtime_error("Batch worker did not complete");
        return std::pair{outcome, output.str()};
    };
    const auto [status, text] = run(Scenario::Normal);
    check(status == MenuOutcome::CompletedWithWarnings && scans == 1 &&
          dispatched == std::vector<int>{13,14,15,16,17} &&
          boundaries.find(L"END OF BATCH STEP 2 OF 5\r\n16. Lead area check\r\nStatus: COMPLETED WITH WARNINGS\r\n") != std::wstring::npos &&
          boundaries.find(L"END OF BATCH STEP 5 OF 5\r\n19. Copy-protection check\r\nStatus: COMPLETED\r\n") != std::wstring::npos &&
          text.find("Batch completed with warnings.") != std::string::npos &&
          text.find("Batch complete.") == std::string::npos &&
          text.find(c2Only ? "C2 activity detected" : "Pre-program read failed at LBA -1") != std::string::npos,
          c2Only ? "GUI batch keeps a C2-only warning through all five steps" :
                   "GUI batch continues after the 19-track LBA -1 warning with one prescan");
    if (c2Only) return failures;

    const auto [restoreStatus, restoreText] = run(Scenario::RestoreFailure);
    check(restoreStatus == 1 && dispatched.size() == 2 &&
          boundaries.find(L"16. Lead area check\r\nStatus: FAILED") != std::wstring::npos &&
          restoreText.find("COMPLETED WITH WARNINGS") == std::string::npos &&
          restoreText.find("Pre-program read failed at LBA -1") != std::string::npos,
          "GUI batch suppresses premature completion when drive settings cannot be restored");
    const auto [failStatus, failText] = run(Scenario::FailNext);
    check(failStatus == 1 && dispatched.size() == 3 && boundaries.find(L"Status: FAILED") != std::wstring::npos &&
          failText.find("Batch stopped after a failed step") != std::string::npos,
          "GUI batch stops at a failed step following a warning");
    const auto [cancelStatus, cancelText] = run(Scenario::CancelNext);
    check(cancelStatus == 2 && dispatched.size() == 3 && boundaries.find(L"Status: CANCELLED") != std::wstring::npos &&
          cancelText.find("Batch cancelled") != std::string::npos,
          "GUI batch stops on cancellation following a warning");
    const auto [openStatus, openText] = run(Scenario::OpenFailure);
    check(openStatus == 1 && dispatched.size() == 2 && boundaries.find(L"Status: NOT RUN") != std::wstring::npos &&
          openText.find("2 of 5 steps ran") != std::string::npos,
          "A drive-open failure after a warning does not run the next step");
    const auto [partial, partialText] = run(Scenario::CapabilityWarning);
    check(partial==6 && selectedHardware && scans==1 && !ButtonNeedsAudioDisc(19) &&
        !ButtonNeedsPrescan(19) && dispatched==std::vector<int>{18,15} &&
        boundaries.find(L"20. Drive capabilities & characterization\r\nStatus: COMPLETED WITH WARNINGS")!=std::wstring::npos &&
        partialText.find("Batch completed with warnings.")!=std::string::npos,
        "20 opens without audio, preserves its warning and requires a fresh TOC for 17");
    const auto [unsafe, unsafeText] = run(Scenario::CapabilityFailure);
    check(unsafe==1 && selectedHardware && scans==0 && dispatched==std::vector<int>{18} &&
        unsafeText.find("Batch stopped after a failed step")!=std::string::npos,
        "20 failed settings restoration stops the batch before the next operation");
    check(ButtonToMenuChoice(24)==23 && InspectionForOperation(23)==DriveInspection::Chipset &&
          ButtonNeedsDrive(24) && !ButtonNeedsAudioDisc(24) && !ButtonNeedsPrescan(24),
          "25 selects hardware without waiting for an audio CD or requesting a prescan");
    check(run(Scenario::Chipset).first==0 && selectedHardware && scans==1 &&
          dispatched==std::vector<int>{23,15} &&
          boundaries.find(L"25. Chipset identification\r\nStatus: COMPLETED")!=std::wstring::npos,
          "25 clears cached TOC and the next audio workflow obtains a fresh one");
    check(run(Scenario::CancelChipset).first==2 && selectedHardware && !scans && dispatched.empty(),
          "25 picker cancellation stops the batch before identification");
    check(run(Scenario::FailChipset).first==1 && !scans && dispatched==std::vector<int>{23},
          "25 invalid hardware identity stops remaining batch work");
    check(ButtonToMenuChoice(31) == 31 && !ButtonNeedsPrescan(31) && !ButtonNeedsAudioDisc(31) &&
          run(Scenario::Erase).first == 0 && scans == 1 && genericOpens == 1 &&
          dispatched == std::vector<int>{31,15},
          "32 owns target selection and 17 obtains a fresh TOC afterwards");
    check(run(Scenario::EraseUnknown).first == EraseUnconfirmed && !genericOpens &&
          dispatched == std::vector<int>{31} && boundaries.find(L"ERASE UNCONFIRMED") != std::wstring::npos,
          "32 interrupted monitoring stops the queue and preserves the unconfirmed outcome");
    check(run(Scenario::EraseLateStop).first == 0 && !genericOpens && !scans &&
          boundaries.find(L"Status: COMPLETED") != std::wstring::npos,
          "32 verified final erase survives late cancellation in the worker");
    check(run(Scenario::EraseStopQueue).first == 2 && dispatched == std::vector<int>{31} &&
          boundaries.find(L"Status: COMPLETED") != std::wstring::npos,
          "32 late stop preserves the verified step but cancels queued operations");
    for (auto failure : {Scenario::EraseUnlock, Scenario::WriteUnlock}) {
        check(run(failure).first == EraseCleanupFailed && dispatched.size() == 1 &&
              boundaries.find(L"ERASE VERIFIED - DRIVE CLEANUP FAILED") != std::wstring::npos,
              failure == Scenario::EraseUnlock ? "32 failed cleanup stops the batch despite late Stop" :
                                                 "3 failed cleanup stops the batch despite late Stop");
    }
    for (auto pending : {Scenario::WritePending, Scenario::TracksPending, Scenario::CuePending}) {
        check(run(pending).first == EraseUnconfirmed && dispatched.size() == 1 &&
              boundaries.find(L"ERASE UNCONFIRMED") != std::wstring::npos,
              pending == Scenario::WritePending ? "3 preserves an unresolved pre-write erase" :
              pending == Scenario::TracksPending ? "4 preserves an unresolved pre-write erase" :
                                                   "5 preserves an unresolved pre-write erase");
    }
    check(run(Scenario::WriteEraseOnly).first == 0 && dispatched == std::vector<int>{3} &&
          boundaries.find(L"Status: ERASE VERIFIED") != std::wstring::npos,
          "3 verified erase-only result survives a late interrupt");
    return failures;
}
