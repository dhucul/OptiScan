#define NOMINMAX
#include "CdRwErase.h"
#include "OpticalDrive.h"
#include "Drive.h"
#include "MenuHelpers.h"
#include "ScsiFieldPointer.h"
#include "WorkflowChecks.h"
#include <algorithm>
#include <cstdio>
#include <optional>

namespace {
using CdRwErase::Clock;
constexpr WORD cdR = 0x09, cdRw = 0x0a;
enum class State { Empty, Appendable, Complete, Damaged, Busy, Active, Invalid };
struct Media {
    WORD profile = 0;
    State state = State::Invalid;
    unsigned sessions = 0; // Also compared when the drive is locked.
    bool operator==(const Media&) const = default;
    bool WritableCD() const {
        return (profile == cdR || profile == cdRw) &&
            (state == State::Empty || state == State::Appendable || state == State::Complete);
    }
};

bool Busy(const ScsiCommandSense& s) {
    return !s.malformed && s.Current() && s.key == 2 && s.asc == 4 &&
        (s.ascq == 1 || s.ascq == 7 || s.ascq == 8);
}

void Diagnostic(const char* name, const ScsiCommandSense& s) {
    char line[190];
    if (s.hasCodes)
        std::snprintf(line, sizeof(line), "%s failed (%s%02X/%02X/%02X)%s.\n", name,
            s.Deferred() ? "deferred " : "", s.key, s.asc, s.ascq,
            s.key == 2 && s.asc == 0x3a ? " - no disc" :
            s.key == 6 && s.asc == 0x28 ? " - medium changed" :
            s.key == 7 ? " - write protected" : "");
    else
        std::snprintf(line, sizeof(line), "%s failed or returned incomplete status.\n", name);
    Console::Error(line);
}

// Require GOOD, including for commands with no payload. The general transport
// also accepts some CHECK CONDITION replies, which cannot authorize an erase.
template<size_t N>
bool Command(ScsiDrive& drive, BYTE (&cmd)[N], BYTE* data, DWORD size,
             ScsiCommandSense& sense, DWORD& bytes, DWORD timeout) {
    bytes = 0;
    sense = {};
    return timeout && !g_interrupt.IsInterrupted() &&
        drive.SendSCSIWithDetails(cmd, static_cast<BYTE>(N), data, size, sense,
            data != nullptr, timeout, &bytes) && sense.key == 0 && sense.response == 0 && bytes <= size;
}

struct Deadline {
    Clock clock;
    ULONGLONG end;
    DWORD Timeout() const {
        const auto now = clock.now();
        return now >= end ? 0 : static_cast<DWORD>((std::min)(5ULL, (end - now) / 1000));
    }
};

Media Inspect(ScsiDrive& drive, bool eraseOnly, const Deadline* deadline = nullptr) {
    auto timeout = [&] { return deadline ? deadline->Timeout() : 10UL; };
    BYTE config[10] = {0x46, 2, 0, 0, 0, 0, 0, 0, 8, 0};
    BYTE header[8]{};
    DWORD bytes = 0;
    ScsiCommandSense s;
    if (!Command(drive, config, header, sizeof(header), s, bytes, timeout())) {
        if (Busy(s)) return {0, s.BecomingReady() ? State::Busy : State::Active};
        Diagnostic("GET CONFIGURATION", s);
        return {};
    }
    // Only the header is requested. The length includes unreturned features.
    const DWORD length = (DWORD(header[0]) << 24) | (DWORD(header[1]) << 16) |
                         (DWORD(header[2]) << 8) | header[3];
    if (bytes != sizeof(header) || length < 4 || length > 0xffff || (length & 3)) {
        Console::Error("Invalid current media profile response.\n");
        return {};
    }
    const WORD profile = WORD((header[6] << 8) | header[7]);
    if (profile != cdRw && (eraseOnly || profile != cdR)) {
        char line[140];
        std::snprintf(line, sizeof(line), "Current profile 0x%04X. %s\n", profile,
            profile == 0 ? "No active medium." : eraseOnly ? "Erasing requires a CD-RW." :
            "Writing requires a CD-R or CD-RW.");
        Console::Error(line);
        return {};
    }

    BYTE info[10] = {0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0};
    BYTE data[34]{};
    if (!Command(drive, info, data, sizeof(data), s, bytes, timeout())) {
        if (Busy(s)) return {profile, s.BecomingReady() ? State::Busy : State::Active};
        // Only a current read/format error on a positively identified CD-RW
        // permits the separately confirmed manual recovery path.
        if (profile == cdRw && !s.malformed && s.Current() && s.key == 3 && (s.asc == 0x11 || s.asc == 0x31))
            return {profile, State::Damaged};
        Diagnostic("READ DISC INFORMATION", s);
        return {};
    }
    const unsigned declared = 2 + (data[0] << 8) + data[1];
    const unsigned status = data[2] & 3;
    const unsigned session = (data[2] >> 2) & 3;
    // MMC counts the empty session on a blank CD. The count bytes are not adjacent.
    const unsigned sessions = (data[9] << 8) | data[4];
    // MMC standard disc information. A CD cannot use the DVD damaged-session
    // code. An appendable CD may have an empty or incomplete last session.
    const bool consistent = (status == 0 && session == 0 && data[3] == 1 && sessions == 1) ||
                            (status == 1 && session <= 1) ||
                            (status == 2 && session == 3);
    const bool erasable = (data[2] & 0x10) != 0;
    // Fixed standard disc information plus optional 8-byte OPC table entries.
    if (bytes != sizeof(data) || declared != sizeof(data) + 8u * data[33] ||
        (data[2] & 0xe0) || !consistent || data[3] < 1 || data[3] > 99 ||
        sessions < 1 || sessions > 99 || erasable != (profile == cdRw)) {
        Console::Error("Incomplete or inconsistent CD recording status.\n");
        return {};
    }
    return {profile, status == 0 ? State::Empty : status == 1 ? State::Appendable : State::Complete,
            sessions};
}

enum class Poll { Ready, Waiting, Active, Failed };

Poll BusyState(const ScsiCommandSense& s) {
    // Becoming ready (04/01) may just be spin-up. It proves no erase ran.
    return s.BecomingReady() ? Poll::Waiting : Poll::Active;
}

// Progress can veto completion, never prove it. A NO SENSE response can
// still carry a live progress indication, even when TUR reports ready.
Poll Progress(ScsiDrive& drive, DWORD timeout, bool pending, int& percent) {
    BYTE cmd[6] = {0x03, 0, 0, 0, 252, 0};
    BYTE data[252]{};
    DWORD bytes = 0;
    ScsiCommandSense s;
    if (!Command(drive, cmd, data, sizeof(data), s, bytes, timeout)) {
        if (Busy(s)) return BusyState(s);
        // Some drives never support this query. A rejection cannot clear
        // a previous indication that the operation is still in progress.
        if (!pending && !s.malformed && s.Rejected()) return Poll::Ready;
        Diagnostic("REQUEST SENSE", s);
        return Poll::Failed;
    }
    s = ScsiCommandSense::Decode(data, bytes);
    if (s.malformed || !s.Current()) {
        Diagnostic("Erase progress", s);
        return Poll::Failed;
    }
    if (!(s.key == 0 && s.asc == 0 && s.ascq == 0) && !Busy(s)) {
        Diagnostic("Erase", s);
        return Poll::Failed;
    }
    if (s.progress >= 0) percent = s.progress * 100 / 65536;
    if (Busy(s)) return BusyState(s);
    if (s.progress >= 0) return Poll::Active;
    return s.otherProgress ? Poll::Waiting : Poll::Ready;
}

EraseResult Unconfirmed() {
    Console::Warning(g_interrupt.IsInterrupted()
        ? "Monitoring stopped. Erase was submitted and may still be running.\n"
        : "Erase unconfirmed. The disc may have changed or the drive may still be busy.\n");
    Console::Warning("Wait for the drive to finish and check the disc before using it again.\n");
    return EraseResult::Unconfirmed;
}

EraseResult Monitor(ScsiDrive& drive, const MediaIdentity& target, State initial, bool quick, Clock clock) {
    const auto start = clock.now();
    const Deadline deadline{clock, start + (quick ? 5ULL : 60ULL) * 60000};
    bool observedOperation = false;
    bool progressPending = false;
    bool elapsedOutput = false;
    int last = -1;
    while (deadline.Timeout()) {
        if (g_interrupt.IsInterrupted()) return Unconfirmed();
        clock.wait(1000);
        if (g_interrupt.IsInterrupted()) return Unconfirmed();
        if (!deadline.Timeout()) break;
        if (!drive.IsOpen() || drive.OpenSession() != target.openSession) return Unconfirmed();

        int percent = -1;
        const auto progress = Progress(drive, deadline.Timeout(), progressPending, percent);
        if (progress == Poll::Failed || g_interrupt.IsInterrupted()) return Unconfirmed();
        progressPending = progress != Poll::Ready;

        BYTE readyCmd[6]{};
        DWORD bytes = 0;
        ScsiCommandSense s;
        const bool ready = Command(drive, readyCmd, nullptr, 0, s, bytes, deadline.Timeout());
        if (g_interrupt.IsInterrupted()) return Unconfirmed();
        if (!ready && !Busy(s)) {
            Diagnostic("TEST UNIT READY", s);
            return Unconfirmed();
        }

        if (!ready || progress != Poll::Ready) {
            if (progress == Poll::Active || (!ready && BusyState(s) == Poll::Active))
                observedOperation = true;
        } else {
            const auto media = Inspect(drive, true, &deadline);
            if (media.state == State::Invalid || media.state == State::Damaged) return Unconfirmed();
            if (media.state == State::Active) {
                observedOperation = true;
            } else if (media.state != State::Busy) {
                // A pre-existing blank result cannot prove a new full erase ran.
                // For recovery and already-empty discs require a busy -> ready transition.
                const auto now = clock.now();
                if (now >= deadline.end) break;
                const auto budget = static_cast<DWORD>((std::min)(5000ULL, deadline.end - now));
                const auto identity = drive.ReadEraseIdentity(budget);
                if (clock.now() >= deadline.end) break;
                if (!identity) {
                    Console::Warning("Could not verify media identity within the remaining time.\n");
                    return Unconfirmed();
                }
                if (*identity != target) {
                    Console::Error("Drive or medium changed during erase.\n");
                    return Unconfirmed();
                }
                if (media.state == State::Empty &&
                    (observedOperation || initial == State::Complete || initial == State::Appendable)) {
                    if (elapsedOutput) std::cout << '\n';
                    return EraseResult::Verified;
                }
            }
        }
        const auto elapsed = (clock.now() - start) / 1000;
        if (percent != last || elapsed % 10 == 0 || elapsed == 1) {
            elapsedOutput = true;
            std::cout << '\r' << (quick ? "Quick" : "Full") << " erase   " << elapsed << " s elapsed";
            if (percent >= 0) std::cout << "   Drive progress " << percent << '%';
            std::cout << "                       " << std::flush;
            last = percent;
        }
    }
    Console::Error("Timed out waiting for verified erase completion.\n");
    return Unconfirmed();
}

struct EraseLock {
    ScsiDrive& drive;
    uint64_t session;
    bool held = true;
    bool Release() {
        held = false;
        if (!drive.IsOpen() || drive.OpenSession() != session) return false;
        if (drive.ReleaseEraseTarget()) return true;
        Console::Warning("Could not release all erase locks. The drive handle was closed.\n");
        return false;
    }
    ~EraseLock() { if (held) Release(); }
};

EraseResult Cancel() {
    Console::Info("Erase cancelled before submission. No erase command sent.\n");
    return EraseResult::Cancelled;
}

bool SimulationBlocked() {
    if (!WorkflowChecks::SimulationRequested()) return false;
    Console::Warning("Simulation is enabled or its setting is invalid. Disc erasure is disabled.\n");
    return true;
}

// READ TRACK INFORMATION reports remaining space, which cannot tell us
// whether the image will fit after erasing a recorded CD-RW. ATIP provides
// the absolute start of lead-out. Use the lead-in minute to distinguish
// binary from BCD timestamps (as in the CD-Text lead-in reader).
std::optional<DWORD> ProgramCapacity(ScsiDrive& drive) {
    BYTE cmd[10] = {0x43, 0, 4, 0, 0, 0, 0, 0, 28, 0};
    BYTE data[28]{};
    DWORD bytes = 0;
    ScsiCommandSense sense;
    if (!Command(drive, cmd, data, sizeof(data), sense, bytes, 10) || bytes < 16) return {};
    const DWORD declared = 2u + (data[0] << 8) + data[1];
    if (declared < 16 || bytes < (std::min)(declared, DWORD(sizeof(data)))) return {};
    const bool bcd = data[8] >= 0x90 && data[8] <= 0x99;
    if (bcd) {
        for (int i : {8, 9, 10, 12, 13, 14}) {
            if ((data[i] >> 4) > 9 || (data[i] & 15) > 9) return {};
            data[i] = BcdToBin(data[i]);
        }
    }
    if (data[8] < 90 || data[8] > 99 || data[9] >= 60 || data[10] >= 75 ||
        data[12] >= 100 || data[13] >= 60 || data[14] >= 75) return {};
    const DWORD leadOut = (data[12] * 60u + data[13]) * 75 + data[14];
    if (leadOut <= 150) return {};
    return leadOut - 150;
}

EraseResult Erase(ScsiDrive& drive, wchar_t letter, std::optional<bool> requestedQuick,
                  Clock clock, DWORD requiredSectors = 0) {
    if (g_interrupt.IsInterrupted()) return Cancel();
    if (SimulationBlocked()) return EraseResult::Failed;
    if (!drive.IsOpen() || !letter || drive.GetDriveLetter() != letter) {
        Console::Error("The selected drive is no longer open.\n");
        return EraseResult::Failed;
    }
    const auto target = drive.ReadMediaIdentity();
    std::string vendor, model;
    if (!target || !drive.GetDriveInfo(vendor, model) || model.empty()) {
        Console::Error("Cannot identify the selected drive and disc. Check the tray and try again.\n");
        return EraseResult::Failed;
    }
    const auto unchanged = [&] {
        return drive.IsOpen() && drive.GetDriveLetter() == letter &&
            drive.OpenSession() == target->openSession && drive.ReadMediaIdentity() == target;
    };
    const auto before = Inspect(drive, true);
    if (g_interrupt.IsInterrupted()) return Cancel();
    if (before.state == State::Busy || before.state == State::Active) {
        Console::Error("Drive is busy. Wait for the current operation to finish.\n");
        return EraseResult::Failed;
    }
    if (before.state == State::Invalid) return EraseResult::Failed;
    if (!unchanged()) {
        Console::Error("The drive or medium changed during inspection.\n");
        return EraseResult::Failed;
    }
    const bool damaged = before.state == State::Damaged;
    const bool empty = before.state == State::Empty;
    if (requiredSectors) {
        if (damaged || empty) {
            Console::Error("Expected a recorded CD-RW. Check the medium and try again.\n");
            return EraseResult::Failed;
        }
        const auto capacity = ProgramCapacity(drive);
        if (!capacity || !unchanged()) {
            Console::Error("Cannot confirm capacity on this CD-RW. No erase command sent.\n");
            return EraseResult::Failed;
        }
        if (requiredSectors > *capacity) {
            Console::Error("Image too large for this CD-RW. No erase command sent.\n");
            std::cout << "Need " << requiredSectors << " sectors, capacity " << *capacity << ".\n";
            return EraseResult::Failed;
        }
    }
    const std::string description = std::string("[") + char(letter) + ":] " + vendor + " " + model +
        "\nCD-RW - " + (damaged ? "recording status unreadable" : empty ? "already logically blank" :
            before.state == State::Complete ? "recorded, complete" : "recorded, appendable");
    Console::Info((description + "\n").c_str());

    bool quick = requestedQuick.value_or(false);
    if (damaged) {
        if (requestedQuick.has_value()) {
            Console::Error("CD-RW status unreadable. Use Erase CD-RW to review recovery options.\n");
            return EraseResult::Failed;
        }
        if (!GuiInput::PromptYesNo("CD-RW recovery",
            (description + "\n\nA read error prevents checking the contents. A full erase may fail or "
             "destroy recoverable data.\nConsider a full erase?").c_str(), true)) return Cancel();
    } else if (empty) {
        if (requestedQuick.value_or(false)) {
            Console::Info("Already blank for reuse. No Quick erase needed.\n");
            return EraseResult::AlreadyBlank;
        }
        if (!requestedQuick.has_value() && !GuiInput::PromptYesNo("Already blank for reuse",
            (description + "\n\nAn earlier Quick erase may have left data on the disc."
             "\nConsider a full erase? Choose No to leave the disc unchanged.").c_str(), true))
            return Cancel();
    } else if (!requestedQuick.has_value()) {
        bool ok = false;
        const int mode = GetMenuChoice("Choose CD-RW erase mode",
            (description + "\n\n0. Cancel\n1. Quick erase - prepare for reuse, old data may remain"
             "\n2. Full erase - erase the recorded area, takes longer").c_str(), 0, 2, 0, &ok);
        if (!ok || (mode != 1 && mode != 2)) return Cancel();
        quick = mode == 1;
    }

    const std::string warning = requiredSectors ?
        "\nThe image fits the reported capacity. The burn can still fail after erasure." : "";
    const std::string message = description + warning + (quick ?
        "\n\nQuick erase will remove access to the recordings. Old data may remain on the disc." :
        "\n\nFull erase will erase the recorded area. Secure disposal cannot be guaranteed.") +
        "\n\nThis cannot be undone. After erasure starts, Cancel only stops monitoring."
        "\nSelect OK to erase this CD-RW.";
    if (g_interrupt.IsInterrupted() || !GuiInput::ConfirmErase(message) ||
        g_interrupt.IsInterrupted()) return Cancel();
    if (SimulationBlocked()) return EraseResult::Failed;
    if (!unchanged()) {
        Console::Error("Target changed after selection. No erase command sent.\n");
        return EraseResult::Failed;
    }
    if (!drive.LockEraseTarget(*target)) {
        if (g_interrupt.IsInterrupted()) return Cancel();
        Console::Error("Could not lock the drive and prevent media removal. Close files and other disc tools.\n");
        return EraseResult::Failed;
    }
    EraseLock lock{drive, target->openSession};
    if (g_interrupt.IsInterrupted()) return Cancel();
    if (!unchanged() || Inspect(drive, true) != before || !unchanged()) {
        Console::Error("Cannot confirm the same CD-RW and recording status. No erase command sent.\n");
        return EraseResult::Failed;
    }
    if (g_interrupt.IsInterrupted()) return Cancel();
    if (SimulationBlocked()) return EraseResult::Failed;

    BYTE cmd[12] = {0xa1, BYTE(quick ? 0x11 : 0x10)};
    ScsiCommandSense sense;
    DWORD bytes = 0;
    // Send exactly once. Lost acknowledgement does not mean the command failed.
    if (g_interrupt.IsInterrupted()) return Cancel();
    const bool accepted = drive.SendSCSIWithDetails(cmd, sizeof(cmd), nullptr, 0, sense, false, 30, &bytes);
    if (!accepted || sense.response || sense.key) {
        Diagnostic("BLANK", sense);
        if (!sense.malformed && sense.Current() && (sense.key == 5 || sense.key == 7)) return EraseResult::Failed;
        return Unconfirmed();
    }
    Console::Info("Erase accepted. Cancel stops monitoring only. Leave the disc in the drive.\n");
    const auto result = Monitor(drive, *target, before.state, quick, clock);
    const bool released = lock.Release();
    if (result != EraseResult::Verified) return result;
    if (!released) {
        Console::Warning("Erase verified, but drive cleanup failed. Stop and reopen the drive before writing.\n");
        return EraseResult::CleanupFailed;
    }
    Console::Success(quick ? "Quick erase complete. CD-RW verified blank for reuse.\n"
                           : "Full erase complete. CD-RW verified blank for reuse.\n");
    return EraseResult::Verified;
}
} // namespace

