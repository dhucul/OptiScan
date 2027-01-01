// Exercise item 34's real prompt, offset discovery, PureRead guard and burst
// engine. The transport, online services and verifier are deterministic fakes.
#define NOMINMAX
#include "MainMenu.h"
#include "AccurateRip.h"
#include "DriveOffsetDatabase.h"
#include "GuiInput.h"
#include "OffsetCalibration.h"
#include "PioneerVendor.h"
#include <cstring>
#include <iostream>
#include <sstream>
#include <stdexcept>

namespace {
enum class Fault {
    None, NoLock, DifferentTOC, DialogTOC, NewCounter, LostCounter, Swap, Attention, SwapInBurst,
    Inquiry, BlankVendor, PioneerInquiry, ShortSupport, ShortRealTime, LostReply,
    RestorePure, CancelOffset, CancelCalibration, OffsetAttention, CancelPregap, RejectSpeed, NoSpeed,
    MissingWrite, RestoreSpeed, CancelCleanup, CancelVerify, Mismatch, Inconclusive,
    NoReferences, ReadError
};
struct Device {
    Fault fault = Fault::None;
    DiscInfo toc;
    std::optional<MediaIdentity> identity;
    int depth = 0, prompts = 0, tocReads = 0, lookups = 0, verifies = 0, trackInfo = 0;
    int dataReads = 0, speedRequests = 0, restores = 0, modeWrites = 0;
    bool pioneer = false, pure = true, realTime = true, locked = true, protectedRead = true;
    WORD read = 4234, write = 3520;
    std::vector<DWORD> audio;
    std::vector<TrackInfo> lookupTracks, verifyTracks;
    size_t verifiedSectors = 0;
} dev;

DiscInfo Enhanced() {
    DiscInfo disc;
    disc.sessionCount = 2;
    disc.mediaIdentity = MediaIdentity{1, 1};
    disc.leadOutLBA = 40;
    disc.audioLeadOutLBA = 10;
    TrackInfo a, b;
    a.trackNumber = 1;
    a.endLBA = 9;
    b.trackNumber = 2;
    b.startLBA = b.pregapLBA = 30;
    b.endLBA = 39;
    b.isAudio = false;
    b.session = 2;
    disc.tracks = {a, b};
    return disc;
}

struct Result {
    int status;
    bool hasTOC;
    DiscInfo disc;
    std::string log;
    bool shows(const char* text) const { return log.find(text) != std::string::npos; }
};

Result Run(Fault fault = Fault::None, DiscInfo disc = Enhanced(), bool pioneer = false) {
    dev = {};
    dev.toc = disc;
    dev.fault = fault;
    dev.pioneer = pioneer;
    dev.identity = disc.mediaIdentity;
    g_interrupt.SetInterrupted(false);
    OpticalDrive drive;
    bool valid = true;
    std::ostringstream log;
    auto* out = std::cout.rdbuf(log.rdbuf());
    auto* err = std::cerr.rdbuf(log.rdbuf());
    const int status = DispatchDiscCheck(drive, disc, valid);
    std::cout.rdbuf(out);
    std::cerr.rdbuf(err);
    if (dev.depth != 0) throw std::runtime_error("tray lock leaked");
    if (status != 0 && log.str().find("CD VERIFIED against") != std::string::npos)
        throw std::runtime_error("premature success announcement");
    return {status, valid, std::move(disc), log.str()};
}

int failures = 0;
void Check(bool ok, const char* name) {
    if (!ok) ++failures;
    std::cout << (ok ? "[PASS] " : "[FAIL] ") << name << "\n";
}
}

