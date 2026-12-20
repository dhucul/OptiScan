// GUI menu routing and batch execution. The worker and tests use this same entry point.
#include "OptiScanWorkflowHost.h"
#include "OptiScanUi.h"
#include "BatchPrescan.h"
#include "ConsoleFormat.h"
#include "Drive.h"
#include "FileUtils.h"
#include "GuiWorker.h"
#include "InterruptHandler.h"
#include "MainMenu.h"
#include <algorithm>
#include <cctype>
#include <string_view>

extern const LPCWSTR CommandLabels[COMMAND_BUTTON_COUNT] =
{
    L"1. Copy disc *",
    L"2. Rip tracks (WAV/FLAC) *",
    L"3. Write disc (.bin/.cue/.sub files)",
    L"4. Write tracks to disc using current disc's pregaps *",
    L"5. Write disc from CUE sheet + audio files",
    L"6. Recovery rip (drive-independent) *",
    L"7. Quality scan (hardware error graphs) *",
    L"8. C2 error scan *",
    L"9. BLER scan (detailed) *",
    L"10. Disc rot detection *",
    L"11. Generate surface map *",
    L"12. Multi-pass verification *",
    L"13. Compare disc CRCs (original vs. copy) *",
    L"14. Audio content analysis *",
    L"15. Disc fingerprint (CDDB/MusicBrainz/AccurateRip IDs) *",
    L"16. Lead area check *",
    L"17. Subchannel integrity check *",
    L"18. Verify subchannel burn status *",
    L"19. Copy-protection check *",
    L"20. Drive capabilities & characterization",
    L"21. Drive offset detection *",
    L"22. C2 validation test *",
    L"23. Speed comparison test *",
    L"24. Seek time analysis *",
    L"25. Chipset identification",
    L"26. Disc balance check *",
    L"27. Rescan disc",
    L"28. Check for updates",
    L"29. Help (test descriptions)",
    L"30. Pioneer CD Check (audio quality) *",
    L"31. Jitter / beta scan (experimental, LiteOn) *",
    L"32. Erase CD-RW (rewritable)",
    L"33. FE/TE servo scan (experimental, LiteOn) *",
    L"34. Check CD against AccurateRip *",
    L"35. Batch run (multiple operations)",
    L"36. Clear info box",
    L"37. Exit"
};

// Write Disc (option 3) burns from .bin/.cue/.sub files on disk — it does not
// need an audio CD in the drive, so it should skip EnsureDriveOpen's 30-second
// "wait for audio disc" path when no audio CD is present.
bool ButtonNeedsAudioDisc(int btnIndex) {
    if (InspectionForOperation(ButtonToMenuChoice(btnIndex)) != DriveInspection::None) return false;
    // Button index 2 == menu choice 3 == Write Disc.
    // Buttons that don't touch the drive at all (handled by ButtonNeedsDrive)
    // also don't need an audio disc.
    if (btnIndex == 2) return false;
    // Button index 4 == op id 33 == Write disc from CUE sheet. Its whole point
    // is that no source disc is involved, so waiting for one would be absurd.
    if (btnIndex == 4) return false;
    if (btnIndex == 27 || btnIndex == 28) return false;  // Check updates / Help
    if (btnIndex == 31) return false;                    // Erase CD-RW (any RW disc, may be full)
    return true;
}

// Check-for-updates (menu 26) and Help (menu 27) don't touch the drive at all
// — they just hit the network / print text. Skip EnsureDriveOpen entirely so
// the user isn't forced to insert a disc to read the help screen.
bool ButtonNeedsDrive(int btnIndex) {
    // Button index 27 == Check for updates (op id 26).
    // Button index 28 == Help (op id 27).
    return btnIndex != 27 && btnIndex != 28;
}

// Check-for-updates (menu 26) and Help (menu 27) are quick, drive-free
// operations — there's no need to grey out the rest of the menu while they
// run. The worker's IsRunning() guard still prevents overlapping workflows.
bool ButtonDisablesMenu(int btnIndex) {
    return btnIndex != 27 && btnIndex != 28;  // Check updates / Help
}

// A trailing "*" in CommandLabels[] marks a workflow that depends on the source
// disc — its TOC, its pregaps, or its surface. Those must re-offer the drive
// selector and re-read the disc before running; without it they operate on
// whatever disc was last scanned, in whatever drive it was last seen in, and
// quietly report results for the wrong disc.
//
// This is derived from the label rather than listed separately on purpose. It
// used to be a hand-maintained parallel array of button indices, and every
// workflow added after it was written — Pioneer CD Check, the LiteOn jitter and
// FE/TE scans, the fingerprint and lead-area checks — was missed, so none of
// them ever refreshed the disc. One source of truth can't drift.
bool ButtonNeedsPrescan(int btnIndex) {
    if (btnIndex < 0 || btnIndex >= COMMAND_BUTTON_COUNT) return false;

    std::wstring_view label(CommandLabels[btnIndex]);
    while (!label.empty() && label.back() == L' ')
        label.remove_suffix(1);
    return !label.empty() && label.back() == L'*';
}

