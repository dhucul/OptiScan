// OptiScanWorkflowHost.cpp - drive/session state and GUI workflow helpers.

#include "framework.h"
#include "OptiScanWorkflowHost.h"

#include "AccurateRip.h"
#include "ConsoleFormat.h"
#include "Drive.h"
#include "DriveSelection.h"
#include "FileUtils.h"
#include "InterruptHandler.h"
#include "OptiScanUi.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

// Disc / drive state retained across button clicks.
OpticalDrive g_copier;
DiscInfo      g_disc;
std::wstring  g_workDir;
wchar_t       g_audioDrive = 0;
bool          g_hasTOC = false;
bool          g_driveOpen = false;
static HWND ModalOwnerForCurrentThread(HWND hOwner) {
    if (!hOwner || !IsWindow(hOwner)) return nullptr;
    return hOwner;
}

// Certify the TOC and its metadata together. Missing optional metadata is
// permitted, but stopping or changing discs invalidates the whole result.
static SourceScanResult ReadSource(DiscInfo& disc, bool lookup) {
    if (g_interrupt.IsInterrupted()) return SourceScanResult::ReadFailed;
    return ScanWithMediaIdentity(disc,
        [] { return g_copier.GetDriveRef().ReadMediaIdentity(); },
        [&] {
            if (g_interrupt.IsInterrupted() || !g_copier.ReadTOC(disc)) return false;
            if (g_interrupt.IsInterrupted()) return false;
            if (lookup) AccurateRip::Lookup(disc, disc.accurateRipPressings);
            if (g_interrupt.IsInterrupted()) return false;
            g_copier.ReadCDText(disc);
            if (g_interrupt.IsInterrupted()) return false;
            g_copier.ReadISRC(disc);
            if (g_interrupt.IsInterrupted()) return false;
            g_copier.ReadMCN(disc);
            return !g_interrupt.IsInterrupted();
        });
}

static bool WaitForRefresh(DWORD ms) {
    while (ms && !g_interrupt.IsInterrupted()) {
        const DWORD slice = (std::min)(ms, 100UL);
        Sleep(slice);
        ms -= slice;
    }
    return !g_interrupt.IsInterrupted();
}

// Keep readiness polling and any TOC retry on the drive selected for menu 33.
// A transient READ DISC INFORMATION failure says nothing about the disc type.
static bool PrepareServoSource() {
    auto& drive = g_copier.GetDriveRef();
    constexpr int maxPolls = 12;
    for (int attempt = 0; attempt < maxPolls; ++attempt) {
        if (g_interrupt.IsInterrupted()) return false;
        BYTE info[10]{0x51,0,0,0,0,0,0,0,34,0}, data[34]{};
        BYTE key{}, asc{}, ascq{};
        DWORD got = 0;
        const bool ok = drive.SendSCSIWithSense(info, 10, data, sizeof(data),
            &key, &asc, &ascq, true, 10, &got);
        if (g_interrupt.IsInterrupted()) return false;
        if (ok) {
            // RunBlank independently validates the profile, recording state,
            // geometry and media-change counter before issuing servo commands.
            if (got == sizeof(data) && !(data[2] & 15)) return true;
            break;
        }
        const bool spinningUp = key == 2 && asc == 4 && ascq == 1;
        if (key == 2 && !spinningUp) {
            Console::Error(asc == 0x3a ? "No disc in the selected drive.\n" :
                                       "The selected drive is not ready for a servo scan.\n");
            return false;
        }
        // Retry initial unit attention and spin-up. A drive without disc
        // information support can still supply a recorded audio TOC.
        if (key != 6 && !spinningUp) break;
        if (attempt + 1 == maxPolls) {
            Console::Error("The selected drive did not become ready for the servo scan. Retry when ready.\n");
            return false;
        }
        if (!attempt) Console::Info("Waiting for the selected drive to become ready...\n");
        if (!WaitForRefresh(spinningUp ? 1000 : 250)) return false;
    }

    // Some drives report the recording status before the TOC is readable.
    // Retry failed reads only, never a changed or lost identity.
    const auto selected = drive.ReadMediaIdentity();
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (attempt && !WaitForRefresh(1000)) return false;
        if (attempt && selected && drive.ReadMediaIdentity() != selected) break;
        const auto scan = ReadSource(g_disc, true);
        if (g_interrupt.IsInterrupted()) return false;
        if (scan == SourceScanResult::ReadFailed) continue;
        if (scan == SourceScanResult::IdentityChanged || (selected && g_disc.mediaIdentity != selected)) break;
        g_hasTOC = true;
        return true;
    }
    g_disc = {};
    Console::Error("Could not confirm an audio CD or blank CD-R/CD-RW in the selected drive.\n");
    return false;
}