bool AccurateRip::Lookup(DiscInfo& disc, std::vector<AccurateRipPressing>& records) {
    ++dev.lookups;
    dev.locked &= dev.depth > 0;
    dev.lookupTracks = disc.tracks;
    if (dev.fault == Fault::NoReferences) return false;
    records.emplace_back();
    return true;
}
AccurateRipVerificationResult AccurateRip::VerifyCRCs(const DiscInfo& disc,
    const std::vector<AccurateRipPressing>& records) {
    ++dev.verifies;
    dev.locked &= dev.depth > 0;
    dev.verifyTracks = disc.tracks;
    dev.verifiedSectors = disc.rawSectors.size();
    if (dev.fault == Fault::CancelVerify) g_interrupt.SetInterrupted(true);
    if (dev.fault == Fault::Mismatch) return AccurateRipVerificationResult::Mismatch;
    if (dev.fault == Fault::Inconclusive || records.empty())
        return AccurateRipVerificationResult::Inconclusive;
    return AccurateRipVerificationResult::Verified;
}
int GuiInput::PromptInt(const char*, const char*, int, int, int, bool* ok) {
    ++dev.prompts;
    dev.locked &= dev.depth > 0;
    *ok = dev.fault != Fault::CancelOffset;
    if (dev.fault == Fault::NewCounter || dev.fault == Fault::Swap) dev.identity = MediaIdentity{1, 2};
    if (dev.fault == Fault::LostCounter) dev.identity.reset();
    if (dev.fault == Fault::DialogTOC) ++dev.toc.tracks[1].startLBA;
    return dev.fault == Fault::CancelCalibration || dev.fault == Fault::OffsetAttention ||
        dev.fault == Fault::CancelPregap ? 1 : 3;
}
bool OpticalDrive::ReadFullTOC(DiscInfo& disc) {
    dev.locked &= dev.depth > 0;
    ++dev.tocReads;
    disc = dev.toc;
    if (dev.fault == Fault::DifferentTOC) ++disc.tracks[1].startLBA;
    return true;
}
void ScsiDrive::Close() {}
bool ScsiDrive::PreventMediumRemoval(bool acquire) {
    dev.depth += acquire ? 1 : -1;
    return dev.fault != Fault::NoLock;
}
std::optional<MediaIdentity> ScsiDrive::ReadMediaIdentity() const { return dev.identity; }
bool ScsiDrive::TestUnitReady() { return true; }
bool ScsiDrive::GetDriveInfo(std::string& vendor, std::string& model) {
    vendor = dev.pioneer ? "PIONEER" : "OTHER";
    if (dev.fault == Fault::BlankVendor) vendor = "  ";
    model = "Simulated writer";
    return dev.fault != Fault::Inquiry;
}
bool ScsiDrive::ReadDriveMetadata(DriveCapabilities& caps) {
    return GetDriveInfo(caps.vendor, caps.model);
}
bool ScsiDrive::IsPioneer() { return dev.pioneer && dev.fault != Fault::PioneerInquiry; }
bool ScsiDrive::SendSCSIWithSense(void* command, BYTE, void* out, DWORD n, BYTE*, BYTE*, BYTE*,
    bool in, DWORD, DWORD* count) {
    if (!in || !count || n < 57 || static_cast<BYTE*>(command)[2] != PioneerBufId::Capabilities)
        return false;
    auto p = static_cast<BYTE*>(out);
    std::memset(p, 0, n);
    *count = dev.fault == Fault::ShortSupport ? 3 : dev.fault == Fault::ShortRealTime ? 10 : n;
    p[2] = 1;
    if (*count >= 10) { p[4] = dev.pure; p[5] = 8; p[9] = 1; }
    if (*count >= 30) { p[28] = dev.realTime; p[29] = 1; }
    return true;
}
bool ScsiDrive::SendSCSI(void* command, BYTE, void* buffer, DWORD size, bool in, DWORD) {
    auto p = static_cast<BYTE*>(buffer);
    if (in || size < 7 || static_cast<BYTE*>(command)[2] != PioneerBufId::FeatureSet ||
        p[0] != PioneerCmdId::PureRead || p[5]) return false;
    ++dev.modeWrites;
    if (p[2] && dev.fault == Fault::RestorePure) return false;
    dev.pure = p[2] != 0;
    dev.realTime = p[6] != 0;
    return dev.fault != Fault::LostReply;
}
bool ScsiDrive::SendSCSIWithDetails(void*, BYTE, void*, DWORD, ScsiCommandSense&, bool, DWORD, DWORD*) {
    return false;
}
bool ScsiDrive::SetCdSpeedPioneer(int, BYTE, bool, int) { return false; }
ScsiDrive::SpeedSnapshot ScsiDrive::CaptureInspectionSpeeds(DriveCapabilities&) {
    return {1, dev.read, dev.fault == Fault::MissingWrite ? WORD{} : dev.write, true};
}
bool ScsiDrive::RequestInspectionSpeed(const SpeedSnapshot& saved, WORD read) {
    ++dev.speedRequests;
    if (dev.fault == Fault::Attention && m_balanceReads) m_balanceReads->mediumChanged = true;
    if (dev.fault == Fault::RejectSpeed) return false;
    dev.read = read == CD_SPEED_1X ? 706 : read;
    dev.write = saved.write;
    return true;
}
bool ScsiDrive::VerifyInspectionSpeeds(const SpeedSnapshot& saved, DriveCapabilities&) {
    ++dev.restores;
    if (dev.fault == Fault::CancelCleanup) g_interrupt.SetInterrupted(true);
    if (dev.fault == Fault::RestoreSpeed) return false;
    dev.read = saved.read;
    dev.write = saved.write;
    return true;
}
bool ScsiDrive::GetActualSpeed(WORD& read, WORD& write) {
    read = dev.read;
    write = dev.write;
    return dev.fault != Fault::NoSpeed;
}
void ScsiDrive::SetSpeed(int, int) { throw std::runtime_error("unexpected legacy speed change"); }
int ScsiDrive::GetLowestHonoredSpeed(bool) { throw std::runtime_error("legacy speed probe"); }
bool ScsiDrive::CheckC2Support() { return false; }
bool ScsiDrive::SupportsHideCDRMedia() { return false; }
bool ScsiDrive::IsPlextor() { return false; }
bool ScsiDrive::GetModePage2A(std::vector<BYTE>&) { return false; }
DriveOffsetDatabase& DriveOffsetDatabase::Instance() { static DriveOffsetDatabase db; return db; }
bool DriveOffsetDatabase::Load() { return true; }
bool DriveOffsetDatabase::Lookup(const std::string&, const std::string&, DriveOffsetInfo&) const {
    return false;
}
bool ScsiDrive::DetectCapabilities(DriveCapabilities& caps) {
    if (dev.fault == Fault::OffsetAttention && m_balanceReads) m_balanceReads->mediumChanged = true;
    caps.mediaPresent = true;
    return true;
}
CalibrationResult OffsetCalibration::QuickCalibrate(std::function<void(int,const std::string&)>) {
    if (dev.fault == Fault::CancelCalibration) g_interrupt.SetInterrupted(true);
    return {};
}
bool ScsiDrive::ReadTrackInfo(int, DWORD& start, DWORD&, bool& audio, int&, int&) {
    ++dev.trackInfo;
    start = 200;
    audio = true;
    return true;
}
bool ScsiDrive::SeekToLBA(DWORD) { return false; }
bool ScsiDrive::ReadSector(DWORD, BYTE*, BYTE*) { return false; }
bool ScsiDrive::ReadDataSector(DWORD, BYTE*) { ++dev.dataReads; return false; }
bool ScsiDrive::ReadDataSectorWithSubchannel(DWORD, BYTE*, BYTE*) { ++dev.dataReads; return false; }
bool ScsiDrive::ReadSectorAudioOnly(DWORD at, BYTE* data, C2ReadTrace*) {
    dev.audio.push_back(at);
    dev.locked &= dev.depth > 0;
    dev.protectedRead &= (!dev.pioneer || (!dev.pure && !dev.realTime)) && dev.write == 3520;
    if (dev.fault == Fault::CancelPregap) g_interrupt.SetInterrupted(true);
    if (dev.fault == Fault::SwapInBurst) dev.identity = MediaIdentity{1, 2};
    std::memset(data, 1, AUDIO_SECTOR_SIZE);
    return dev.fault != Fault::ReadError;
}
bool ScsiDrive::ReadSectorsAudioOnly(DWORD at, DWORD n, BYTE* data) {
    for (DWORD i = 0; i < n; ++i)
        if (!ReadSectorAudioOnly(at + i, data + i * AUDIO_SECTOR_SIZE)) return false;
    return true;
}
bool ScsiDrive::ReadSectorsAudioOnly(DWORD at, DWORD n, BYTE* data, C2ReadTrace*) {
    return ReadSectorsAudioOnly(at, n, data);
}

