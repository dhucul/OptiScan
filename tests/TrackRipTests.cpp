// Exercise the actual menu 2 workflow, physical read engines, PCM files,
// transactions and manifests without opening an optical device.
#define NOMINMAX
#include "TrackRipWorkflow.h"
#include "TrackRipPlan.h"
#include "GuiInput.h"
#include "PioneerVendor.h"
#include "MainMenu.h"
#include "AudioFileSource.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>

namespace fs = std::filesystem;
namespace {
struct Device {
    fs::path folder;
    std::string pick = "1";
    int mode = 2, verify = 2, offset = 0, policy = 2;
    int pass = 0, preparations = 0, prompts = 0, speed = 0, standard = 0;
    int bad = -1, failPreparation = -1, cancel = -1;
    bool retry = false, detected = true, buffer = true, approved = false;
    bool pioneer = false, wrongMode = false, fragile = false, monitoring = false;
    bool realTime = false, flac = false, cancelFolder = false, changeStaged = false, writeDenied = false, renameDenied = false;
    PioneerSpeedMode quiet = PioneerSpeedMode::Performance;
    PureReadMode pure = PureReadMode::Master;
    std::set<DWORD> reads;
    std::vector<int> speeds;
    std::string prompt;
} dev;
int passed = 0, failed = 0;
void Check(bool ok, const char* description) {
    if (ok) ++passed;
    else { ++failed; std::cerr << "FAIL " << description << "\n"; }
}
void Put(const fs::path& path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
}
std::string Get(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), {}};
}
bool Has(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}
fs::path Wav(int n = 1) { return dev.folder / ("Track 0" + std::to_string(n) + ".wav"); }
fs::path Manifest() { return dev.folder / "OptiScan_tracks.manifest.json"; }
fs::path Report() { return dev.folder / "PioneerPureRead.log"; }
DiscInfo Layout() {
    DiscInfo disc;
    disc.leadOutLBA = 600;
    disc.mediaIdentity = MediaIdentity{1, 1};
    disc.driveOffset = -42;
    disc.enableCacheDefeat = true;
    disc.rawSectors = {{77}};
    // A two-sector INDEX 00 follows track 1. The long final track
    // provides actual disjoint space to evict the fake drive's 4 KiB cache.
    for (int n = 1; n <= 3; ++n) {
        TrackInfo track;
        track.trackNumber = n;
        track.startLBA = n == 1 ? 0 : n == 2 ? 6 : 10;
        track.pregapLBA = n == 2 ? 4 : track.startLBA;
        track.endLBA = n == 3 ? 599 : track.startLBA + 3;
        disc.tracks.push_back(track);
    }
    return disc;
}
bool Run(DiscInfo& disc) {
    OpticalDrive drive;
    const bool ok = RunTrackRipWorkflow(drive, disc, L"");
    Check(disc.pregapMode == PregapMode::Include && disc.includeSubchannel &&
        disc.driveOffset == -42 && disc.enableCacheDefeat && disc.rawSectors[0][0] == 77,
        "shared disc state is preserved");
    Check(dev.speed == 0 && dev.pure == PureReadMode::Master && !dev.realTime && !dev.fragile &&
        dev.quiet == PioneerSpeedMode::Performance, "all extraction settings restored");
    bool staged = false;
    for (const auto& file : fs::directory_iterator(dev.folder))
        if (file.path().filename().wstring().starts_with(L".optiscan-stage-")) staged = true;
    Check(!staged, "no abandoned staging");
    return ok;
}
bool Run() { auto disc = Layout(); return Run(disc); }
}

