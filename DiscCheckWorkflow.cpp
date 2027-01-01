#define NOMINMAX
#include "MainMenu.h"
#include "AccurateRip.h"
#include "DriveSettingsGuard.h"
#include "PioneerVendor.h"
#include "Progress.h"
#include <algorithm>
#include <cctype>

namespace {

// A missing full TOC can leave all tracks in session 1, or the disc lead-out
// substituted for the session lead-out. Neither identifies a safe read range.
bool ValidAudioSession(const DiscInfo& disc) {
    if (disc.tracks.empty() || disc.sessionCount < 1) return false;
    const bool multi = disc.sessionCount > 1;
    if (multi && (!disc.audioLeadOutLBA || disc.audioLeadOutLBA >= disc.leadOutLBA))
        return false;
    int session = 0;
    DWORD previousEnd = 0;
    for (const auto& t : disc.tracks) {
        if (t.session < 1 || t.session < session || t.session > session + 1 ||
            t.startLBA > t.endLBA || t.endLBA >= disc.leadOutLBA ||
            (session && t.startLBA <= previousEnd)) return false;
        if (t.session == 1) {
            if (multi && t.endLBA >= disc.audioLeadOutLBA) return false;
            if (t.isAudio && (t.pregapLBA > t.startLBA ||
                (session && t.pregapLBA <= previousEnd))) return false;
        } else if (session == 1 && (previousEnd + 1 != disc.audioLeadOutLBA ||
                   t.startLBA < disc.audioLeadOutLBA)) return false;
        session = t.session;
        previousEnd = t.endLBA;
    }
    return session == disc.sessionCount;
}

// The prescan may have trimmed ends to include the next track's pregap.
// Compare the immutable TOC fields when a media generation is unavailable.
bool SameTOC(const DiscInfo& a, const DiscInfo& b) {
    return a.sessionCount == b.sessionCount && a.leadOutLBA == b.leadOutLBA &&
        a.audioLeadOutLBA == b.audioLeadOutLBA &&
        std::equal(a.tracks.begin(), a.tracks.end(), b.tracks.begin(), b.tracks.end(),
            [](const TrackInfo& x, const TrackInfo& y) {
                return x.trackNumber == y.trackNumber && x.session == y.session &&
                    x.isAudio == y.isAudio && x.startLBA == y.startLBA;
            });
}

} // namespace

