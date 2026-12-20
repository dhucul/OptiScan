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
enum class Scenario { Normal, FailNext, CancelNext, RestoreFailure, OpenFailure, CapabilityWarning, CapabilityFailure };
Scenario scenario;
std::vector<int> dispatched;
std::wstring boundaries;
int scans;
bool selectedHardware;
}

void AppendInfoText(HWND, LPCWSTR text) { boundaries += text; }
void PrintDriveIdentity(wchar_t, const char*) {}
bool EnsureDriveOpen(HWND, bool* freshlyScanned, bool audio, bool toc, bool hardware) {
    if (hardware) { selectedHardware = !audio && !toc; g_hasTOC = false; g_disc = {}; }
    *freshlyScanned = false;
    return scenario != Scenario::OpenFailure || dispatched.size() != 2;
}
bool ReselectSourceDriveIfMultiple() { return true; }
bool RefreshDisc() {
    ++scans;
    g_disc.mediaIdentity = g_copier.GetDriveRef().ReadMediaIdentity();
    g_hasTOC = true;
    return true;
}

// Replace unrelated menu operations and supply the outcome of drive cleanup.
int DispatchMenuChoice(OpticalDrive& drive, DiscInfo& disc, const std::wstring&, wchar_t&, bool&, int op) {
    dispatched.push_back(op);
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
        selectedHardware = false;
        g_disc = disc;
        int outcome = -1;
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        const bool started = GuiWorker::RunAsync(
            [] { RunMenuBatch(nullptr, scenario == Scenario::CapabilityWarning ||
                scenario == Scenario::CapabilityFailure ? "20,17" : "15, 16 17, 18 19"); },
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
    return failures;
}