// Map the displayed button index to the stable dispatcher ID.
int ButtonToMenuChoice(int btnIndex) {
    if (btnIndex >= 0 && btnIndex <= 3) return btnIndex + 1;  // Copy/Rip/Write/WriteTracks → 1..4
    if (btnIndex == 4) return 33;                             // Write disc from CUE → op id 33
    if (btnIndex == 5) return 30;                             // Recovery rip → op id 30
    if (btnIndex >= 6 && btnIndex <= 30) return btnIndex - 1; // shifted display, original op id
    if (btnIndex == 31) return 31;                            // Erase CD-RW → op id 31
    if (btnIndex == 32) return 32;                            // FE/TE servo scan → op id 32
    if (btnIndex == kAccurateRipButtonIndex) return 34;       // AccurateRip check → op id 34
    return -1;                                                // Batch/Clear/Exit
}

// Parse a space- or comma-separated list of menu numbers (1..34) into a vector
// of valid choices, in the user's listed order with duplicates dropped. Returns
// empty if the input has nothing recognisable.
std::vector<int> ParseBatchChoices(const std::string& input) {
    std::vector<int> out;
    std::string token;
    auto flush = [&](void) {
        if (token.empty()) return;
        try {
            int v = std::stoi(token);
            if (v >= 1 && v <= kBatchButtonIndex &&
                std::find(out.begin(), out.end(), v) == out.end()) {
                out.push_back(v);
            }
        } catch (...) {}
        token.clear();
    };
    for (char c : input) {
        if (std::isdigit(static_cast<unsigned char>(c))) {
            token.push_back(c);
        } else {
            flush();
        }
    }
    flush();
    return out;
}

// Keep each batch result visibly separate, including its name and outcome.
// AppendInfoText shares the stream's FIFO and accessible output mirror.
static void AppendBatchBoundary(size_t step, size_t total, int choice,
                                const wchar_t* outcome = nullptr)
{
    if (choice < 1 || choice > kBatchButtonIndex) return;
    std::wstring label = CommandLabels[choice - 1];
    const size_t last = label.find_last_not_of(L" *");
    if (last != std::wstring::npos) label.resize(last + 1);
    const std::wstring rule(64, L'\x2550');
    std::wstring text = L"\r\n\r\n" + rule + L"\r\n";
    text += outcome ? L"END OF BATCH STEP " : L"BATCH STEP ";
    text += std::to_wstring(step) + L" OF " + std::to_wstring(total) + L"\r\n";
    text += label + L"\r\n";
    if (outcome) text += L"Status: " + std::wstring(outcome) + L"\r\n";
    text += rule + L"\r\n\r\n";
    AppendInfoText(hInfoEdit, text.c_str());
}