// Lazily open the first audio CD drive on first button press that needs one.
// Returns true if the drive is open (TOC may or may not be available). When
// `outFreshlyScanned` is provided, it is set to true if the call completed all
// requested open-time work (opening alone when readToc=false, or a successful
// initial TOC read). This lets callers skip duplicate preparation and output.
// Pass readToc=false to skip
// the open-time TOC/pre-gap scan entirely — used by operations like Erase
// CD-RW that don't need disc contents (and where scanning pre-gaps on a disc
// that's about to be wiped is pointless and slow).
bool EnsureDriveOpen(HWND hOwner, bool* outFreshlyScanned,
                     bool needAudioDisc, bool readToc, int operation) {
    const auto inspection = InspectionForOperation(operation);
    if (outFreshlyScanned) *outFreshlyScanned = false;
    if (g_interrupt.IsInterrupted()) return false;
    const bool selectHardware = inspection != DriveInspection::None;
    const bool servo = inspection == DriveInspection::Servo;
    const bool identify = inspection == DriveInspection::Chipset;
    if (selectHardware) {
        // The servo scan must also offer a blank in a different drive from an audio CD.
        // Never hand the next operation a stale TOC or a structural-only scan.
        g_copier.Close();
        g_driveOpen = g_hasTOC = false;
        g_disc = {};
        g_audioDrive = 0;
        readToc = false;
    }
    if (g_driveOpen && g_copier.GetDriveRef().IsOpen()) return true;
    if (g_driveOpen) {
        // A lower-level fallback (notably IMAPI) may have released the handle
        // without being able to reopen it. Do not let the GUI's cached flag
        // turn that closed handle into a successful EnsureDriveOpen call.
        g_driveOpen = false;
        g_hasTOC = false;
        g_disc = DiscInfo{};
    }

    std::vector<wchar_t> audioDrives;
    // Quiet scan — per-workflow drive pickers will show the list when needed.
    // For the auto-pick branches below, we print a single concise line below.
    if (g_interrupt.IsInterrupted()) return false;
    std::vector<wchar_t> cdDrives = (identify || servo) ? EnumerateOpticalDrives() : ScanDrives(audioDrives, false);
    if (g_interrupt.IsInterrupted()) return false;
    if (cdDrives.empty()) {
        MessageBoxW(ModalOwnerForCurrentThread(hOwner), L"No CD/DVD drives were found on this system.",
                    L"OptiScan", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        return false;
    }

    wchar_t drive = 0;
    if (selectHardware) {
        drive = cdDrives.size() == 1 ? cdDrives.front() : SelectAudioDrive(cdDrives, inspection);
        if (!drive) { g_interrupt.SetInterrupted(true); return false; }
        if (g_interrupt.IsInterrupted()) return false;
    } else if (audioDrives.size() == 1) {
        drive = audioDrives[0];
    } else if (audioDrives.size() > 1) {
        drive = SelectAudioDrive(audioDrives);
    } else if (needAudioDisc) {
        drive = WaitForDisc(cdDrives, 30);
    } else {
        // Workflow doesn't need an audio source (e.g. Write Disc burns from
        // files on disk). Open any CD drive so the rest of the program can
        // run; the workflow may pick a different one via its own selector.
        drive = cdDrives.front();
    }
    if (g_interrupt.IsInterrupted()) return false;
    if (!drive) {
        MessageBoxW(ModalOwnerForCurrentThread(hOwner), L"No audio disc was selected.",
                    L"OptiScan", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
        return false;
    }

    if (!g_copier.Open(drive)) {
        if (g_interrupt.IsInterrupted()) return false;
        MessageBoxW(ModalOwnerForCurrentThread(hOwner), L"Failed to open the selected drive.",
                    L"OptiScan", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        return false;
    }

    g_audioDrive = drive;
    g_driveOpen = true;
    g_workDir = GetWorkingDirectory();
    if (g_interrupt.IsInterrupted()) return false;

    // Identify the hardware before any open-time TOC or pregap work emits
    // progress. Otherwise a fresh option (notably Drive capabilities) appears
    // to start scanning without ever saying which physical drive it selected.
    PrintDriveIdentity(g_audioDrive);
    if (g_interrupt.IsInterrupted()) return false;

    g_disc = {};
    if (servo) {
        if (!PrepareServoSource()) return false;
    } else {
        // The standalone disc check validates the session map and locks the
        // source before its own reference lookup, even on the first open.
        g_hasTOC = readToc && ReadSource(g_disc, operation != 34) == SourceScanResult::Ready;
    }
    if (g_interrupt.IsInterrupted()) return false;
    if (outFreshlyScanned) *outFreshlyScanned = (!readToc || g_hasTOC);
    return true;
}

// Re-runs the TOC + pregap probe and refreshes the cached disc state.
// Used before asterisked workflows so they see up-to-date pregap layout
// even if the user has swapped discs since the last scan.
void Prescan() {
    g_disc = {};
    g_hasTOC = ReadSource(g_disc, false) == SourceScanResult::Ready;
}

// Full disc refresh: close and reopen the drive (which resets every cached
// per-drive probe in ScsiDrive::Open) before re-reading the TOC + metadata.
// Prescan() above re-reads the TOC on the *existing* handle, but after the user
// swaps the disc that handle — and the drive's own cache — can keep reporting
// the previous disc's TOC. Closing and reopening forces a clean re-detect, so
// Copy disc / Rip tracks always operate on the disc currently in the drive.
bool RefreshDisc() {
    if (g_interrupt.IsInterrupted()) return false;
    // No known drive letter to reopen — fall back to a same-handle TOC re-read.
    if (!g_audioDrive) { Prescan(); return g_driveOpen; }

    PrintDriveIdentity(g_audioDrive, "Refreshing disc on drive");
    if (g_interrupt.IsInterrupted()) return false;
    // Invalidate before changing the handle. Every failure/cancellation path
    // then remains safe without relying on each caller to inspect g_hasTOC.
    g_disc = DiscInfo{};
    g_hasTOC = false;
    g_copier.Close();
    g_driveOpen = false;
    if (!WaitForRefresh(1500)) return false;

    if (!g_copier.Open(g_audioDrive)) {
        Console::Error("Failed to reopen the drive for a disc refresh.\n");
        g_driveOpen = false;
        return false;
    }
    g_driveOpen = true;

    // The disc may not be ready immediately after reopen (drive spinning up),
    // so retry the TOC read a few times, bailing early on user cancellation.
    DiscInfo fresh;
    bool ok = false;
    bool retriedIdentity = false;
    for (int attempt = 0; attempt < 10; attempt++) {
        if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
            // Abandoning the refresh must not leave the *previous* disc's TOC
            // looking current — the drive was just closed and reopened, so the
            // cached DiscInfo describes a disc we can no longer vouch for.
            return false;
        }
        const auto result = ReadSource(fresh, false);
        if (g_interrupt.IsInterrupted()) return false;
        if (result == SourceScanResult::Ready) { ok = true; break; }
        if (result == SourceScanResult::IdentityChanged) {
            // A readable TOC with a changing counter is not a spin-up failure.
            // Allow one fresh scan for a transient change, without the ready wait.
            if (retriedIdentity || attempt == 9) {
                Console::Error("Could not confirm the source disc during refresh. "
                               "The disc changed or its identity became unavailable. Rescan the disc.\n");
                return false;
            }
            retriedIdentity = true;
            Console::Info("Disc identity changed during the scan. Rechecking once.\n");
            continue;
        }
        if (attempt == 9) break;
        Console::Info("Waiting for disc to become ready...\n");
        if (!WaitForRefresh(2000)) return false;
    }

    g_hasTOC = ok;
    if (ok) {
        g_disc = std::move(fresh);
    } else {
        g_disc = DiscInfo{};
        Console::Warning("No TOC found after refresh.\n");
    }
    return true;
}

// Source-drive re-selection for the read workflows (Copy disc / Rip tracks /
// Recovery rip). EnsureDriveOpen short-circuits once any drive is open, and
// RefreshDisc reopens that same drive letter — so without this, a disc sitting
// in a *different* drive than the one opened first can never be reached.
//
// Re-scan the system and update g_audioDrive to the drive that should be read:
//   - no audio disc anywhere -> keep the current drive (RefreshDisc will reopen
//     it and report "no TOC" if it's empty);
//   - exactly one audio disc -> point at it, switching drives if it's not the
//     current one (no ambiguity, so no prompt — honours "prompt only when >1");
//   - more than one audio disc -> let the user choose via SelectAudioDrive.
//
// This only DECIDES the drive letter. The caller runs RefreshDisc() right after,
// which performs the single close/reopen + TOC read on whatever g_audioDrive now
// holds — so we deliberately don't open the handle here (that would just be an
// extra open/close that RefreshDisc immediately redoes). ScanDrives can probe
// the in-use drive because g_copier opens it with FILE_SHARE_READ|WRITE.
bool ReselectSourceDriveIfMultiple() {
    if (g_interrupt.IsInterrupted()) return false;
    std::vector<wchar_t> audioDrives;
    // Quiet scan — SelectAudioDrive prints its own numbered list.
    ScanDrives(audioDrives, /*verbose=*/false);
    if (g_interrupt.IsInterrupted()) return false;

    if (audioDrives.empty()) {
        // Keep the current drive, but say so. Silently falling through here is
        // indistinguishable from a successful re-select, so a disc that wasn't
        // detected looked like "the disc didn't refresh" while the workflow
        // quietly re-ran against the drive it was moved out of.
        if (g_audioDrive) {
            Console::Warning("No audio disc detected in any drive.\n");
            PrintDriveIdentity(g_audioDrive, "Staying on drive");
        }
        return true;
    }

    if (audioDrives.size() == 1) {
        g_audioDrive = audioDrives[0];          // switch if different; same = no-op
        return true;
    }

    wchar_t pick = SelectAudioDrive(audioDrives);
    if (!pick) return false;
    g_audioDrive = pick;
    return true;
}