bool GuiInput::PromptYesNo(const char*, const char* message, bool defaultNo) {
    ++dev.prompts;
    dev.prompt = message;
    Check(defaultNo, "replacement defaults to No");
    if (dev.changeStaged) {
        for (const auto& file : fs::recursive_directory_iterator(dev.folder)) {
            if (file.path().filename() != Wav().filename() || file.path() == Wav()) continue;
            std::ofstream writer(file.path(), std::ios::binary | std::ios::trunc);
            dev.writeDenied = !writer;
            if (writer) writer << "changed";
            writer.close();
            dev.renameDenied = !MoveFileW(file.path().c_str(), (dev.folder / "moved.wav").c_str());
        }
    }
    return dev.approved;
}
int GuiInput::PromptInt(const char* title, const char*, int, int, int fallback, bool* ok) {
    *ok = true;
    std::string name(title);
    if (name == "Track Selection") return dev.pick.empty() ? 1 : 2;
    if (name == "Output Format") return dev.flac ? 2 : 1;
    if (name == "Rip Mode") return dev.mode;
    if (name == "Verification") return dev.verify;
    if (name == "Pioneer PureRead Mode") return 2;
    return fallback;
}
std::wstring GuiInput::PromptForFolder(const wchar_t*, const std::wstring&) {
    return dev.cancelFolder ? L"" : dev.folder.wstring();
}
std::string GuiInput::PromptString(const char*, const char*, const std::string&, bool* ok) {
    if (ok) *ok = true;
    return dev.pick;
}
bool OpticalDrive::RunPreflightChecks(DiscInfo&, std::vector<std::string>&) { return true; }
int OpticalDrive::SelectSpeed() {
    if (dev.pioneer) dev.quiet = PioneerSpeedMode::Default;
    GetDriveRef().SetSpeed(1);
    return 1;
}
int OpticalDrive::SelectErrorHandling(bool) { return dev.policy; }
int OpticalDrive::SelectOffset(bool* ok) { *ok = true; return dev.offset; }
bool OpticalDrive::DetectDriveCapabilities(DriveCapabilities& caps) {
    caps.supportsAccurateStream = true;
    caps.supportsC2ErrorReporting = false;
    return dev.detected;
}
SecureRipConfig OpticalDrive::GetSecureRipConfig(SecureRipMode mode) {
    if (mode == SecureRipMode::Standard) ++dev.standard;
    SecureRipConfig config;
    config.mode = mode;
    config.minPasses = 3;
    config.maxPasses = 6;
    config.requiredMatches = 2;
    config.maxSpeed = 4;
    return config;
}
bool OpticalDrive::CheckDiskSpace(const std::wstring&, DWORD) { return true; }
bool ScsiDrive::IsPioneer() { return dev.pioneer; }
bool ScsiDrive::SetCdSpeedPioneer(int, BYTE mode, bool persist, int) {
    dev.quiet = static_cast<PioneerSpeedMode>(mode);
    return !persist;
}
bool ScsiDrive::SendSCSIWithDetails(void*, BYTE, void*, DWORD, ScsiCommandSense&, bool, DWORD, DWORD*) {
    throw std::runtime_error("unexpected diagnostic");
}
bool ScsiDrive::SendSCSIWithSense(void* cmd, BYTE length, void* buffer, DWORD size,
    BYTE*, BYTE*, BYTE*, bool in, DWORD timeout, DWORD* transferred) {
    const bool ok = SendSCSI(cmd, length, buffer, size, in, timeout);
    if (transferred) *transferred = ok ? size : 0;
    return ok;
}
bool ScsiDrive::SendSCSI(void* command, BYTE, void* buffer, DWORD size, bool in, DWORD) {
    auto cdb = static_cast<BYTE*>(command);
    auto bytes = static_cast<BYTE*>(buffer);
    if (in) std::memset(buffer, 0, size);
    if (cdb[2] == PioneerBufId::Capabilities && in && size > 56) {
        bytes[2] = static_cast<BYTE>(dev.quiet);
        bytes[4] = dev.pure != PureReadMode::Off;
        bytes[5] = dev.pure == PureReadMode::Perfect ? 254 : 8;
        bytes[9] = bytes[45] = bytes[55] = 1;
        bytes[28] = dev.realTime;
        bytes[29] = dev.monitoring;
        bytes[56] = dev.fragile;
        return true;
    }
    if (cdb[2] == PioneerBufId::RealTimePureRead) {
        if (in && size >= 8) bytes[7] = BYTE(dev.pass * 4);
        return true;
    }
    if (cdb[2] == PioneerBufId::FeatureSet && !in && size >= 7) {
        if (bytes[0] == PioneerCmdId::PureRead) {
            if (!dev.wrongMode) dev.pure = bytes[3] == 254 ? PureReadMode::Perfect : PureReadMode::Master;
            dev.realTime = bytes[6] != 0;
            return !bytes[5];
        }
        if (bytes[0] == PioneerCmdId::RentalCdMode) {
            dev.fragile = !bytes[3];
            return !bytes[2];
        }
    }
    throw std::runtime_error("unexpected SCSI command");
}

