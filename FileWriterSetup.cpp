// File-backed writers (menu items 3 and 5) share the same pre-write setup.
#define NOMINMAX
#include "DriveSelection.h"
#include "DriveReadiness.h"
#include "Drive.h"
#include "GuiInput.h"
#include "InterruptHandler.h"
#include "OpticalDrive.h"
#include "ConsoleFormat.h"

bool PrepareFileWriter(OpticalDrive& copier, wchar_t& currentDrive) {
    if (g_interrupt.IsInterrupted()) return false;
    const auto drives = EnumerateOpticalDrives();
    if (g_interrupt.IsInterrupted()) return false;
    if (drives.empty()) {
        Console::Error("No CD/DVD drives detected.\n");
        return false;
    }

    const wchar_t selected = drives.size() == 1 ? drives.front() : SelectWriterDrive(drives, currentDrive);
    if (!selected || g_interrupt.IsInterrupted()) return false;

    auto& drive = copier.GetDriveRef();
    if (selected != currentDrive || !drive.IsOpen() || drive.GetDriveLetter() != selected) {
        copier.Close();
        if (g_interrupt.IsInterrupted()) return false;
        if (!copier.Open(selected)) {
            if (g_interrupt.IsInterrupted()) return false;
            Console::Error("Failed to open selected drive.\n");
            if (currentDrive && currentDrive != selected && !g_interrupt.IsInterrupted())
                copier.Open(currentDrive);
            return false;
        }
        // Keep the reported letter consistent with the handle even on Stop.
        currentDrive = selected;
        if (g_interrupt.IsInterrupted()) return false;
        PrintDriveIdentity(selected);
    }

    if (g_interrupt.IsInterrupted()) return false;
    const bool ready = drive.TestUnitReady();
    if (g_interrupt.IsInterrupted()) return false;
    if (ready) return true;
    if (!GuiInput::PromptForBlankDisc(selected)) {
        g_interrupt.SetInterrupted(true);
        Console::Info("Write cancelled.\n");
        return false;
    }
    const bool loaded = DriveReadiness::Wait(drive, 30, [] { return g_interrupt.IsInterrupted(); });
    if (g_interrupt.IsInterrupted()) return false;
    if (!loaded) Console::Error("Drive did not become ready with a disc.\n");
    return loaded;
}