void RunMenuBatch(HWND owner, const std::string& raw)
{
    const auto choices = ParseBatchChoices(raw);
    if (choices.empty()) {
        Console::Error("No valid menu numbers in input. Batch cancelled.\n");
        GuiWorker::SetOutcome(1);
        return;
    }

    {
        std::string summary = "Batch will run, in order: ";
        for (size_t i = 0; i < choices.size(); i++) {
            if (i > 0) summary += ", ";
            summary += std::to_string(choices[i]);
        }
        summary += "\n";
        Console::Info(summary.c_str());
    }

    // Prepare each step when it begins. A file-write step
    // can therefore precede a read of the newly written disc.

    enum class BatchEnd { Completed, Cancelled, DiscGone, StepFailed };
    BatchEnd batchEnd = BatchEnd::Completed;
    int batchStatus = 0;
    bool finalStepPublished = false;
    size_t stepsRun = 0;
    BatchPrescan batchPrescan;

    for (size_t i = 0; i < choices.size(); i++) {
        if (g_interrupt.IsInterrupted()) {
            Console::Warning("Batch cancelled by user.\n");
            batchEnd = BatchEnd::Cancelled;
            break;
        }
        int choice = choices[i];
        AppendBatchBoundary(i + 1, choices.size(), choice);
        // `choice` is the displayed button number; map it to
        // the stable op id the dispatcher expects.
        const int batchOpId = ButtonToMenuChoice(choice - 1);
        ScopedBalanceRefresh balanceRefresh(g_copier.GetDriveRef(), batchOpId);
        ScopedMeasurementPrescan holdSpeed(g_copier.GetDriveRef(), batchOpId);
        bool freshlyScanned = false;
        const bool ownsPicker = batchOpId == 25 || batchOpId == 31;
        if (!ownsPicker && ButtonNeedsDrive(choice - 1)) {
            const bool needsAudio = ButtonNeedsAudioDisc(choice - 1);
            if (!EnsureDriveOpen(owner, &freshlyScanned, needsAudio, needsAudio, InspectionForOperation(batchOpId))) {
                batchStatus = 1;
                batchEnd = g_interrupt.IsInterrupted()
                    ? BatchEnd::Cancelled : BatchEnd::StepFailed;
                AppendBatchBoundary(i + 1, choices.size(), choice,
                    g_interrupt.IsInterrupted() ? L"CANCELLED" : L"NOT RUN");
                break;
            }
        }
        // EnsureDriveOpen can supply the shared scan even when
        // the opening step is a drive-information operation.
        if (freshlyScanned && ButtonNeedsAudioDisc(choice - 1) && g_hasTOC)
            batchPrescan.RecordFreshScan(g_audioDrive);
        if (ButtonNeedsPrescan(choice - 1)) {
            const bool prepared = batchPrescan.Prepare(freshlyScanned,
                g_audioDrive, g_hasTOC, g_disc.mediaIdentity,
                [] { return g_interrupt.IsInterrupted()
                    ? std::optional<MediaIdentity>{}
                    : g_copier.GetDriveRef().ReadMediaIdentity(); },
                [] { return !g_interrupt.IsInterrupted() &&
                    ReselectSourceDriveIfMultiple() && RefreshDisc(); });
            if (!prepared || g_interrupt.IsInterrupted() || !g_hasTOC) {
                batchStatus = 1;
                batchEnd = g_interrupt.IsInterrupted()
                    ? BatchEnd::Cancelled : BatchEnd::DiscGone;
                AppendBatchBoundary(i + 1, choices.size(), choice,
                    g_interrupt.IsInterrupted() ? L"CANCELLED" : L"NOT RUN");
                break;
            }
        }
        if (!ownsPicker && ButtonNeedsDrive(choice - 1) && !freshlyScanned)
            PrintDriveIdentity(g_audioDrive);
        const int dispatched = DispatchMenuChoice(g_copier, g_disc, g_workDir,
            g_audioDrive, g_hasTOC, batchOpId);
        const int stepStatus = MenuOutcome::StepOutcome(batchOpId, dispatched, g_interrupt.IsInterrupted());
        finalStepPublished = i+1==choices.size() && MenuOutcome::Published(batchOpId,stepStatus);
        AppendBatchBoundary(i + 1, choices.size(), choice, MenuOutcome::BatchLabel(stepStatus));
        batchStatus = MenuOutcome::AfterStep(batchStatus, stepStatus);
        batchPrescan.FinishStep(batchOpId, g_audioDrive, g_hasTOC,
            MenuOutcome::Completed(stepStatus));
        if (ownsPicker) {
            g_driveOpen = g_copier.GetDriveRef().IsOpen();
            if (g_driveOpen && g_workDir.empty()) g_workDir = GetWorkingDirectory();
        }
        stepsRun = i + 1;
        if (!MenuOutcome::Completed(batchStatus)) {
            batchEnd = batchStatus == 2 ? BatchEnd::Cancelled : BatchEnd::StepFailed;
            break;
        }
    }
    if (g_interrupt.IsInterrupted() && !finalStepPublished && !HasRecordedDisc(batchStatus) &&
        !EraseStoppedWork(batchStatus))
        batchEnd = BatchEnd::Cancelled;
    GuiWorker::SetOutcome(batchEnd == BatchEnd::Cancelled ? 2 : batchStatus, finalStepPublished);
    Console::Info("\n");
    if (batchEnd == BatchEnd::Completed) {
        if (batchStatus == MenuOutcome::CompletedWithWarnings)
            Console::Warning("Batch completed with warnings.\n");
        else
            Console::Success("Batch complete.\n");
    } else {
        std::string msg = std::to_string(stepsRun) + " of " +
            std::to_string(choices.size()) +
            " steps ran; the rest were skipped.\n";
        if (batchEnd == BatchEnd::Cancelled)
            Console::Warning(("Batch cancelled — " + msg).c_str());
        else if (batchStatus == EraseUnconfirmed)
            Console::Warning(("Batch stopped. Erase unconfirmed, drive may still be busy. " + msg).c_str());
        else if (batchStatus == EraseCleanupFailed)
            Console::Warning(("Batch stopped. Erase verified, drive cleanup failed. " + msg).c_str());
        else if (HasRecordedDisc(batchStatus))
            Console::Warning(("Batch stopped after disc readback. " + msg).c_str());
        else if (batchEnd == BatchEnd::StepFailed)
            Console::Error(("Batch stopped after a failed step — " + msg).c_str());
        else
            Console::Error(("Batch stopped — " + msg).c_str());
    }
}