void ScsiDrive::Close() {}
bool ScsiDrive::Open(wchar_t) { return false; }
bool ScsiDrive::LookupAccurateRipOffset(DriveOffsetInfo&) { return false; }
void ScsiDrive::SetSpeed(int speed, int) {
    dev.speed = speed;
    dev.speeds.push_back(speed);
    m_currentSpeed = speed ? WORD(speed * CD_SPEED_1X) : CD_SPEED_MAX;
}
bool ScsiDrive::TestUnitReady() { return true; }
bool ScsiDrive::PreventMediumRemoval(bool begin) {
    if (begin && ++dev.pass == dev.cancel) g_interrupt.SetInterrupted(true);
    return true;
}
std::optional<MediaIdentity> ScsiDrive::ReadMediaIdentity() const { return MediaIdentity{1,1}; }
bool ScsiDrive::SeekToLBA(DWORD) { throw std::runtime_error("seek alone cannot verify audio"); }
bool ScsiDrive::ReadSector(DWORD, BYTE*, BYTE*) { return false; }
bool ScsiDrive::ReadDataSector(DWORD, BYTE*) { return false; }
bool ScsiDrive::ReadDataSectorWithSubchannel(DWORD, BYTE*, BYTE*) { return false; }
bool ScsiDrive::ReadSectorAudioOnly(DWORD at, BYTE* b, C2ReadTrace*) {
    dev.reads.insert(at);
    if (at == DWORD(dev.bad)) return false;
    const bool mismatch = dev.retry && ((dev.pass == 2 && at == 0) || (dev.pass == 3 && at == 6));
    std::memset(b, mismatch ? 0xab : int(1 + at), AUDIO_SECTOR_SIZE);
    return true;
}
bool ScsiDrive::ReadSectorsAudioOnly(DWORD at, DWORD count, BYTE* b) {
    for (DWORD i = 0; i < count; ++i)
        if (!ReadSectorAudioOnly(at + i, b + i * AUDIO_SECTOR_SIZE)) return false;
    return true;
}
bool ScsiDrive::GetModePage2A(std::vector<BYTE>& page) {
    page.assign(16, 0);
    page[0] = 0x2a;
    page[13] = 4;
    return dev.buffer;
}
bool ScsiDrive::ReadSectorsAudioOnly(DWORD, DWORD count, BYTE* b, C2ReadTrace*) {
    ++dev.preparations;
    std::memset(b, 0, count * AUDIO_SECTOR_SIZE);
    return dev.pass != dev.failPreparation;
}
bool ScsiDrive::ReadSectorWithC2Ex(DWORD, BYTE*, BYTE*, int&, BYTE*, const C2ReadOptions&,
    BYTE*, BYTE*, BYTE*, int*, int*) { throw std::runtime_error("unexpected C2"); }
ReadErrorRecoveryGuard::ReadErrorRecoveryGuard(ScsiDrive& drive, int, bool) : m_drive(drive) {}
ReadErrorRecoveryGuard::~ReadErrorRecoveryGuard() {}
bool OpticalDrive::ReadSectorSecure(DWORD, BYTE*, int, bool, const SecureRipConfig&,
    SecureSectorResult&, const std::function<bool()>&) { throw std::runtime_error("unexpected rescue"); }
bool OpticalDrive::RescueSectorConsensus(DWORD, BYTE*, const RecoveryRipConfig&, DWORD, bool,
    RecoverySectorResult&, int, const std::function<bool()>&) { throw std::runtime_error("unexpected rescue"); }
OpticalDrive::C2Validation OpticalDrive::ValidateC2Accuracy(DiscInfo&, bool) {
    throw std::runtime_error("unexpected C2 validation");
}

