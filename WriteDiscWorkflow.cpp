#define NOMINMAX
#include "CopyWorkflow.h"
#include "CdRwErase.h"
#include "ConsoleColors.h"
#include "DriveSelection.h"
#include "GuiInput.h"
#include "ImageSource.h"
#include "MenuHelpers.h"
#include "WorkflowChecks.h"
#include "WriteDiscInternal.h"
#include "WriteFeatureGuard.h"
#include <algorithm>
#include <filesystem>
#include <iostream>

void RunWriteDiscWorkflow(OpticalDrive& copier, const std::wstring& workDir,
    wchar_t& audioDrive, int* outStatus) {
    if (outStatus) *outStatus = 1;
    auto cancel = [&] { if (outStatus) *outStatus = 2; };
    const std::wstring cueFile = GuiInput::PromptForFile(
        L"Choose the image CUE sheet to write", L"CUE sheets", L"*.cue", workDir);
    if (cueFile.empty()) return cancel();
    std::wstring binFile, subFile;
    std::string sourceError;
    bool legacySubchannel = false;
    if (!ResolveCueImage(cueFile, binFile, sourceError, &legacySubchannel)) {
        Console::Error(sourceError.c_str());
        return;
    }
    WriteDiscInternal::SourceReview review;
    review.menu3 = true;
    if (!review.Pin(binFile, cueFile)) return;
    if (legacySubchannel) {
        Console::Warning("This older subchannel CUE changes track starts and AccurateRip IDs. "
            "Use the original .cue for a TOC-preserving copy.\n");
    }
    auto companion = std::filesystem::path(binFile).replace_extension(L".sub");
    std::error_code companionError;
    if (std::filesystem::is_regular_file(companion, companionError) &&
        BurnSource::DeclaresSub(cueFile, companion.wstring())) subFile = companion.wstring();
    std::vector<OpticalDrive::TrackWriteInfo> validatedTracks;
    DWORD validatedSectors = 0;
    std::string title, performer, mcn;
    if (!copier.LoadWriteSource(binFile, cueFile, subFile, validatedTracks,
        validatedSectors, title, performer, mcn)) return;
    std::wcout << L"Source image: " << binFile << L"\n";

    BurnMode mode = BurnMode::Playback;
    const bool audioOnly = std::all_of(validatedTracks.begin(), validatedTracks.end(),
        [](const auto& t) { return t.isAudio; });
    if (!subFile.empty() && audioOnly) {
        bool ok = false;
        const int choice = GetMenuChoice("Audio CD write mode",
            "1. Playback compatibility (recommended)\n"
            "    Keep validated pregap lengths at the CUE track starts.\n\n"
            "2. Archival preservation\n"
            "    Keep captured timing, including any TOC/Q differences.\n\n"
            "3. Raw P-W as saved (even with errors)\n"
            "    Write the SUB unchanged. No archival certification.",
            1, 3, 1, &ok);
        if (!ok) return cancel();
        if (choice == 2) mode = BurnMode::Archival;
        if (choice == 3) mode = BurnMode::RawAsSaved;
    }

    // Give the user a chance to stop before requesting or erasing any media.
    const bool forcedSimulation = WorkflowChecks::SimulationRequested();
    std::shared_ptr<BurnFidelity::Image> plan;
    if (audioOnly && !forcedSimulation) {
        plan=review.Check(binFile, cueFile, subFile, mode, validatedSectors, validatedTracks, mcn);
        if (!plan) {
            if (g_interrupt.IsInterrupted()) cancel();
            return;
        }
    }

    if (!PrepareFileWriter(copier, audioDrive) || g_interrupt.IsInterrupted()) {
        if (g_interrupt.IsInterrupted()) cancel();
        return;
    }

    DriveCapabilities caps;
    if (copier.DetectDriveCapabilities(caps)) {
        if (!(caps.writesCDR || caps.writesCDRW)) {
            Console::Error("Drive does not support CD-R/CD-RW writing\n");
            return;
        }
    }

    // Plextor-only: optional test-write + VariRec tuning
    bool plxTestWrite = false;
    bool plxVariRecOn = false;
    int  plxVariRecOff = 0;
    if (copier.SelectPlextorWriteOptions(plxTestWrite, plxVariRecOn, plxVariRecOff) == -1) {
        return cancel();
    }

    const bool simulate = forcedSimulation || plxTestWrite || WorkflowChecks::SimulationRequested();
    if (simulate && mode == BurnMode::RawAsSaved) {
        Console::Error("Raw P-W as saved does not support test writing. No disc was written.\n");
        return;
    }

    bool full = false, rewritable = false, blank = false;
    if (g_interrupt.IsInterrupted()) return cancel();
    if (!copier.CheckRewritableDisk(full, rewritable, true, &blank)) {
        Console::Error("Cannot confirm writable CD status.\n");
        return;
    }
    if (simulate && !blank) {
        Console::Error("Simulation requires a blank disc. No erase will be attempted.\n");
        return;
    }
    if (!blank && !rewritable) {
        Console::Error("A recorded CD-R cannot be reused. Insert a blank disc.\n");
        return;
    }
    if (rewritable && !simulate) {
        bool ok = false;
        const char* description = blank ? "Blank CD-RW" :
            full ? "Complete CD-RW" : "Appendable CD-RW (this writer cannot append)";
        const int choice = GetMenuChoice(description, blank ?
            "1. Write directly\n2. Erase only (no write)\n3. Cancel" :
            "1. Check capacity, erase and write\n2. Erase only (no write)\n3. Cancel",
            1, 3, blank ? 1 : 3, &ok);
        if (!ok || choice == 3 || g_interrupt.IsInterrupted()) return cancel();
        if (choice == 2) {
            const int type = GetMenuChoice("Erase only",
                "1. Quick erase\n2. Full erase\n3. Cancel", 1, 3, 3, &ok);
            if (!ok || type == 3 || g_interrupt.IsInterrupted()) return cancel();
            const auto erased = copier.BlankRewritableDisk(type == 1);
            if (outStatus) *outStatus = CanWriteAfterErase(erased) ? EraseOnlyVerified : EraseOutcome(erased);
            return;
        }
    }

    const int speed = copier.SelectWriteSpeed();
    bool useCal = false;
    if (!simulate) {
        bool ok = false;
        if (plan) {
            const int level=GetMenuChoice("Post-burn verification",
                "1. Standard (recommended) - audio, TOC, pregaps and sampled Q\n"
                "2. Comprehensive - also scan every audio sector using Menu 18\n\n"
                "Raw P-W burns are compared with the prepared write stream.\n"
                "Recorder-generated subchannels can only be checked for integrity.\n"
                "The extra read and retries can take several minutes.",
                1,2,1,&ok);
            if (!ok || g_interrupt.IsInterrupted()) return cancel();
            plan->comprehensive=level==2;
        }
        useCal = GetMenuChoice("Use power calibration?",
            "Optical Power Calibration tunes laser power to the loaded disc.\n\n"
            "1. Yes (recommended)\n2. No", 1, 2, 1, &ok) == 1;
        if (!ok || g_interrupt.IsInterrupted()) return cancel();
    }

    // Finish cancellable write choices before the capacity check and erase confirmation.
    if (!blank && !ContinueAfterErase(
        CdRwErase::PrepareForWrite(copier.GetDriveRef(), validatedSectors), outStatus)) return;
    if (g_interrupt.IsInterrupted()) return cancel();

    bool restoreTest = false, restoreVariRec = false;
    WriteFeatureGuard featureGuard{copier.GetDriveRef(), restoreTest, restoreVariRec};
    if (plxTestWrite) {
        restoreTest = true;
        if (copier.GetDriveRef().SetPlextorTestWrite(true)) {
            Console::Warning("Test Write selected. The drive must confirm simulation before writing.\n");
        }
        else {
            Console::Error("Test Write is unavailable. Write cancelled.\n");
            return;
        }
    }
    if (plxVariRecOn) {
        restoreVariRec = true;
        if (copier.GetDriveRef().SetVariRecCD(true, plxVariRecOff)) {
            Console::Info("VariRec applied (offset ");
            std::cout << plxVariRecOff << ")\n";
        }
        else {
            Console::Warning("VariRec: drive rejected the request - using factory strategy.\n");
        }
    }

    ReportRecording(copier.WriteDisc(binFile, cueFile, subFile, speed, useCal,
        !blank, mode, simulate, &review, WriteDiscInternal::ErasePolicy::RequireBlank), outStatus);
}