int DispatchDiscCheck(OpticalDrive& copier, DiscInfo& disc, bool& hasTOC) {
    Console::Heading("\n=== Check CD against AccurateRip ===\n");
    if (g_interrupt.IsInterrupted()) return 2;
    if (!hasTOC || !ValidAudioSession(disc)) {
        Console::Warning("CD NOT VERIFIED. Cannot establish a safe session 1 track map and lead-out.\n");
        return 1;
    }
    if (std::none_of(disc.tracks.begin(), disc.tracks.end(),
            [](const TrackInfo& t) { return t.session == 1 && t.isAudio; })) {
        Console::Warning("No audio tracks found in session 1.\n");
        return 1;
    }

    auto& drive = copier.GetDriveRef();
    ScopedMeasurementPrescan hold(drive, 34);
    BalanceProbeEvidence evidence{};
    ScopedBalanceReads monitor(drive, &evidence, true);
    DriveDoorLockGuard door(drive);
    const auto original = disc.mediaIdentity;
    const auto session = drive.OpenSession();
    auto invalidate = [&] {
        hasTOC = false;
        disc = {};
        Console::Error("CD NOT VERIFIED. Cannot confirm the original disc. Rescan before continuing.\n");
        return false;
    };
    auto current = [&] {
        if (evidence.mediumChanged || drive.OpenSession() != session ||
            (!original && !door.Locked())) return invalidate();
        if (g_interrupt.IsInterrupted()) return false;
        if (drive.ReadMediaIdentity() != original) return invalidate();
        return !g_interrupt.IsInterrupted();
    };
    auto confirmSource = [&] {
        if (!current()) return false;
        if (original) return true;
        DiscInfo fresh;
        if (!copier.ReadFullTOC(fresh) || !SameTOC(disc, fresh)) return invalidate();
        return current();
    };
    auto failed = [] { return g_interrupt.IsInterrupted() ? 2 : 1; };
    if (!confirmSource()) return failed();

    DiscInfo check = disc;
    check.rawSectors.clear();
    check.selectedSession = disc.sessionCount > 1 ? 1 : 0;
    check.pregapMode = PregapMode::Include;
    check.includeSubchannel = false;
    check.enableC2Detection = false;
    check.enableCacheDefeat = false;
    // Lookup needs the full TOC. Only the private burst layout omits data
    // sectors. Keep audio track numbers, session boundaries and references.
    if (!check.accurateRipLookupAttempted)
        AccurateRip::Lookup(check, check.accurateRipPressings);
    if (!current()) return failed();
    if (check.accurateRipPressings.empty()) {
        Console::Warning("CD NOT VERIFIED. No AccurateRip reference records are available.\n");
        DiscAdvice::Test("No audio reference was available.",
            "Check audio consistency with Full Multi-Pass (12, option 3).").For(DiscAdvice::Evidence::Coverage).Print(std::cout);
        return 1;
    }
    const auto skipped = std::erase_if(check.tracks,
        [](const TrackInfo& t) { return t.session == 1 && !t.isAudio; });
    if (check.selectedSession)
        Console::Info("Multi-session disc detected. Reading session 1 audio only.\n");

    DriveCapabilities caps{};
    const bool identified = drive.ReadDriveMetadata(caps);
    if (!current()) return failed();
    if (!identified || caps.vendor.find_first_not_of(" \t") == std::string::npos || caps.model.empty()) {
        Console::Error("Cannot identify the drive to determine whether PureRead must be disabled.\n");
        return 1;
    }
    auto vendor = caps.vendor;
    std::transform(vendor.begin(), vendor.end(), vendor.begin(),
        [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    const bool pioneer = vendor.find("PIONEER") != std::string::npos;
    PioneerPureReadOffGuard pure(drive, pioneer);
    const auto saved = drive.CaptureInspectionSpeeds(caps);
    bool mayHaveChanged = false, accepted = false;
    DriveSettingsGuard speed([&] {
        if (!mayHaveChanged) return true;
        // Restore the request even when a readback fails or the drive
        // clamped both targets to the same effective speed.
        if (accepted) drive.RequestInspectionSpeed(saved, saved.read);
        return drive.VerifyInspectionSpeeds(saved, caps);
    });

    auto run = [&] {
        if (!current()) return false;
        if (pioneer && !pure.engaged()) {
            Console::Error("Cannot confirm Pioneer PureRead and Real-Time PureRead are off.\n");
            return false;
        }
        if (pure.confirmedOff()) Console::Info("PureRead and Real-Time PureRead are off.\n");
        else if (pioneer) Console::Info("This drive does not advertise PureRead support.\n");

        // Automatic offset discovery may run its own drive speed probes.
        mayHaveChanged = saved.CanRestore();
        bool offsetOk = false;
        check.driveOffset = copier.SelectOffset(&offsetOk);
        // A unit attention can also cause offset selection itself to fail.
        // Invalidate that source before returning to the menu.
        if (!confirmSource() || !offsetOk) return false;
        if (saved.CanRestore()) {
            accepted = drive.RequestInspectionSpeed(saved, CD_SPEED_1X);
            if (!accepted)
                Console::Warning("Drive did not confirm the 1x read speed request.\n");
            if (!current()) return false;
        } else {
            Console::Warning("Keeping current speed. Original drive speeds could not be saved.\n");
        }
        WORD read = 0, write = 0;
        if (drive.GetActualSpeed(read, write) && read && read != CD_SPEED_MAX)
            std::cout << "  Observed read speed: " << read << " KB/s\n";
        else
            Console::Info("Actual read speed unavailable.\n");
        if (!current()) return false;

        ProgressIndicator progress;
        progress.SetLabel("AccurateRip read");
        progress.Start();
        const bool readOk = copier.ReadDiscBurst(check, MakeProgressCallback(&progress),
            OpticalDrive::KeepDriveSpeed, /*errorMode=*/1);
        progress.Finish(readOk);
        if (check.mediaIdentity != original) return invalidate();
        if (!current()) return false;
        if (!readOk || check.errorCount) {
            Console::Warning("CD NOT VERIFIED. Audio read failed.\n");
            DiscAdvice::CheckAudio.Print(std::cout);
            return false;
        }
        if (check.driveOffset != 0)
            copier.ApplyOffsetCorrection(check, /*splitAtSkippedPregaps=*/skipped != 0);
        if (!current()) return false;

        const auto result = AccurateRip::VerifyCRCs(check, check.accurateRipPressings);
        if (!current()) return false;
        if (result == AccurateRipVerificationResult::Verified) return true;
        if (result == AccurateRipVerificationResult::Mismatch) {
            Console::Error("CD NOT VERIFIED. One or more AccurateRip track checksums did not match.\n");
            DiscAdvice::CheckReference.Print(std::cout);
        }
        else
            Console::Warning("CD NOT VERIFIED. AccurateRip verification was inconclusive.\n");
        return false;
    };

    // Stop during verification cancels the check. Once it has completed,
    // a late Stop applies to queued steps. Both restores must still succeed.
    const bool verified = run();
    const bool speedOk = speed.Finish();
    const bool pureOk = pure.Restore();
    if (!speedOk) Console::Error("Could not restore the original read and write speeds.\n");
    if (!pureOk) Console::Error("Could not restore Pioneer PureRead settings.\n");
    const int status = MenuOutcome::Finish(verified ? 0 : 1, speedOk && pureOk,
        g_interrupt.IsInterrupted(), 34);
    if (status == 0) {
        Console::Success("CD VERIFIED against AccurateRip.\n");
        DiscAdvice::Clean.Print(std::cout);
    }
    if (status == 2) Console::Warning("AccurateRip check cancelled.\n");
    return status;
}