bool OpticalDrive::CheckRewritableDisk(bool& full, bool& rewritable, bool quiet, bool* blank) {
    full = rewritable = false;
    if (blank) *blank = false;
    const auto media = Inspect(m_drive, false);
    if (!media.WritableCD()) return false;
    full = media.state == State::Complete;
    rewritable = media.profile == cdRw;
    if (blank) *blank = media.state == State::Empty;
    if (!quiet) {
        std::cout << (rewritable ? "CD-RW" : "CD-R") << " - "
                  << (full ? "complete" : media.state == State::Empty ? "empty" : "appendable") << '\n';
    }
    return true;
}

EraseResult OpticalDrive::BlankRewritableDisk(bool quickBlank) {
    return Erase(m_drive, m_drive.GetDriveLetter(), quickBlank, {});
}

EraseResult CdRwErase::PrepareForWrite(ScsiDrive& drive, DWORD sectors, Clock clock) {
    if (!sectors) return EraseResult::Failed;
    return Erase(drive, drive.GetDriveLetter(), std::nullopt, clock, sectors);
}

int CdRwErase::RunMenu(OpticalDrive& copier, DiscInfo& disc, wchar_t& letter, bool& hasTOC, Clock clock) {
    Console::Heading("\n=== Erase CD-RW ===\n");
    if (g_interrupt.IsInterrupted()) return EraseOutcome(Cancel());
    if (SimulationBlocked()) return 1;
    const auto drives = EnumerateOpticalDrives();
    if (drives.empty()) {
        Console::Error("No optical drives detected.\n");
        return 1;
    }
    wchar_t selected = drives.front();
    if (drives.size() > 1) {
        std::string list = "Select the drive holding the CD-RW to erase.\n0. Cancel";
        for (size_t i = 0; i < drives.size(); ++i) {
            if (g_interrupt.IsInterrupted()) return EraseOutcome(Cancel());
            list += "\n" + std::to_string(i + 1) + ". [" + char(drives[i]) + ":] " +
                    GetDriveDisplayName(drives[i]);
        }
        bool ok = false;
        const int pick = GetMenuChoice("Select drive to erase", list.c_str(), 0,
                                       static_cast<int>(drives.size()), 0, &ok);
        if (!ok || pick <= 0 || size_t(pick) > drives.size()) return EraseOutcome(Cancel());
        selected = drives[pick - 1];
    }
    if (g_interrupt.IsInterrupted()) return EraseOutcome(Cancel());
    // Reopen even on a matching letter. Invalidate cached content before any
    // attempt so a failed switch or early exit cannot preserve a stale TOC.
    disc = {};
    hasTOC = false;
    copier.Close();
    letter = 0;
    if (!copier.Open(selected)) {
        Console::Error("Failed to open the selected erase drive.\n");
        return 1;
    }
    letter = selected;
    const auto result = Erase(copier.GetDriveRef(), selected, std::nullopt, clock);
    if (!copier.GetDriveRef().IsOpen()) letter = 0;
    return EraseOutcome(result);
}
