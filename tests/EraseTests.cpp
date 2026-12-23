// Link the production CD-RW workflow to scripted devices. No real handle,
// Windows device API or physical tray is used by this test executable.
#define NOMINMAX
#include "../MainMenu.h"
#include "../CdRwErase.h"
#include "../EraseIdentity.h"
#include "../ScsiFieldPointer.h"
#include "../Drive.h"
#include "../GuiInput.h"
#include "../WorkflowChecks.h"
#include <sstream>
#include <stdexcept>

namespace Accessibility { bool IsEnabled() { return true; } }
namespace {
struct Script {
    std::vector<wchar_t> drives{L'D'};
    std::wstring opened;
    std::string fault, dialog, menu, picker;
    int mode = 1, select = 2;
    bool confirm = true, special = true, defaultNo = false;
    int modes = 0, confirmations = 0, extra = 0, locked = 0, released = 0;
    int profile = 10, status = 0x1e, probes = 0, info = 0, tur = 0, sense = 0;
    unsigned sessions = 1, finalSessions = 1;
    int descriptorType = -1;
    BYTE descriptorLength = 0, rejectSense = 0;
    int busy = 0, after = 0, afterCancel = 0;
    DWORD generation = 7;
    DWORD budget = 0;
    ULONGLONG now = 0;
    std::vector<int> commands;
    bool Is(const char* name) const { return fault == name; }
} dev;

ULONGLONG WINAPI Now() { return dev.now; }
void WINAPI Advance(DWORD ms) { dev.now += ms; }
void Require(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
void Stop() { g_interrupt.SetInterrupted(true); }
void Reset(const char* fault = "") {
    dev = {};
    dev.fault = fault;
    g_interrupt.SetInterrupted(false);
    SetEnvironmentVariableW(L"OPTISCAN_SIMULATE_WRITE", nullptr);
}
}

std::vector<wchar_t> EnumerateOpticalDrives() { return dev.drives; }
std::string GetDriveDisplayName(wchar_t letter) { return letter == L'D' ? "Busy drive" : "Writer"; }
int GuiInput::PromptInt(const char* title, const char* msg, int, int, int def, bool* ok) {
    Require(def == 0, "erase menus must default to cancel");
    *ok = true;
    if (std::string(title).find("Select drive") != std::string::npos) {
        dev.picker = msg;
        return dev.select;
    }
    ++dev.modes;
    dev.menu = msg;
    if (dev.Is("swap-mode")) ++dev.generation;
    return dev.mode;
}
bool GuiInput::PromptYesNo(const char*, const char*, bool defNo) {
    dev.defaultNo = defNo;
    ++dev.extra;
    return dev.special;
}
bool GuiInput::ConfirmErase(const std::string& message) {
    dev.dialog = message;
    ++dev.confirmations;
    if (dev.Is("swap-confirm")) ++dev.generation;
    if (dev.Is("cancel-confirm")) Stop();
    if (dev.Is("simulate-confirm")) SetEnvironmentVariableW(L"OPTISCAN_SIMULATE_WRITE", L"1");
    return dev.confirm;
}
bool ScsiDrive::Open(wchar_t letter) {
    dev.opened += letter;
    if (dev.Is("open-fail") || (dev.Is("multi") && letter == L'D')) return false;
    ++m_openSession;
    m_driveLetter = letter;
    m_handle = nullptr;
    return true;
}
void ScsiDrive::Close() { m_handle = INVALID_HANDLE_VALUE; }
bool ScsiDrive::GetDriveInfo(std::string& vendor, std::string& model) {
    vendor = "Sim"; model = "CD Writer";
    return !dev.Is("name-fail");
}
std::optional<MediaIdentity> ScsiDrive::ReadMediaIdentity() const {
    if (dev.Is("no-id") || (dev.Is("lost-id") && dev.after)) return std::nullopt;
    return MediaIdentity{m_openSession,dev.generation};
}
bool ScsiDrive::LockEraseTarget(const MediaIdentity& expected) {
    Require(ReadMediaIdentity() == expected, "lock target differs from approval");
    if (dev.Is("lock-fail")) return false;
    ++dev.locked;
    if (dev.Is("swap-lock")) ++dev.generation;
    if (dev.Is("reopen")) ++m_openSession;
    if (dev.Is("stop-lock")) Stop();
    return true;
}
bool ScsiDrive::ReleaseEraseTarget() {
    ++dev.released;
    if (dev.Is("unlock-failure") || dev.Is("unlock-stop") || dev.Is("unlock-pending")) {
        if (dev.Is("unlock-stop")) Stop();
        Close();
        return false;
    }
    return true;
}
std::optional<MediaIdentity> ScsiDrive::ReadEraseIdentity(DWORD budgetMs) {
    Require(budgetMs && budgetMs <= 5000, "unbounded final identity request");
    dev.budget = budgetMs;
    if (dev.Is("identity-stall") || dev.Is("near-deadline")) {
        dev.now += budgetMs;
        return std::nullopt;
    }
    if (dev.Is("identity-cancel")) { Stop(); return std::nullopt; }
    return ReadMediaIdentity();
}

bool ScsiDrive::SendSCSIWithDetails(void* raw, BYTE len, void* buffer, DWORD size,
    ScsiCommandSense& s, bool in, DWORD timeout, DWORD* bytes) {
    auto c = static_cast<const BYTE*>(raw);
    auto p = static_cast<BYTE*>(buffer);
    const bool submitted = !dev.commands.empty();
    if (g_interrupt.IsInterrupted()) ++dev.afterCancel;
    Require(timeout && timeout <= (submitted ? 5u : 30u), "unbounded SCSI request");
    if (dev.Is("slow") && submitted) dev.now += timeout * 1000ULL;
    s = {};
    *bytes = 0;
    auto ok = [&](DWORD count) {
        Require(count <= size, "bad response length");
        *bytes = count;
        s.key = 0;
        return true;
    };
    auto fail = [&](BYTE key, BYTE asc, BYTE ascq = 0) {
        s.response = 0x70; s.hasCodes = true; s.key = key; s.asc = asc; s.ascq = ascq;
        return false;
    };
    switch (c[0]) {
    case 0x43:
        Require(len == 10 && in && c[2] == 4 && size == 28 && !dev.confirmations && !dev.modes,
            "read ATIP before offering erase");
        if (dev.Is("atip-failed")) return false;
        if (dev.Is("atip-swap")) ++dev.generation;
        p[1] = dev.Is("atip-length") ? 4 : 26;
        p[8] = dev.Is("atip-bcd") || dev.Is("atip-bad-bcd") ? 0x97 : 97;
        p[12] = dev.Is("atip-bcd") ? 0x74 : dev.Is("atip-bad-bcd") ? 0x7a : 74;
        p[13] = dev.Is("atip-time") ? 60 : 0;
        return ok(dev.Is("atip-short") ? 14 : dev.Is("atip-truncated") ? 16 : 28);
    case 0x46:
        Require(len == 10 && in && size == 8, "GET CONFIGURATION");
        ++dev.probes;
        if (submitted && dev.Is("busy-config") && dev.sense < 3) return fail(2, 4, 7);
        if (dev.Is("config-failed")) return false;
        p[3] = dev.Is("config-length") ? 0 : 4;
        p[7] = BYTE((dev.Is("profile-change") && dev.locked) ||
            (dev.Is("profile-end") && submitted) ? 0x14 : dev.profile);
        return ok(dev.Is("config-short") ? 7 : 8);
    case 0x51: {
        Require(len == 10 && in && size == 34, "READ DISC INFORMATION");
        ++dev.info;
        p[1] = 32;
        p[3] = p[5] = p[6] = 1;
        const unsigned count = submitted ? dev.finalSessions :
            (dev.Is("count-change") && dev.locked) ? 2 : dev.sessions;
        p[4] = BYTE(count);
        p[9] = BYTE(count >> 8);
        if (!submitted) {
            if (dev.Is("info-failed")) return false;
            if (dev.Is("no-disc")) return fail(2, 0x3a);
            if (dev.Is("attention")) return fail(6, 0x28);
            if (dev.Is("damaged")) return fail(3, 0x11);
            if (dev.Is("deferred-read")) { fail(3, 0x11); s.response = 0x71; return false; }
            if (dev.Is("bad-start-length")) p[1] = 0;
            if (dev.Is("empty-track-nine")) p[3] = 9;
            if (dev.Is("bad-session-at-lock") && dev.locked) { p[2] = 0x1d; return ok(34); }
            if (dev.Is("swap-before") && dev.locked) ++dev.generation;
            p[2] = BYTE(dev.Is("status-change") && dev.locked ? 0x10 : dev.status);
            return ok(dev.Is("short-start") ? 3 : 34);
        }
        ++dev.after;
        if (dev.Is("busy-info") && dev.after < 3) return fail(2, 4, 7);
        if (dev.Is("spin-info") && dev.after == 1) return fail(2, 4, 1);
        if (dev.Is("bad-final-track")) p[3] = 9;
        if (dev.Is("near-deadline")) dev.now = 299250;
        if (dev.Is("end-fail")) return false;
        if (dev.Is("end-length")) p[1] = 0;
        if (dev.Is("swap-end")) ++dev.generation;
        if (dev.Is("end-cancel")) Stop();
        p[2] = dev.Is("non-rw-end") ? 0 : dev.Is("recorded") || dev.Is("slow") ||
            dev.Is("max-recorded") ? 0x1e : 0x10;
        return ok(dev.Is("short-end") ? 2 : dev.Is("zero-end") ? 0 : 34);
    }
    case 0xa1:
        Require(!in && !size && len == 12 && dev.locked && dev.confirmations == 1 &&
            dev.probes >= 2 && dev.info >= 2 && !submitted, "unapproved or repeated erase");
        for (int i = 2; i < 12; ++i) Require(!c[i], "unexpected BLANK field");
        dev.commands.push_back(c[1]);
        if (dev.Is("cancel-accepted") || dev.Is("unlock-pending")) Stop();
        if (dev.Is("lost-ack")) return false;
        if (dev.Is("protected")) return fail(7, 0x27);
        if (dev.Is("rejected")) return fail(5, 0x24);
        if (dev.Is("changed")) return fail(6, 0x28);
        return ok(0);
    case 3:
        Require(submitted && len == 6 && size >= 18, "REQUEST SENSE");
        ++dev.sense;
        if (dev.Is("sense-error")) return false;
        if (dev.Is("cancel-sense")) Stop();
        if (dev.rejectSense && (dev.sense > 1 || dev.Is("unsupported-from-start")))
            return fail(5, dev.rejectSense);
        if (dev.descriptorType >= 0 && dev.sense == 1) {
            // Busy status with a descriptor that fits inside the outer reply.
            p[0] = 0x72; p[1] = 2; p[2] = 4; p[3] = 7;
            p[7] = BYTE(2 + dev.descriptorLength);
            p[8] = BYTE(dev.descriptorType); p[9] = dev.descriptorLength;
            if (dev.descriptorType == 0 && dev.descriptorLength) p[10] = 0x80;
            return ok(8 + p[7]);
        }
        p[0] = 0x70; p[7] = 10;
        if (dev.Is("half-forever") || (dev.Is("half-then-clear") && dev.sense < 3)) {
            p[15] = 0x80; p[16] = 0x80;
        }
        if (dev.Is("descriptor-short") || dev.Is("descriptor-tail") ||
            dev.Is("descriptor-size") || dev.Is("descriptor-busy") ||
            dev.Is("descriptor-half") || dev.Is("other-progress")) {
            if (dev.sense > 1) return ok(18);
            p[0] = 0x72; p[7] = 8; p[8] = 2; p[9] = 6;
            p[12] = 0x80; p[13] = 0x80;
            if (dev.Is("descriptor-busy") || dev.Is("descriptor-short")) {
                p[1] = 2; p[2] = 4; p[3] = 7;
            }
            if (dev.Is("other-progress")) p[8] = 0x0a;
            if (dev.Is("descriptor-short")) p[7] = 2;
            if (dev.Is("descriptor-size")) { p[7] = 6; p[9] = 4; }
            if (dev.Is("descriptor-tail")) p[7] = 9;
            return ok(8 + p[7]);
        }
        if (dev.Is("deferred") || dev.Is("field") || dev.Is("bad-sense") ||
            dev.Is("max-recorded") || dev.Is("max-busy") || (dev.Is("progress") && dev.sense == 1)) {
            p[15] = 0x80; p[16] = p[17] = 255;
            if (dev.Is("bad-sense")) p[7] = 0;
            if (dev.Is("deferred")) { p[0] = 0x71; p[2] = 3; p[12] = 0x11; }
            if (dev.Is("field")) { p[2] = 5; p[12] = 0x24; }
            if (dev.Is("max-busy") || (dev.Is("progress") && dev.sense == 1)) {
                p[2] = 2; p[12] = 4; p[13] = 7;
            }
        }
        return ok(dev.Is("short-sense") ? 8 : 18);
    case 0:
        Require(submitted && !size && len == 6, "TEST UNIT READY");
        if (dev.Is("cancel-tur")) Stop();
        ++dev.tur;
        if (dev.Is("lost-media")) return fail(2, 0x3a);
        if (dev.Is("spinup") && dev.tur == 1) return fail(2, 4, 1);
        if (dev.Is("hardware")) return fail(4, 0x44);
        if (dev.Is("max-busy") || dev.tur <= dev.busy) return fail(2, 4, 7);
        return ok(0);
    default: throw std::runtime_error("unexpected command, including speed change or recovery");
    }
}

namespace {
struct Result {
    int status;
    std::string log;
    bool has(const char* value) const { return log.find(value) != std::string::npos; }
};
Result Run() {
    OpticalDrive drive;
    DiscInfo disc;
    disc.mediaIdentity = MediaIdentity{1, 8};
    bool cached = true;
    wchar_t letter = L'D';
    std::ostringstream log;
    auto previous = std::cout.rdbuf(log.rdbuf());
    int status;
    try {
        status = CdRwErase::RunMenu(drive, disc, letter, cached, {Now, Advance});
    } catch (...) {
        std::cout.rdbuf(previous);
        throw;
    }
    std::cout.rdbuf(previous);
    Require(dev.opened.empty() || (!cached && !disc.mediaIdentity), "stale TOC");
    Require(dev.afterCancel == 0, "device command after cancellation");
    Require(dev.locked == dev.released || dev.Is("reopen"), "unbalanced erase locks");
    return {MenuOutcome::Finish(status, true, g_interrupt.IsInterrupted(), 31), log.str()};
}
int passed = 0;
void Check(bool ok, const std::string& label) {
    if (!ok) throw std::runtime_error(label);
    ++passed;
    std::cout << "[PASS] " << label << '\n';
}

void IdentityDeadlineTests() {
    Reset();
    HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Require(handle != nullptr, "create simulated handle");
    const auto ok = EraseIdentity::Read(handle, 5000, [](HANDLE) {
        return std::optional<MediaIdentity>{{4, 41}};
    });
    Check(ok == MediaIdentity{4, 41} && handle != INVALID_HANDLE_VALUE,
          "completed identity request keeps the locked handle available for cleanup");
    CloseHandle(handle);

    // This wait deliberately ignores CancelSynchronousIo. The ownership test
    // exercises the production timeout code without using a device handle.
    struct Gate {
        HANDLE resume = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::atomic<bool> handleValid{false};
        ~Gate() { CloseHandle(resume); CloseHandle(done); }
    };
    for (const bool cancel : {false, true}) {
        Reset();
        auto gate = std::make_shared<Gate>();
        handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        Require(handle && gate->resume && gate->done, "create blocking identity events");
        const auto start = GetTickCount64();
        const auto result = EraseIdentity::Read(handle, cancel ? 5000 : 100, [gate,cancel](HANDLE device) {
            if (cancel) Stop();
            WaitForSingleObject(gate->resume, 6000);
            gate->handleValid = SetEvent(device) != FALSE;
            SetEvent(gate->done);
            return std::optional<MediaIdentity>{{4, 42}};
        });
        const auto elapsed = GetTickCount64() - start;
        SetEvent(gate->resume);
        const bool finished = WaitForSingleObject(gate->done, 5000) == WAIT_OBJECT_0;
        Check(!result && elapsed < 3000 && handle == INVALID_HANDLE_VALUE && finished && gate->handleValid,
              cancel ? "cancelled identity query cannot race handle release or reuse" :
                       "timed-out identity query retains handle until I/O finishes");
    }
    Reset();
}

void SessionCountTests() {
    for (unsigned count : {0u, 2u, 257u}) {
        const auto label = "empty disc with " + std::to_string(count) + " sessions";
        Reset(); dev.status = 0x10; dev.sessions = count;
        Check(Run().status == 1 && !dev.confirmations && dev.commands.empty(),
              label + " rejected before erase");
        Reset(); dev.finalSessions = count;
        const auto result = Run();
        Check(result.status == EraseUnconfirmed && !result.has("verified blank") &&
              dev.commands.size() == 1 && dev.after == 1, label + " cannot verify completion");
    }
    for (int status : {0x15, 0x1e}) {
        for (unsigned count : {0u, 100u, 257u}) {
            Reset(); dev.status = status; dev.sessions = count;
            Check(Run().status == 1 && dev.commands.empty(),
                  "recorded CD rejects session count " + std::to_string(count) +
                  " for status " + std::to_string(status));
        }
        Reset(); dev.status = status; dev.sessions = 2;
        Check(Run().status == 0 && dev.commands.size() == 1,
              "multisession CD-RW can be erased for status " + std::to_string(status));
    }
    for (int status : {0x10, 0x1e}) {
        Reset("count-change"); dev.status = status;
        Check(Run().status == 1 && dev.released == 1 && dev.commands.empty(),
              "session count changed under lock for status " + std::to_string(status));
    }
    Reset(); dev.status = 0x10;
    OpticalDrive drive;
    drive.Open(L'D');
    for (unsigned count : {1u, 2u, 257u}) {
        dev.sessions = count;
        bool full = true, rw = true, blank = true;
        const bool valid = drive.CheckRewritableDisk(full, rw, true, &blank);
        const auto result = drive.BlankRewritableDisk(true);
        const bool expected = count == 1;
        Check(valid == expected && blank == expected && rw == expected && !full &&
              result == (expected ? EraseResult::AlreadyBlank : EraseResult::Failed) &&
              CanWriteAfterErase(result) == expected && dev.commands.empty(),
              "pre-write blank decision for session count " + std::to_string(count));
    }
}

void ProgressRejectionTests() {
    for (int asc : {0x20, 0x24}) {
        for (auto name : {"half-forever", "descriptor-half", "other-progress", "descriptor-busy"}) {
            Reset(name); dev.mode = 2; dev.rejectSense = BYTE(asc);
            const auto result = Run();
            Check(result.status == EraseUnconfirmed && dev.sense == 2 && !dev.after &&
                  dev.commands.size() == 1 && !result.has("verified blank"),
                  std::string(name) + " remains unconfirmed after REQUEST SENSE rejection " +
                  std::to_string(asc));
        }
        Reset("unsupported-from-start"); dev.rejectSense = BYTE(asc); dev.busy = 1;
        Check(Run().status == 0 && dev.tur == 2 && dev.after == 1,
              "unsupported progress still allows ready and blank verification " + std::to_string(asc));
    }
}

void DescriptorLengthTests() {
    constexpr int descriptors[][2] = {
        {0x00, 10}, {0x01, 10}, {0x02, 6}, {0x03, 2},
        {0x04, 2}, {0x05, 2}, {0x09, 12}, {0x0a, 6}
    };
    for (const auto& [type, required] : descriptors) {
        for (int length : {0, required - 1, required, required + 1}) {
            Reset(); dev.status = 0x10;
            dev.descriptorType = type;
            dev.descriptorLength = BYTE(length);
            const auto result = Run();
            const bool valid = length == required;
            Check(result.status == (valid ? 0 : EraseUnconfirmed) &&
                  dev.sense == (valid ? 2 : 1) && dev.after == (valid ? 1 : 0) &&
                  result.has("verified blank") == valid,
                  "Full erase busy descriptor type " + std::to_string(type) +
                  " additional length " + std::to_string(length));
        }
    }
    Reset(); dev.status = 0x10; dev.descriptorType = 0x80; dev.descriptorLength = 3;
    Check(Run().status == 0 && dev.sense == 2, "allow bounded vendor-specific descriptors");
}

void FollowupTests() {
    Reset("empty-track-nine"); dev.status = 0x10;
    Check(Run().status == 1 && dev.commands.empty(), "empty disc must start with track 1");
    Reset("bad-session-at-lock"); dev.status = 0x15;
    Check(Run().status == 1 && !dev.commands.size(), "repeat inspection rejects conflicting session");
    Reset("bad-final-track");
    Check(Run().status == EraseUnconfirmed, "inconsistent empty disc cannot confirm completion");
    Reset(); dev.status = 0x11;
    Check(Run().status == 0, "appendable CD with empty last session remains supported");

    for (auto name : {"half-forever","half-then-clear","descriptor-half","other-progress"}) {
        Reset(name); dev.mode = 2;
        const auto result = Run();
        const bool stuck = dev.Is("half-forever");
        Check(result.status == (stuck ? EraseUnconfirmed : 0) && dev.after == (stuck ? 0 : 1) &&
              dev.tur >= 2 && (dev.Is("other-progress") || result.has("50%")),
              std::string(name) + " prevents premature Full completion");
    }
    for (auto name : {"descriptor-short","descriptor-tail","descriptor-size"}) {
        Reset(name); dev.status = 0x10;
        Check(Run().status == EraseUnconfirmed && dev.sense == 1 && !dev.tur,
              std::string(name) + " malformed descriptor cannot establish activity");
    }
    for (auto name : {"descriptor-busy","busy-info","busy-config"}) {
        Reset(name); dev.status = 0x10;
        Check(Run().status == 0 && dev.tur == (dev.Is("descriptor-busy") ? 2 : 3),
              std::string(name) + " busy-to-ready verifies Full on an empty disc");
    }
    Reset("spin-info"); dev.status = 0x10;
    Check(Run().status == EraseUnconfirmed, "disc-info spin-up is not an erase");
    Reset("identity-stall");
    Check(Run().status == EraseUnconfirmed && dev.budget == 5000 && dev.now == 6000,
          "identity check has its own bounded wait");
    Reset("near-deadline");
    Check(Run().status == EraseUnconfirmed && dev.budget == 750 && dev.now == 300000,
          "identity wait never exceeds remaining polling deadline");
    Reset("identity-cancel");
    Check(Run().status == EraseUnconfirmed && dev.released == 1, "stopped identity verification is unconfirmed");

    for (auto name : {"unlock-failure","unlock-stop"}) {
        Reset(name);
        const auto result = Run();
        Check(result.status == EraseCleanupFailed && result.has("Erase verified") &&
              !result.has("verified blank for reuse") && dev.released == 1 &&
              !MenuOutcome::Completed(result.status), std::string(name) + " stops work after verified erase");
    }
    Reset("unlock-pending");
    Check(Run().status == EraseUnconfirmed && dev.released == 1, "cleanup cannot promote an uncertain erase");

    for (auto name : {"lost-ack","cancel-accepted","unlock-failure","cancel-confirm"}) {
        Reset(name);
        OpticalDrive drive;
        drive.Open(L'D');
        const auto result = drive.BlankRewritableDisk(true);
        const int expected = dev.Is("unlock-failure") ? EraseCleanupFailed :
                             dev.Is("cancel-confirm") ? 2 : EraseUnconfirmed;
        int status = 1;
        Check(!ContinueAfterErase(result, &status) && status == expected &&
              RecordingOutcome(StoppedByErase(result)) == expected &&
              MenuOutcome::Finish(status, true, g_interrupt.IsInterrupted(), 3) == expected &&
              (!dev.Is("unlock-failure") || !drive.GetDriveRef().IsOpen()),
              std::string(name) + " preserved by pre-write, recording and worker outcomes");
    }
    Reset();
    int failure = 1;
    Check(ContinueAfterErase(EraseResult::Verified, &failure) && failure == 1 &&
          ContinueAfterErase(EraseResult::AlreadyBlank, &failure) && failure == 1,
          "successful preparation does not mark the subsequent write successful");
    IdentityDeadlineTests();
}

void Tests() {
    SessionCountTests();
    ProgressRejectionTests();
    DescriptorLengthTests();
    FollowupTests();
    Reset("multi");
    dev.drives.push_back(L'G');
    Check(Run().status == 0 && dev.opened == L"G" && dev.picker.find("Blank") == std::string::npos &&
          dev.dialog.find("[G:] Sim CD Writer") != std::string::npos &&
          dev.dialog.find("Quick") != std::string::npos && dev.dialog.find("remain") != std::string::npos &&
          dev.commands == std::vector<int>{0x11}, "only the selected writer is opened and confirmed");
    Reset();
    dev.drives.push_back(L'G'); dev.select = 0;
    Check(Run().status == 2 && dev.opened.empty(), "cancel picker");
    Reset(); dev.drives.clear();
    Check(Run().status == 1 && dev.opened.empty(), "no drives");
    Reset(); dev.mode = 0;
    Check(Run().status == 2 && !dev.confirmations && dev.commands.empty(), "cancel mode");
    for (int mode : {1, 2}) {
        Reset(); dev.mode = mode; dev.confirm = false;
        Check(Run().status == 2 && dev.commands.empty() && !dev.locked && dev.confirmations == 1,
              "decline final confirmation for mode " + std::to_string(mode));
    }
    Reset(); dev.mode = 2; dev.status = 0x15;
    Check(Run().status == 0 && dev.commands == std::vector<int>{0x10} &&
        dev.dialog.find("Full erase") != std::string::npos && dev.menu.find("Quick") != std::string::npos &&
        dev.menu.find("Full") != std::string::npos, "explicit full erase on appendable CD-RW");

    for (int profile : {0, 8, 9, 0x13, 0x14, 0x1a, 0x43, 0xff}) {
        Reset(); dev.profile = profile;
        Check(Run().status == 1 && !dev.info && !dev.extra && dev.commands.empty(),
            "reject wrong current profile " + std::to_string(profile));
    }
    for (auto name : {"open-fail", "name-fail", "no-id", "lock-fail", "config-short",
            "config-length", "config-failed", "info-failed", "no-disc", "attention", "deferred-read",
            "bad-start-length", "short-start", "swap-mode", "swap-confirm", "swap-lock", "reopen",
            "swap-before", "status-change", "profile-change", "simulate-confirm"}) {
        Reset(name);
        Check(Run().status == 1 && dev.commands.empty() && !dev.extra, name);
    }
    for (int status : {2, 0x13, 0x1c, 0x32, 0x1d, 0x19, 0x1a, 0x12, 0x16}) {
        Reset(); dev.status = status;
        Check(Run().status == 1 && dev.commands.empty(), "reject inconsistent status " + std::to_string(status));
    }
    for (auto name : {"stop-lock", "cancel-confirm"}) {
        Reset(name);
        Check(Run().status == 2 && dev.commands.empty(), name);
    }
    for (auto value : {L"1", L"10000000", L"01", L"enabled!", L"0bad", L""}) {
        Reset();
        Require(SetEnvironmentVariableW(L"OPTISCAN_SIMULATE_WRITE", value) != 0, "simulation setup");
        Check(Run().status == 1 && dev.commands.empty() && dev.opened.empty(), "fail closed on simulation");
    }
    Reset(); SetEnvironmentVariableW(L"OPTISCAN_SIMULATE_WRITE", L"0");
    Check(Run().status == 0 && dev.commands.size() == 1, "explicit simulation off");

    for (auto name : {"empty", "damaged"}) {
        Reset(name); if (dev.Is("empty")) dev.status = 0x10;
        dev.special = false;
        Check(Run().status == 2 && dev.defaultNo && !dev.confirmations && dev.commands.empty(),
              std::string(name) + " leaves disc alone by default");
        Reset(name); if (dev.Is("empty")) dev.status = 0x10;
        dev.busy = 1;
        Check(Run().status == 0 && dev.extra == 1 && dev.defaultNo && !dev.modes &&
            dev.commands == std::vector<int>{0x10} && dev.tur == 2, std::string(name) + " explicit Full");
        Reset(name); if (dev.Is("empty")) dev.status = 0x10;
        Check(Run().status == EraseUnconfirmed, std::string(name) + " requires evidence of operation");
    }
    Reset("spinup"); dev.status = 0x10;
    Check(Run().status == EraseUnconfirmed, "spin-up cannot prove a Full erase ran");
    for (auto name : {"protected", "rejected", "lost-ack", "changed"}) {
        Reset(name);
        const auto result = Run();
        Check(result.status == (dev.Is("protected") || dev.Is("rejected") ? 1 : EraseUnconfirmed) &&
              dev.commands.size() == 1 && !dev.tur && result.has("BLANK"), name);
    }
    for (auto name : {"cancel-accepted", "cancel-sense", "cancel-tur", "max-busy", "max-recorded",
             "bad-sense", "short-sense", "field", "deferred", "sense-error", "hardware", "lost-media",
             "lost-id", "swap-end", "non-rw-end", "end-fail", "short-end", "zero-end", "end-length",
             "profile-end", "recorded", "slow"}) {
        Reset(name);
        const auto result = Run();
        Check(result.status == EraseUnconfirmed && !result.has("verified blank") && dev.commands.size() == 1,
              name);
        if (dev.Is("hardware") || dev.Is("lost-media"))
            Check(dev.tur == 1 && !result.has("99%"), "terminal fault stops polling");
        if (dev.Is("recorded") || dev.Is("slow"))
            Check(dev.now <= 300000 && !result.has("%") && result.has("elapsed"),
                  "monotonic deadline and no fabricated percentage");
    }
    Reset("progress");
    auto progress = Run();
    Check(progress.status == 0 && dev.tur == 2 && progress.has("99%") && !progress.has("100%"),
          "maximum progress cannot complete an erase until activity clears");
    Reset("end-cancel");
    Check(Run().status == 0 && g_interrupt.IsInterrupted(), "preserve verified completion on late stop");
    Reset(); dev.mode = 2; dev.busy = 701;
    Check(Run().status == 0 && dev.now > 600000, "full erase can take longer than ten minutes");

    Reset();
    OpticalDrive drive;
    drive.Open(L'D');
    constexpr DWORD capacity = 74 * 60 * 75 - 150;
    auto prepare = [&](DWORD sectors) {
        return CdRwErase::PrepareForWrite(drive.GetDriveRef(), sectors, {Now, Advance});
    };
    for (const auto* fault : {"atip-short", "atip-truncated", "atip-length", "atip-time", "atip-failed",
                              "atip-swap", "atip-bad-bcd", "damaged"}) {
        Reset(fault);
        Check(prepare(1000) == EraseResult::Failed && !dev.confirmations && !dev.modes &&
              dev.commands.empty(), fault);
    }
    for (const auto* encoding : {"atip-bcd", "atip-binary"}) {
        Reset(encoding);
        Check(prepare(capacity + 1) == EraseResult::Failed && !dev.confirmations && !dev.modes &&
              dev.commands.empty(), "one sector too large stops before erase selection");
        Reset(encoding);
        dev.status = 0x11; // recorded, appendable
        Check(prepare(capacity) == EraseResult::Verified && dev.modes == 1 && dev.confirmations == 1 &&
              dev.commands.size() == 1, "exact fit on a recorded CD-RW still requires explicit erase");
    }
    Reset("swap-mode");
    Check(prepare(1000) == EraseResult::Failed && dev.commands.empty(), "capacity bound to chosen medium");
    Reset();
    bool full = true, rw = true, blank = false;
    dev.profile = 9; dev.status = 0;
    Check(drive.CheckRewritableDisk(full, rw, true, &blank) && blank && !full && !rw, "blank CD-R still writable");
    dev.profile = 0x14;
    Check(!drive.CheckRewritableDisk(full, rw, true, &blank) && !blank && !full && !rw &&
        drive.BlankRewritableDisk(true) == EraseResult::Failed && dev.commands.empty(), "shared helpers refuse DVD-RW");
    Reset(); dev.confirm = false;
    Check(drive.BlankRewritableDisk(true) == EraseResult::Cancelled && dev.confirmations == 1 && dev.commands.empty(),
        "writing callers cannot bypass confirmation");
    Reset("damaged");
    Check(drive.BlankRewritableDisk(false) == EraseResult::Failed && !dev.extra && dev.commands.empty(),
        "manual recovery unavailable to writing callers");
}
}
int main() {
    try {
        Tests();
        std::cout << passed << " erase checks passed\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "[FAIL] " << dev.fault << " " << ex.what() << '\n';
        return 1;
    }
}