int main() {
    auto r = Run();
    Check(!r.status && dev.locked && dev.lookupTracks.size() == 2 &&
        dev.audio.size() == 10 && dev.audio.back() == 9 && !dev.dataReads &&
        dev.verifies == 1 && dev.verifiedSectors == 10 && r.shows("CD VERIFIED against"),
        "enhanced CD lookup retains data session, capture ends at session 1 lead-out");
    Check(dev.protectedRead && dev.read == 4234 && dev.write == 3520 &&
        dev.speedRequests == 2 && dev.restores == 1 && r.shows("706 KB/s"),
        "clamped speed is measured, write speed is preserved, both speeds are restored");
    auto disc = Enhanced();
    disc.tracks[1].session = 1;
    disc.tracks[0].endLBA = 29;
    disc.audioLeadOutLBA = disc.leadOutLBA;
    r = Run(Fault::None, disc);
    Check(r.status == 1 && !dev.lookups && dev.audio.empty() && !dev.dataReads,
        "missing full TOC cannot collapse both sessions into session 1");
    disc.tracks[1].session = 2;
    r = Run(Fault::None, disc);
    Check(r.status == 1 && !dev.prompts && dev.audio.empty() && !dev.lookups,
        "missing A2 does not read the intersession gap");
    disc = Enhanced();
    disc.tracks[0].isAudio = false;
    disc.tracks[1].isAudio = true;
    r = Run(Fault::None, disc);
    Check(r.status == 1 && !dev.prompts && !dev.lookups && dev.audio.empty() && !dev.dataReads,
        "later-session audio cannot qualify a data-only first session");
    disc = Enhanced();
    disc.sessionCount = disc.tracks[1].session = 1;
    disc.audioLeadOutLBA = disc.leadOutLBA;
    disc.tracks[0].endLBA = 29;
    disc.tracks[0].isAudio = false;
    disc.tracks[1].isAudio = true;
    r = Run(Fault::None, disc);
    Check(!r.status && dev.lookupTracks.size() == 2 && dev.verifyTracks.size() == 1 &&
        dev.verifyTracks.front().trackNumber == 2 && !dev.audio.empty() && dev.audio.front() == 30 &&
        dev.verifiedSectors == 10 && !dev.dataReads && r.disc.tracks.size() == 2,
        "unreadable leading data track is skipped without renumbering audio or modifying the source");
    disc.tracks[0].isAudio = true;
    disc.tracks[1].isAudio = false;
    r = Run(Fault::Inconclusive, disc);
    Check(r.status == 1 && !dev.dataReads && dev.verifiedSectors == 30 &&
        r.shows("inconclusive") && r.disc.audioLeadOutLBA == 40,
        "trailing data is skipped and the verifier's inconclusive verdict stands");
    disc.tracks[1].isAudio = true;
    disc.tracks[1].pregapLBA = 27;
    disc.tracks[0].endLBA = 26;
    disc.accurateRipLookupAttempted = true;
    disc.accurateRipPressings.emplace_back();
    r = Run(Fault::None, disc);
    Check(!r.status && !dev.lookups && dev.verifiedSectors == 40 && !dev.tocReads,
        "confirmed scan reuses references and includes the scanned pregap exactly once");

    disc = Enhanced();
    disc.mediaIdentity.reset();
    r = Run(Fault::None, disc);
    Check(!r.status && dev.locked && dev.tocReads == 2 && dev.prompts == 1,
        "counterless drive confirms the TOC under lock before offset selection");
    r = Run(Fault::NoLock, disc);
    Check(r.status == 1 && !r.hasTOC && !dev.lookups && dev.audio.empty(),
        "a rejected tray lock cannot protect a counterless drive");
    r = Run(Fault::DifferentTOC, disc);
    Check(r.status == 1 && !r.hasTOC && r.disc.tracks.empty() && !dev.lookups,
        "counterless replacement before locking invalidates the cached TOC");
    r = Run(Fault::DialogTOC, disc);
    Check(r.status == 1 && !r.hasTOC && dev.prompts == 1 && dev.audio.empty(),
        "changed TOC during offset dialog stops a counterless read even after successful locking");
    r = Run(Fault::NewCounter, disc);
    Check(r.status == 1 && !r.hasTOC && dev.locked && dev.prompts == 1 && dev.audio.empty(),
        "a generation appearing in the offset dialog cannot certify earlier metadata");
    for (Fault f : {Fault::Swap, Fault::LostCounter}) {
        r = Run(f);
        Check(r.status == 1 && !r.hasTOC && dev.audio.empty() && !dev.verifies,
            f == Fault::Swap ? "disc swap during offset selection" : "counter lost during offset selection");
    }
    r = Run(Fault::Attention, disc);
    Check(r.status == 1 && !r.hasTOC && dev.audio.empty() && dev.restores == 1,
        "unit attention on a speed command prevents a counterless read");
    r = Run(Fault::SwapInBurst);
    Check(r.status == 1 && !r.hasTOC && !dev.verifies && dev.restores == 1,
        "a disc change during the burst discards partial audio and restores speeds");

    for (Fault f : {Fault::Inquiry, Fault::BlankVendor, Fault::PioneerInquiry}) {
        r = Run(f, Enhanced(), true);
        Check(r.status == 1 && dev.audio.empty() && !dev.prompts && !dev.modeWrites,
            f == Fault::Inquiry ? "failed drive inquiry" :
            f == Fault::BlankVendor ? "blank vendor" : "failed secondary Pioneer identification");
    }
    for (Fault f : {Fault::ShortSupport, Fault::ShortRealTime}) {
        r = Run(f, Enhanced(), true);
        Check(r.status == 1 && !dev.prompts && dev.audio.empty() && !dev.modeWrites,
            f == Fault::ShortSupport ? "short capability response cannot imply unsupported PureRead" :
            "short status response cannot imply Real-Time PureRead is off");
    }
    r = Run(Fault::None, Enhanced(), true);
    Check(!r.status && dev.protectedRead && dev.pure && dev.realTime && dev.modeWrites == 2,
        "both Pioneer settings are off during capture and restored afterwards");
    r = Run(Fault::LostReply, Enhanced(), true);
    Check(r.status == 1 && dev.audio.empty() && dev.pure && dev.realTime && dev.modeWrites == 2 &&
        !r.shows("Could not restore Pioneer"), "lost acknowledgement after disable still rolls back by readback");
    r = Run(Fault::RestorePure, Enhanced(), true);
    Check(r.status == 1 && dev.verifies && dev.restores && r.shows("Could not restore Pioneer"),
        "failed PureRead restore prevents publication of success");

    r = Run(Fault::CancelOffset, Enhanced(), true);
    Check(r.status == 2 && dev.audio.empty() && dev.pure && dev.realTime && !dev.speedRequests,
        "cancelled prompt restores PureRead without changing writer speed");
    r = Run(Fault::CancelCalibration);
    Check(r.status == 2 && !dev.trackInfo && dev.audio.empty() && !r.shows("Using offset"),
        "cancelled automatic calibration never enters the pregap fallback");
    r = Run(Fault::OffsetAttention);
    Check(r.status == 1 && !r.hasTOC && dev.audio.empty() && !dev.trackInfo && !dev.verifies,
        "media change during automatic offset discovery invalidates the prescan");
    r = Run(Fault::CancelPregap);
    Check(r.status == 2 && dev.trackInfo == 1 && dev.audio.size() == 1 && !dev.verifies,
        "cancellation inside pregap discovery stops the remaining sector reads");
    r = Run(Fault::RejectSpeed);
    Check(!r.status && r.shows("did not confirm") && r.shows("4234 KB/s") && !r.shows("BURST MODE - 1x") &&
        dev.speedRequests == 1 && dev.restores == 1, "rejected request reports only the observed read speed");
    r = Run(Fault::NoSpeed);
    Check(!r.status && r.shows("Actual read speed unavailable") && !r.shows("Observed read speed"),
        "missing speed readback is never printed as an achieved target");
    r = Run(Fault::MissingWrite);
    Check(!r.status && !dev.speedRequests && dev.protectedRead && !dev.restores,
        "no speed mutation when writer speed cannot be saved");
    r = Run(Fault::RestoreSpeed, Enhanced(), true);
    Check(r.status == 1 && dev.verifies && dev.pure && dev.realTime && r.shows("Could not restore the original"),
        "failed speed verification still restores PureRead and withholds success");
    r = Run(Fault::CancelVerify);
    Check(r.status == 2 && dev.verifies && dev.restores,
        "cancellation during verification prevents success");
    r = Run(Fault::CancelCleanup);
    Check(!r.status && g_interrupt.IsInterrupted() && r.shows("CD VERIFIED against") &&
        MenuOutcome::StepOutcome(34, r.status, true) == 0 && MenuOutcome::StepOutcome(34, 1, true) == 2,
        "stop during cleanup preserves completed verification and stays pending for queued work");
    r = Run(Fault::ReadError);
    Check(r.status == 1 && !dev.verifies && dev.restores, "unreadable audio aborts before verification");
    r = Run(Fault::NoReferences);
    Check(r.status == 1 && !dev.prompts && dev.audio.empty() && !dev.verifies,
        "missing references stop before capture");
    r = Run(Fault::Mismatch);
    Check(r.status == 1 && r.shows("did not match") && r.shows("Further testing recommended") &&
        !r.shows("Replacement disc recommended"), "a checksum mismatch alone recommends testing, not replacement");
    return failures ? 1 : 0;
}