int main() {
    const auto root = fs::temp_directory_path() / (L"OptiScan-track-rip-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(root)) return 1;
    int scenario = 0;
    auto reset = [&](const char* selection = "1", int offset = 0) {
        g_interrupt.SetInterrupted(false);
        dev = {};
        dev.folder = root / std::to_string(++scenario);
        fs::create_directory(dev.folder);
        dev.pick = selection;
        dev.offset = offset;
    };
    auto verified = [] { return Has(Get(Manifest()), R"("status": "VERIFIED")"); };
    auto affected = [](std::string list) {
        return Has(Get(Manifest()), "\"affected_tracks\": [" + list + "]");
    };
    reset("1", 1);
    Check(Run() && verified() && dev.preparations == 1, "short burst prepares before first verification transfer");
    auto solo = Get(Wav());
    Check(solo.size() == 44 + 4 * AUDIO_SECTOR_SIZE && solo.back() == 5,
        "positive offset reads physical pregap sample at LBA 4");
    reset("2 1 2", 1);
    Check(Run() && verified() && Get(Wav()) == solo && fs::exists(Wav(2)),
        "track PCM independent of other selections, order and duplicates");
    reset("2", -1);
    Check(Run() && Get(Wav(2)).at(44) == 6, "negative offset draws from LBA 5");
    reset("1", -1);
    Check(Run() && Get(Wav()).substr(44, 5) == std::string("\0\0\0\0\1", 5),
        "unreadable lead-in pads exactly one frame");
    reset("1 3", 589);
    dev.bad = 8;
    dev.policy = 1;
    Check(Run() && !dev.reads.contains(8) && !dev.reads.contains(0) && Get(Wav()).back() == 6,
        "multi-sector offset reads only required sectors, skipping damaged unrelated audio");
    reset("1 3", 1);
    auto adjacent = Layout();
    adjacent.tracks[0].endLBA = 5;
    adjacent.tracks[1].pregapLBA = 6;
    dev.bad = 6;
    Check(!Run(adjacent) && affected("1") && !verified() && Get(Wav()).back() == 0,
        "unselected guard sector failure attributed to output track");
    reset("1 2", 1);
    dev.bad = 6;
    Check(!Run(adjacent) && affected("1, 2"), "both consumers of a bad boundary sector flagged");
    reset("1", 1);
    auto mixed = Layout();
    mixed.tracks[1].isAudio = false;
    mixed.tracks[0].endLBA = 5;
    Check(Run(mixed) && Get(Wav()).back() == 0 && !dev.reads.contains(6),
        "sample correction cannot cross into a data track");
    reset();
    dev.failPreparation = 2;
    Check(!Run() && dev.preparations == 1 && affected("1") && !verified(),
        "failed burst eviction is inconclusive even for matching bytes");
    reset();
    dev.buffer = false;
    Check(!Run() && !verified() && affected("1"), "unknown burst buffer size fails closed");
    reset();
    dev.mode = 1;
    dev.buffer = false;
    Check(!Run() && !verified() && affected("1") &&
        Has(Get(Manifest()), "\"unconfirmed_sectors\": 4"), "safe rip cannot certify unprepared audio");
    reset();
    dev.mode = 1;
    dev.failPreparation = 2;
    Check(!Run() && !verified() && affected("1") && dev.pass == 2,
        "unconfirmed Safe verification pass cannot certify a clean rip");
    reset();
    dev.detected = false;
    dev.mode = 1;
    Check(Run() && verified() && dev.standard == 1 && dev.preparations >= 2 &&
        std::find(dev.speeds.begin(), dev.speeds.end(), 4) == dev.speeds.end(),
        "Standard mode survives capability failure and uses the drive minimum on both passes");
    reset();
    dev.bad = 1;
    dev.verify = 1;
    Check(Run() && Has(Get(Manifest()), "\"unreadable_lbas\": [1]") &&
        Has(Get(Manifest()), "\"number\": 3") && affected("1") && !verified(),
        "skip manifest preserves full TOC, damaged LBAs and affected output without verification");
    reset("1 2");
    dev.verify = 3;
    dev.retry = true;
    Check(Run() && dev.pass == 4 && affected("1, 2") && Has(Get(Manifest()), "VERIFIED WITH CAUTION"),
        "retry rechecks previously matched tracks and preserves all observed instability");

    reset();
    dev.pioneer = dev.wrongMode = true;
    Check(!Run() && dev.pass == 0 && !fs::exists(Wav()), "Perfect request cannot proceed with Master readback");
    reset();
    dev.pioneer = dev.monitoring = true;
    dev.cancelFolder = true;
    Check(!Run() && dev.pass == 0, "folder cancellation leaves drive and caller settings alone");
    reset();
    dev.cancel = 2;
    dev.pioneer = dev.monitoring = true;
    Put(Manifest(), "old");
    Put(Wav(), "prior");
    Check(!Run() && Get(Manifest()) == "old" && Get(Wav()) == "prior" &&
        !fs::exists(Report()) && dev.prompts == 0, "verification cancellation cannot publish a mismatch");
    Check(MenuOutcome::StepOutcome(2, 0, true) == 0 && MenuOutcome::StepOutcome(2, 1, true) == 2,
        "stop after commit preserves success, stop before commit cancels");
    reset("");
    auto sessions = Layout();
    sessions.sessionCount = sessions.tracks.back().session = 2;
    dev.verify = 1;
    Check(Run(sessions) && !fs::exists(Wav(3)) && !dev.reads.contains(10) &&
        Has(Get(Manifest()), "\"selected_session\": 1"), "all audio means session 1 only");
    reset("1 3");
    Check(!Run(sessions) && !dev.pass, "explicit later session request rejected");
    for (const char* pick : {"1 99 nonsense 3", "2 0", "1,3", "1 2x", "1 999999999999999"}) {
        reset(pick);
        Check(!Run() && !dev.pass, "invalid selection rejected as a whole");
    }
    reset("1 2");
    Put(Wav(), "prior");
    fs::create_directory(Wav(2));
    Put(Manifest(), "old");
    Check(!Run() && Get(Wav()) == "prior" && Get(Manifest()) == "old",
        "blocked second track rolls back the set");
    reset();
    Put(Wav(), "prior");
    fs::create_directory(Manifest());
    Check(!Run() && Get(Wav()) == "prior", "manifest failure preserves old audio");
    reset();
    dev.pioneer = dev.monitoring = true;
    fs::create_directory(Report());
    Check(!Run() && !fs::exists(Wav()) && fs::is_directory(Report()),
        "failed report prevents partial publication");
    reset();
    dev.pioneer = dev.monitoring = true;
    Put(Report(), "old counters");
    Put(Wav(), "prior");
    Put(Manifest(), "old");
    Check(!Run() && dev.prompts == 1 && Has(dev.prompt, "Track 01.wav") &&
        Has(dev.prompt, "PioneerPureRead.log") && Has(dev.prompt, "manifest.json") &&
        Get(Report()) == "old counters" && Get(Wav()) == "prior" && Get(Manifest()) == "old",
        "one declined overwrite protects the complete artifact set");
    dev.approved = dev.changeStaged = true;
    Check(Run() && dev.writeDenied && dev.renameDenied && Has(Get(Report()), "Selected-track rip") && verified() &&
        Get(Wav()).size() == 9452 && Has(Get(Manifest()), "\"bytes\": 9452"),
        "checked PCM protected through confirmation, hashing and replacement");
    reset("1 2");
    Put(Wav(), "old 1");
    Put(Wav(2), "old 2");
    Put(Manifest(), "old manifest");
    dev.approved = true;
    HANDLE busy = CreateFileW(Wav(2).c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(busy != INVALID_HANDLE_VALUE && !Run() && dev.prompts == 1 &&
        Get(Wav()) == "old 1" && Get(Wav(2)) == "old 2" && Get(Manifest()) == "old manifest",
        "locked second destination restores first track after installation");
    if (busy != INVALID_HANDLE_VALUE) CloseHandle(busy);
    reset();
    dev.flac = true;
    const auto encoded = dev.folder / "Track 01.flac";
    Put(Wav(), "previous");
    Put(encoded, "old flac");
    dev.approved = true;
    if (FlacDecoderAvailable()) {
        Check(Run() && verified() && Has(dev.prompt, "Track 01.flac") &&
            Get(encoded).starts_with("fLaC") && Get(Wav()) == "previous" &&
            Has(Get(Manifest()), "Track 01.flac"), "real FLAC round trip preserves unrelated WAV");
    } else {
        Check(Run() && verified() && Has(dev.prompt, "Track 01.wav") &&
            Get(encoded) == "old flac" && Get(Wav()).starts_with("RIFF") &&
            Has(Get(Manifest()), "Track 01.wav"), "WAV fallback confirms actual collision and preserves FLAC");
    }
    TrackRip::Plan plan;
    auto disc = Layout();
    disc.driveOffset = 0;
    Check(plan.Build(disc, {0, 2}) && plan.SpaceRequired(true) >
        plan.SpaceRequired(false) + 2ULL * 590 * AUDIO_SECTOR_SIZE,
        "FLAC peak includes largest source and decoded scratch WAVs");
    std::error_code ec;
    fs::remove_all(root, ec);
    Check(!ec, "temporary files closed and cleaned up");
    std::cout << passed << " track rip checks passed, " << failed << " failed\n";
    return failed ? 1 : 0;
}
