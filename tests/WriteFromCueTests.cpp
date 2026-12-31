// Menu 3 and 5 integration tests. Exercise the production importer, image builder,
// playback validation, SAO command builder and sector writer. No device I/O.
#define NOMINMAX
#include "ArtifactTransaction.h"
#include "CdRwErase.h"
#include "CopyWorkflow.h"
#include "MainMenu.h"
#include "Drive.h"
#include "DriveSelection.h"
#include "GuiInput.h"
#include "InterruptHandler.h"
#include "PioneerVendor.h"
#include "PregapCrc.h"
#include "Preservation.h"
#include "WriteDiscInternal.h"
#include "WriteFromCueWorkflow.h"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;
using Bytes = std::vector<BYTE>;
constexpr DWORD stride = AUDIO_SECTOR_SIZE;
constexpr DWORD length = 1000;
const std::string first = "FILE \"one.wav\" WAVE\nTRACK 01 AUDIO\n";
const std::string start = "INDEX 01 00:00:00\n";
const std::string basic = first + start;
enum class Disc { Blank, Appendable, Complete, RecordedCdr };
enum class Fault { None, ShortPage, WrongPage, ShortHeader, ShortLength, StuckTest, ShortWrite,
    Changed, LeadTimeout, LeadShort, LeadStop, LeadRejected, StopClose, Release, RejectLayout };
struct Device {
    int verification=1,verificationChoices=0;
    bool comprehensive=false,damageQ=false,sourceIntact=false,shiftStart=false,badControl=false,extraTrack=false;
    std::string review;
    Fault fault = Fault::None;
    int imageChoice = 1, modeChoice = 1, layouts = 0, leads = 0, audioAttempts = 0;
    int reopens = 0, closes = 0, verified = 0, selected = 0, lost = 0, eraseOnly = 0;
    unsigned generation = 1;
    bool image = false, lockedThroughReadback = false;

    fs::path folder;
    Disc medium = Disc::Blank;
    int status = -1, checks = 0, eraseRequests = 0, eraseCommands = 0, opcPrompts = 0, opc = 0;
    int preChoice = 1, prePrompts = 0, rawCalls = 0;
    DWORD capacity = 2000;
    bool test = false, swap = false, rejectTest = false, cancelOpc = false;
    bool tryRewrite = false, locked = false, released = false, unavailable = false;
    bool testMode = false, sawSimulation = false, acceptLoss = false, preview = false;
    EraseResult eraseResult = EraseResult::Verified;
    std::string fallback;
    Bytes mode, cue, written, rawAudio;
    std::vector<BurnFidelity::PW> sub;
} dev;

void Require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void Save(const fs::path& path, const std::string& bytes) {
    std::ofstream file(path, std::ios::binary);
    file << bytes;
    file.close();
    Require(file.good(), "cannot write fixture");
}

std::string Wav(DWORD count, bool duplicate = false) {
    std::ostringstream out;
    auto put = [&](DWORD n, int bytes = 4) { out.write(reinterpret_cast<const char*>(&n), bytes); };
    const DWORD bytes = count * stride;
    out << "RIFF"; put(36 + bytes + (duplicate ? 8 + bytes : 12)); out << "WAVEfmt ";
    put(16); put(1, 2); put(2, 2); put(44100); put(176400); put(4, 2); put(16, 2);
    out << "data"; put(bytes);
    for (DWORD i = 0; i < count; ++i) out << std::string(stride, char(1 + i % 251));
    if (duplicate) {
        out << "data"; put(bytes); out << std::string(bytes, 'X');
    } else {
        out << "JUNK"; put(3); out.write("abc\0", 4); // odd-sized, padded suffix
    }
    return out.str();
}

const std::string audio = "TRACK 01 AUDIO\nINDEX 01 00:00:00\n";

void RunImage(const std::string& layout = audio, int subSectors = 0, const std::string& loss = {}, bool missingSub = false) {
    dev.image = true;
    const auto cue = std::string((subSectors || missingSub) ? "REM Subchannel in album.sub\n" : "") +
        "FILE \"album.bin\" BINARY\n" + layout;
    Save(dev.folder / "album.cue", cue);
    Save(dev.folder / "album.bin", std::string(length * stride, 'X'));
    if (subSectors) {
        std::ofstream sub(dev.folder / "album.sub", std::ios::binary);
        for (int i = 0; i < subSectors; ++i) {
            BYTE q[12]{}, packed[96]{}, raw[96]{};
            BuildPositionQ(q, 0, 1, 1, 0, BYTE(i / 75), BYTE(i % 75), 0, BYTE(2 + i / 75), BYTE(i % 75));
            if (dev.extraTrack && i>=500)
                BuildPositionQ(q,0,2,1,0,BYTE((i-500)/75),BYTE((i-500)%75),0,BYTE(2+i/75),BYTE(i%75));
            if (dev.shiftStart) BuildPositionQ(q,0,1,i ? 1 : 0,0,BYTE(i ? (i-1)/75 : 0),
                BYTE(i ? (i-1)%75 : 1),0,BYTE(2+i/75),BYTE(i%75));
            if (dev.badControl && i==100) {
                EncodeMCN(q,"0075677229726",BYTE(i%75));
                q[0]|=0x40;
                SubchannelFillCRC(q);
            }
            if (dev.damageQ && i==100) q[11]^=1;
            BuildPackedSubchannel(packed, q, false);
            InterleaveSubchannel(packed, raw);
            sub.write(reinterpret_cast<const char*>(raw), sizeof(raw));
        }
    }
    if (!loss.empty()) {
        std::ofstream manifest(dev.folder / "album.manifest.json");
        manifest << R"({"format":"OptiScan preservation manifest","version":1,"read_settings":{"subchannel":)"
            << (subSectors ? "true" : "false") << "}," << loss << R"(,"artifacts":[)";
        bool firstEntry = true;
        for (auto file : {"album.cue", "album.bin", "album.sub"}) {
            if (!subSectors && std::string(file) == "album.sub") break;
            if (!firstEntry) manifest << ',';
            firstEntry = false;
            manifest << R"({"file":")" << file << R"(","bytes":)" << fs::file_size(dev.folder / file)
                << R"(,"sha256":"fixture"})";
        }
        manifest << "]}";
    }
    OpticalDrive recorder;
    wchar_t letter = L'X';
    RunWriteDiscWorkflow(recorder, dev.folder.wstring(), letter, &dev.status);
    if (dev.damageQ) {
        std::ifstream in(dev.folder/"album.sub",std::ios::binary);
        BurnFidelity::PW pw{};
        dev.sourceIntact=bool(in.seekg(100*96).read(reinterpret_cast<char*>(pw.data()),96)) &&
            !BurnFidelity::Valid(BurnFidelity::Extract(pw));
    }
    if (!loss.empty()) fs::remove(dev.folder / "album.manifest.json");
    if (subSectors) fs::remove(dev.folder / "album.sub");
}

bool CanModifyBin() {
    std::fstream edit(dev.folder / "album.bin", std::ios::in | std::ios::out | std::ios::binary);
    return bool(edit.put('Z'));
}

void Run(const std::string& cue = basic) {
    Save(dev.folder / "album.cue", cue);
    OpticalDrive drive;
    wchar_t letter = L'X';
    RunWriteFromCueWorkflow(drive, dev.folder.wstring(), letter, &dev.status);
}

bool Intact() {
    if (dev.written.size() != (length + 150) * stride) return false;
    const auto wav = Wav(length);
    return std::memcmp(dev.written.data() + 150 * stride, wav.data() + 44, length * stride) == 0;
}

bool HasId(int adr, const std::string& value, DWORD begin, DWORD end) {
    if (dev.sub.size() < end) return false;
    for (DWORD at = begin; at < end; ++at) {
        const auto q = BurnFidelity::Extract(dev.sub[at]);
        if ((q[0] & 15) == adr && PregapCrc::Matches(q) && PregapCrc::DecodeQMetadata(q) == value)
            return true;
    }
    return false;
}
} // namespace

namespace GuiInput {
std::wstring PromptForFile(const wchar_t*, const wchar_t*, const wchar_t*, const std::wstring&) {
    return (dev.folder / "album.cue").wstring();
}
bool PromptYesNo(const char* title, const char* message, bool defaultNo) {
    if (std::string(title)=="Confirm raw P-W as saved" && dev.extraTrack)
        return defaultNo && !dev.selected && !dev.eraseRequests;
    if (std::string(title) == "Write this disc?") {
        dev.preview = true;
        if (dev.tryRewrite) {
            std::ofstream replacement(dev.folder / "one.wav", std::ios::binary | std::ios::trunc);
            dev.locked = !replacement;
        }
        return true;
    }
    if (std::string(title) == "Unrecovered source audio" && defaultNo) {
        ++dev.lost;
        return dev.acceptLoss;
    }
    if (std::string(title) == "Non-exact IMAPI fallback") return dev.acceptLoss;
    Require(std::string(title) == "Confirm SAO fallback" && defaultNo, "unexpected prompt");
    dev.fallback = message;
    return dev.acceptLoss;
}
int PromptYesNoCancel(const char* title, const char*) {
    Require(std::string(title) == "Preserve pre-emphasis", "unexpected three-way choice");
    ++dev.prePrompts;
    return dev.preChoice;
}
int PromptInt(const char* title, const char*, int, int, int value, bool* ok) {
    *ok = true;
    if (std::string(title) == "Audio CD write mode") return dev.modeChoice;
    if (std::string(title) == "Post-burn verification") {
        Require(dev.image && value==1,"only Menu 3 offers a default standard scan");
        ++dev.verificationChoices;
        *ok=dev.verification!=0;
        return dev.verification;
    }
    if (std::strstr(title, "CD-RW")) return dev.imageChoice;
    if (std::string(title) == "Erase only") return 1;
    if (std::string(title) == "Use power calibration?") {
        ++dev.opcPrompts;
        *ok = !dev.cancelOpc;
    } else Require(std::string(title) == "Write Offset Compensation", "unexpected erase/direct-write menu");
    return value;
}
}

bool PrepareFileWriter(OpticalDrive&, wchar_t&) {
    ++dev.selected;
    if (dev.image && dev.tryRewrite) dev.locked = !CanModifyBin();
    else if (dev.tryRewrite) {
        std::ofstream replacement(dev.folder / "one.wav", std::ios::binary | std::ios::trunc);
        dev.released = bool(replacement);
        replacement << "no longer a WAV";
    }
    return true;
}
bool OpticalDrive::DetectDriveCapabilities(DriveCapabilities& caps) { caps.writesCDRW = true; return true; }
int OpticalDrive::SelectWriteSpeed() { return 1; }
int OpticalDrive::SelectPlextorWriteOptions(bool& test, bool& vari, int& offset) {
    test = dev.test;
    vari = false;
    offset = 0;
    return 1;
}
bool OpticalDrive::CheckRewritableDisk(bool& full, bool& rw, bool, bool* blank) {
    Require(blank != nullptr, "blank and appendable states were conflated");
    if (++dev.checks == 2 && dev.swap) dev.medium = Disc::Complete;
    full = dev.medium == Disc::Complete || dev.medium == Disc::RecordedCdr;
    rw = dev.medium != Disc::RecordedCdr;
    *blank = dev.medium == Disc::Blank;
    return true;
}
EraseResult CdRwErase::PrepareForWrite(ScsiDrive&, DWORD sectors, Clock) {
    // Device-level capacity parsing, identity checks and confirmation are
    // independently exercised by EraseTests against the real erase routine.
    ++dev.eraseRequests;
    Require(!dev.test && dev.opcPrompts == 1 && !dev.cancelOpc, "premature erase");
    Require(dev.medium == Disc::Appendable || dev.medium == Disc::Complete, "wrong erase target");
    Require(sectors == length, "wrong pre-erase image length");
    if (sectors > dev.capacity) return EraseResult::Failed;
    if (dev.eraseResult != EraseResult::Verified) return dev.eraseResult;
    ++dev.eraseCommands;
    dev.medium = Disc::Blank;
    return EraseResult::Verified;
}
EraseResult OpticalDrive::BlankRewritableDisk(bool) {
    Require(dev.imageChoice == 2 && !dev.test, "unplanned erase");
    ++dev.eraseOnly;
    return EraseResult::Verified;
}
void ReportRecording(Recording r, int* status) { *status = RecordingOutcome(r); }

bool ScsiDrive::SendSCSIWithSense(void* command, BYTE, void* data, DWORD bytes, BYTE* key, BYTE* asc, BYTE*,
    bool, DWORD, DWORD* transferred) {
    auto c = static_cast<BYTE*>(command);
    auto b = static_cast<BYTE*>(data);
    if (transferred) *transferred = bytes;
    switch (c[0]) {
    case 0x00: case 0x35: return true;
    case 0x5b:
        ++dev.closes;
        if (dev.fault == Fault::StopClose) g_interrupt.SetInterrupted(true);
        return true;
    case 0x51: b[1] = 32; b[2] = 0x0e; return true;
    case 0x43: case 0x3b: return false;
    case 0x52: // free program sectors on a blank
        Require(dev.medium == Disc::Blank && bytes == 36, "capacity read on recorded disc");
        b[1] = 34;
        for (unsigned i = 0; i < 4; ++i) b[19-i] = BYTE(dev.capacity >> (8*i));
        return true;
    case 0x54: ++dev.opc; return true;
    case 0x55:
        dev.sawSimulation = (b[10] & 16) != 0;
        dev.mode.assign(b, b + bytes);
        return !dev.rejectTest;
    case 0x5a:
        Require(transferred && bytes >= dev.mode.size(), "mode sense length");
        std::memcpy(b, dev.mode.data(), dev.mode.size());
        *transferred = dev.fault == Fault::ShortPage ? 11 : DWORD(dev.mode.size());
        b[1] = dev.fault == Fault::ShortHeader ? 0 : 58;
        if (dev.fault == Fault::WrongPage) b[8] = 1;
        if (dev.fault == Fault::ShortLength) b[9] = 1;
        if (dev.fault == Fault::StuckTest) b[10] |= 16;
        return true;
    case 0x5d:
        ++dev.layouts;
        dev.cue.assign(b, b + bytes);
        return dev.fault != Fault::RejectLayout;
    case 0x2a:
        Require(transferred != nullptr, "write transfer length not requested");
        if (bytes == 96u * ((c[7] << 8) | c[8])) {
            ++dev.leads;
            switch (dev.fault) {
            case Fault::LeadTimeout: return false;
            case Fault::LeadShort: *transferred -= 96; return true;
            case Fault::LeadRejected: *key = 5; *asc = 0x24; return false;
            case Fault::LeadStop:
                if (dev.leads > 1) return true;
                g_interrupt.SetInterrupted(true);
                *key = 2; *asc = 4; return false;
            default: throw std::runtime_error("unexpected CD-Text lead-in");
            }
        }
        if (c[2] == 0 && ++dev.audioAttempts == 1) {
            if (dev.fault == Fault::Changed) { *key = 6; *asc = 0x28; return false; }
            if (dev.fault == Fault::ShortWrite) { *transferred -= stride; return true; }
        }
        Require(bytes == stride * ((c[7] << 8) | c[8]), "unexpected SAO sector format");
        dev.written.insert(dev.written.end(), b, b + bytes);
        return true;
    default: throw std::runtime_error("unexpected SCSI command");
    }
}
std::optional<MediaIdentity> ScsiDrive::ReadMediaIdentity() const {
    if (!dev.generation) return {};
    return MediaIdentity{1,dev.generation};
}
void ScsiDrive::Close() {}
bool ScsiDrive::Open(wchar_t) { return false; }
bool ScsiDrive::Reopen() { ++dev.reopens; return true; }
bool ScsiDrive::TestUnitReady() { return true; }
bool ScsiDrive::LookupAccurateRipOffset(DriveOffsetInfo&) { return false; }
bool ScsiDrive::SetPlextorTestWrite(bool enable) { dev.testMode = enable; return true; }
bool ScsiDrive::SetVariRecCD(bool, int) { return true; }
std::string ScsiDrive::GetSenseDescription(BYTE, BYTE, BYTE) { return {}; }
bool ScsiDrive::DetectCapabilities(DriveCapabilities& caps) { caps.supportsWriteCDText = dev.image; return dev.image; }
void ScsiDrive::SetSpeed(int, int) {}
bool ScsiDrive::TrySetSpeedAndVerify(int, int, WORD*, WORD*) { return true; }
bool ScsiDrive::GetDriveInfo(std::string&, std::string&) { return false; }
bool ScsiDrive::GetPoweRec(bool&) { return false; }
bool PioneerVendor::IsPioneerDrive() { return false; }
const PioneerCapabilities& PioneerVendor::Capabilities() { static PioneerCapabilities pc; return pc; }
bool PioneerVendor::ClearAudioExtractionPreset() { return true; }
BurnFidelity::Result OpticalDrive::WriteDiscIMAPI(const std::wstring&, const std::vector<TrackWriteInfo>&, DWORD, int) {
    Require(dev.fault == Fault::RejectLayout, "unexpected Windows fallback");
    return BurnFidelity::AfterMediaRelease(BurnFidelity::Result::Written, false);
}
std::vector<wchar_t> ScanDrives(std::vector<wchar_t>&, bool) { return {}; }
void PrintDriveIdentity(wchar_t, const char*) {}
bool HashFileForPreservation(const std::wstring& path, FileHashSet& hash) {
    Require(dev.image, "unexpected manifest");
    hash.size = fs::file_size(path);
    hash.sha256 = "fixture";
    return true;
}
namespace WriteDiscInternal {
BurnFidelity::Result TryRawPW(ScsiDrive&, const std::wstring& bin,
    const std::shared_ptr<BurnFidelity::Image>& image, int, bool simulate) {
    ++dev.rawCalls;
    Require(!simulate && image->CanWriteRaw() && image->repaired==unsigned(dev.damageQ), "unexpected raw attempt");
    dev.sub = image->sub;
    std::ifstream in(bin, std::ios::binary);
    dev.rawAudio.resize(image->sectors * stride);
    Require(bool(in.read(reinterpret_cast<char*>(dev.rawAudio.data()), dev.rawAudio.size())), "raw image");
    if (dev.fault == Fault::Release) return BurnFidelity::AfterMediaRelease(BurnFidelity::Result::Written, false);
    return dev.unavailable ? BurnFidelity::Result::Unavailable : BurnFidelity::Result::Written;
}
Recording VerifyBurn(OpticalDrive&, const std::wstring&, const BurnFidelity::Image& image, WriteMethod method) {
    dev.comprehensive=image.comprehensive;
    dev.review=image.subchannelReview;
    ++dev.verified;
    if (dev.image && dev.tryRewrite) dev.lockedThroughReadback = !CanModifyBin();
    return method == WriteMethod::RawPW ? Recording::Verified : Recording::SaoLayoutMatch;
}
}

int main() {
    ArtifactTransaction temp(fs::temp_directory_path() / L"OptiScan-WriteFromCue");
    const auto folder = temp.ScratchFile(L"input");
    if (folder.empty() || !fs::create_directory(folder)) return 1;
    int failures = 0, count = 0;
    auto test = [&](const char* label, auto run) {
        ++count;
        dev = {};
        dev.folder = folder;
        g_interrupt.SetInterrupted(false);
        SetEnvironmentVariableW(L"OPTISCAN_SIMULATE_WRITE", L"0");
        Save(folder / "one.wav", Wav(length));
        std::ostringstream log;
        std::wostringstream wide;
        auto* out = std::cout.rdbuf(log.rdbuf());
        auto* wout = std::wcout.rdbuf(wide.rdbuf());
        try {
            Require(run(), "incorrect workflow outcome");
            std::cerr << "PASS " << label << '\n';
        } catch (const std::exception& e) {
            std::cerr << "FAIL " << label << " - " << e.what() << '\n' << log.str();
            ++failures;
        }
        std::cout.rdbuf(out);
        std::wcout.rdbuf(wout);
    };
    test("blank CD-RW goes straight to the writer with all PCM intact", [] {
        Run();
        return Intact() && dev.opc == 1 && !dev.eraseRequests && !dev.rawCalls;
    });
    test("cancel calibration before erasing", [] {
        dev.medium = Disc::Complete;
        dev.cancelOpc = true;
        Run();
        return dev.opcPrompts == 1 && !dev.eraseRequests && dev.written.empty();
    });
    test("oversize image never erases", [] {
        dev.medium = Disc::Complete;
        dev.capacity = length - 1;
        Run();
        return dev.eraseRequests == 1 && !dev.eraseCommands && dev.written.empty() && dev.status == 1;
    });
    test("appendable CD-RW requires explicit erase preparation", [] {
        dev.medium = Disc::Appendable;
        Run();
        return dev.eraseRequests == 1 && dev.eraseCommands == 1 && Intact();
    });
    test("declined erase preserves cancellation", [] {
        dev.medium = Disc::Appendable;
        dev.eraseResult = EraseResult::Cancelled;
        Run();
        return !dev.eraseCommands && dev.written.empty() && dev.status == 2;
    });
    test("no new erase after media swap", [] {
        dev.swap = true;
        Run();
        return dev.checks == 2 && dev.status == 1 && !dev.eraseRequests && dev.written.empty();
    });
    test("recorded CD-R stops before writing", [] {
        dev.medium = Disc::RecordedCdr;
        Run();
        return dev.status == 1 && !dev.eraseRequests && dev.written.empty();
    });
    test("Plextor simulation cannot erase after a media swap", [] {
        dev.test = dev.swap = true;
        Run();
        return dev.checks == 2 && dev.status == 1 && !dev.eraseRequests && !dev.opc &&
            !dev.testMode && dev.written.empty();
    });
    test("Plextor simulation skips calibration and restores test mode", [] {
        dev.test = true;
        Run();
        return !dev.opcPrompts && !dev.opc && dev.sawSimulation && !dev.testMode && Intact() && !dev.status;
    });
    test("environment simulation skips raw recording and OPC", [] {
        SetEnvironmentVariableW(L"OPTISCAN_SIMULATE_WRITE", L"1");
        Run(first + "FLAGS PRE\nISRC USABC2600001\n" + start);
        return !dev.opcPrompts && !dev.opc && dev.sawSimulation && !dev.rawCalls && !dev.status;
    });
    test("shared writer suppresses requested calibration when simulation is forced", [&] {
        SetEnvironmentVariableW(L"OPTISCAN_SIMULATE_WRITE", L"1");
        Save(folder / "flat.bin", std::string(length * stride, 'X'));
        Save(folder / "flat.cue", "FILE \"flat.bin\" BINARY\nTRACK 01 AUDIO\n" + start);
        OpticalDrive drive;
        const auto result = drive.WriteDisc((folder / "flat.bin").wstring(), (folder / "flat.cue").wstring(),
            L"", 1, true);
        return result == Recording::Simulated && !dev.opc && dev.sawSimulation;
    });
    test("refused test mode leaves the disc untouched", [] {
        dev.rejectTest = dev.test = true;
        Run();
        return dev.sawSimulation && !dev.opc && dev.written.empty() && dev.status == 1;
    });
    test("same WAV handle from preview through capture, released before drive selection", [] {
        dev.tryRewrite = true;
        Run();
        return dev.locked && dev.released && Intact();
    });
    test("reject duplicate WAV payloads before preview", [&] {
        Save(folder / "one.wav", Wav(length, true));
        Run();
        return !dev.preview && !dev.checks && dev.status == 1;
    });
    test("preserve HTOA, later start and lead-out", [] {
        Run(first + "INDEX 00 00:00:00\nINDEX 01 00:04:00\nTRACK 02 AUDIO\nINDEX 01 00:09:00\n");
        return Intact() && dev.cue.size() == 40 && dev.cue[22] == 6 && dev.cue[30] == 11 &&
            dev.cue[38] == 15 && dev.cue[39] == 25;
    });
    test("implicit first-track prefix remains in the image", [] {
        Run(first + "INDEX 01 00:04:00\n");
        return Intact() && dev.cue.size() == 32 && dev.cue[22] == 6;
    });
    test("split-file hidden track and metadata survive raw delivery", [&] {
        Save(folder / "hidden.wav", Wav(300));
        Run("FILE \"hidden.wav\" WAVE\nTRACK 01 AUDIO\nINDEX 00 00:00:00\n"
            "FILE \"one.wav\" WAVE\nTRACK 01 AUDIO\nISRC USABC2600001\n" + start);
        return dev.sub.size() == 1300 && BurnFidelity::Extract(dev.sub[299])[2] == 0 &&
            BurnFidelity::Extract(dev.sub[300])[2] == 1 && HasId(3, "USABC2600001", 300, 1300) &&
            dev.rawAudio.size() == 1300 * stride && dev.rawAudio[300 * stride] == 1;
    });
    const auto metadata = "CATALOG 0123456789012\n" + first + "ISRC usabc2600001\n" + start +
        "TRACK 02 AUDIO\nFLAGS PRE\nISRC GBAYE0000001\nINDEX 00 00:06:00\nINDEX 01 00:07:00\n";
    test("catalog, per-track ISRC and PRE reach the recorder in P/Q", [&] {
        Run(metadata);
        return dev.rawCalls == 1 && dev.prePrompts == 1 && !dev.status && dev.sub.size() == length &&
            HasId(2, "0123456789012", 0, length) && HasId(3, "USABC2600001", 0, 450) &&
            HasId(3, "GBAYE0000001", 525, length) && BurnFidelity::Extract(dev.sub[449])[0] == 1 &&
            BurnFidelity::Extract(dev.sub[450])[0] == 0x11 && BurnFidelity::Extract(dev.sub[450])[2] == 0 &&
            BurnFidelity::Extract(dev.sub[525])[0] == 0x11 && BurnFidelity::Extract(dev.sub[525])[2] == 1;
    });
    test("identifier alone selects raw recording", [&] {
        Run("CATALOG 0123456789012\n" + basic);
        return !dev.prePrompts && dev.rawCalls == 1 && HasId(2, "0123456789012", 0, length);
    });
    test("PRE alone selects raw recording", [] {
        Run(first + "FLAGS PRE\n" + start);
        return dev.rawCalls == 1 && dev.sub.size() == length && BurnFidelity::Extract(dev.sub[0])[0] == 0x11;
    });
    test("opting out of PRE retains identifiers", [&] {
        dev.preChoice = 0;
        Run(metadata);
        return dev.prePrompts == 1 && HasId(3, "GBAYE0000001", 525, length) &&
            BurnFidelity::Extract(dev.sub[525])[0] == 1;
    });
    test("cancel PRE selection before erase", [] {
        dev.preChoice = -1;
        dev.medium = Disc::Complete;
        Run(first + "FLAGS PRE\n" + start);
        return dev.prePrompts == 1 && !dev.eraseRequests && !dev.rawCalls && dev.written.empty();
    });
    test("raw fallback explicitly warns of lost identifiers and PRE", [&] {
        dev.unavailable = true;
        Run(metadata);
        return dev.rawCalls == 1 && dev.written.empty() && dev.fallback.find("catalog") != std::string::npos &&
            dev.fallback.find("ISRC") != std::string::npos && dev.fallback.find("PRE") != std::string::npos;
    });
    test("explicitly accepted SAO fallback keeps PCM", [&] {
        dev.unavailable = dev.acceptLoss = true;
        Run(metadata);
        return dev.rawCalls == 1 && !dev.fallback.empty() && Intact();
    });
    test("missing identifier packet aborts before erase", [&] {
        dev.medium = Disc::Complete;
        Save(folder / "one.wav", Wav(30));
        Run(first + "ISRC USABC2600001\n" + start);
        return dev.status == 1 && !dev.eraseRequests && !dev.rawCalls && dev.written.empty();
    });
    test("validate higher indexes before omission", [] {
        for (const auto& extra : {"INDEX 02 79:00:00\n", "INDEX 02 00:13:25\n",
            "INDEX 02 00:01:00\nINDEX 03 00:00:20\n", "INDEX 02 00:02:00\nINDEX 02 00:03:00\n",
            "INDEX 02 00:07:00\nTRACK 02 AUDIO\nINDEX 00 00:06:00\nINDEX 01 00:08:00\n"}) {
            Run(basic + extra);
            if (dev.preview || dev.status != 1) return false;
        }
        Run(basic + "INDEX 02 00:13:24\n");
        return Intact();
    });
    test("data in a shared WAV still trims at the first data-owned sector", [] {
        Run(basic + "TRACK 02 MODE1/2352\nINDEX 00 00:08:00\nINDEX 01 00:10:00\n");
        return dev.written.size() == (600 + 150) * stride && dev.written.back() == 1 + 599 % 251;
    });
    test("trailing BINARY data prefix contributes zero audio sectors", [&] {
        Save(folder / "extra.bin", std::string(400 * stride, 'X'));
        const auto data = basic + "FILE \"extra.bin\" BINARY\nTRACK 02 MODE1/2352\n";
        Run(data + "INDEX 01 00:05:25\n");
        if (dev.preview || dev.status != 1) return false;
        Run(data + "INDEX 01 00:02:00\n");
        return Intact();
    });

    test("3: Q preflight reports the captured error and repairs only the write stream", [] {
        dev.damageQ=true;
        dev.modeChoice=2;
        RunImage(audio,length);
        return dev.rawCalls==1 && dev.verified==1 && dev.sourceIntact && !dev.comprehensive &&
            dev.verificationChoices==1 && dev.review.find("Source Q CRC errors: 1")!=std::string::npos &&
            dev.review.find("Validated Q repairs in memory: 1")!=std::string::npos &&
            BurnFidelity::Valid(BurnFidelity::Extract(dev.sub.at(100)));
    });
    test("3: comprehensive verification is carried through the pinned raw write plan", [] {
        dev.verification=2;
        RunImage(audio,length);
        return dev.comprehensive && dev.verificationChoices==1 && dev.rawCalls==1 && dev.verified==1;
    });
    test("3: a shifted source clock is disclosed separately from intentional playback retiming", [] {
        dev.shiftStart=true;
        RunImage(audio,length);
        return dev.verified && dev.review.find("SUB LBA 1 | CUE LBA 0")!=std::string::npos &&
            dev.review.find("Timing/layout errors: 0")!=std::string::npos &&
            dev.review.find("Sectors changed in memory: 1000")!=std::string::npos;
    });
    test("3: independent SUB tracks missing from the CUE are disclosed even in as-saved mode", [] {
        dev.modeChoice=3;
        dev.extraTrack=true;
        RunImage(audio,length);
        return dev.verified && dev.rawCalls==1 &&
            dev.review.find("[WARN] Unexpected SUB track 2 absent from CUE")!=std::string::npos &&
            dev.review.find("Track numbers absent from CUE: 1")!=std::string::npos &&
            dev.review.find("INDEX 01 LBA 500")!=std::string::npos &&
            BurnFidelity::Extract(dev.sub.at(500))[1]==2;
    });
    test("3: data-flagged audio metadata cannot reach automatic raw recording", [] {
        dev.badControl=true;
        dev.medium=Disc::Complete;
        RunImage(audio,length);
        return !dev.fallback.empty() && !dev.selected && !dev.rawCalls && !dev.eraseRequests;
    });
    test("3: cancelling the verification choice precedes erase and recording", [] {
        dev.verification=0;
        dev.medium=Disc::Complete;
        RunImage(audio,length);
        return dev.status==2 && dev.verificationChoices==1 && !dev.eraseRequests && !dev.rawCalls && !dev.verified;
    });
    test("3: check full image capacity before CD-RW erase", [] {
        dev.medium = Disc::Complete;
        dev.capacity = length - 1;
        RunImage();
        return dev.status == 1 && dev.eraseRequests == 1 && !dev.eraseCommands && dev.written.empty();
    });
    test("3: cancelling OPC leaves recorded media alone", [] {
        dev.medium = Disc::Complete;
        dev.cancelOpc = true;
        RunImage();
        return dev.status == 2 && !dev.eraseRequests && !dev.eraseOnly;
    });
    test("3: appendable is recorded and goes through checked erase", [] {
        dev.medium = Disc::Appendable;
        RunImage();
        return dev.eraseRequests == 1 && dev.eraseCommands == 1 && dev.verified == 1;
    });
    test("3: explicit erase only never starts a write", [] {
        dev.medium = Disc::Appendable;
        dev.imageChoice = 2;
        RunImage();
        return dev.status == EraseOnlyVerified && dev.eraseOnly == 1 && !dev.opcPrompts && !dev.layouts;
    });
    test("3: direct write cannot request erasure after a swap", [] {
        dev.swap = true;
        RunImage();
        return dev.status == 1 && dev.checks == 2 && !dev.eraseRequests && !dev.eraseOnly && !dev.layouts;
    });
    test("3: Plextor Test Write cannot erase replacement media", [] {
        dev.test = dev.swap = true;
        RunImage();
        return dev.checks == 2 && dev.status == 1 && !dev.testMode && !dev.opcPrompts &&
            !dev.eraseRequests && !dev.eraseOnly && dev.written.empty();
    });
    test("3: forced simulation rejects recorded media before erase choices", [] {
        SetEnvironmentVariableW(L"OPTISCAN_SIMULATE_WRITE", L"1");
        dev.medium = Disc::Complete;
        dev.imageChoice = 2;
        RunImage();
        return dev.status == 1 && !dev.opcPrompts && !dev.eraseOnly && !dev.eraseRequests;
    });
    for (auto [fault, label] : {
        std::pair{Fault::WrongPage, "3: reject the wrong MODE SENSE page"},
        std::pair{Fault::ShortHeader, "3: reject invalid MODE SENSE length"},
        std::pair{Fault::ShortPage, "3: reject truncated MODE SENSE transfer"},
        std::pair{Fault::ShortLength, "3: reject a page too short for block type"},
        std::pair{Fault::StuckTest, "3: reject Test Write still enabled on a real burn"}}) {
        test(label, [fault] {
            dev.test = fault != Fault::StuckTest;
            dev.fault = fault;
            RunImage();
            return dev.status == 1 && !dev.layouts && dev.written.empty() && !dev.testMode;
        });
    }
    test("3: CUE-only BIN locked through review, recording and verification", [] {
        dev.tryRewrite = true;
        RunImage();
        return dev.locked && dev.lockedThroughReadback && dev.written.at(150 * stride) == 'X' && CanModifyBin();
    });
    test("3: missing declared SUB keeps the reviewed BIN locked for SAO", [] {
        dev.tryRewrite = dev.acceptLoss = true;
        RunImage(audio, 0, {}, true);
        return dev.locked && dev.lockedThroughReadback && !dev.fallback.empty() && dev.verified == 1;
    });
    test("3: simulation locks the BIN through recorder selection", [] {
        SetEnvironmentVariableW(L"OPTISCAN_SIMULATE_WRITE", L"1");
        dev.tryRewrite = true;
        RunImage();
        return dev.locked && dev.sawSimulation && !dev.status && !dev.closes && CanModifyBin();
    });
    test("3: never resubmit WRITE after medium change", [] {
        dev.fault = Fault::Changed;
        RunImage();
        return dev.status == 1 && dev.audioAttempts == 1 && !dev.closes && !dev.verified;
    });
    test("3: a short real-mode program transfer stops before finalization", [] {
        dev.fault = Fault::ShortWrite;
        RunImage();
        return dev.status == 1 && dev.audioAttempts == 1 && !dev.closes && !dev.verified;
    });
    test("3: a short program transfer fails simulation", [] {
        dev.test = true;
        dev.fault = Fault::ShortWrite;
        RunImage();
        return dev.status == 1 && dev.audioAttempts == 1 && !dev.closes && !dev.verified;
    });
    for (auto [fault, label] : {
        std::pair{Fault::LeadTimeout, "3: no fallback after ambiguous lead-in timeout"},
        std::pair{Fault::LeadShort, "3: no fallback after a short lead-in write"},
        std::pair{Fault::LeadStop, "3: no lead-in retry after Stop"}}) {
        test(label, [fault] {
            dev.fault = fault;
            RunImage("TITLE \"Album\"\n" + audio);
            return dev.leads == 1 && !dev.reopens && dev.layouts == 1 && dev.written.empty() &&
                MenuOutcome::StepOutcome(3, dev.status, g_interrupt.IsInterrupted()) ==
                    (fault == Fault::LeadStop ? 2 : 1);
        });
    }
    test("3: definite first lead-in rejection permits audio-only recovery", [] {
        dev.fault = Fault::LeadRejected;
        RunImage("title \"Album\"\n" + audio);
        return dev.leads == 1 && dev.reopens == 1 && dev.layouts == 2 && dev.verified == 1;
    });
    test("3: insertion changes invalidate readback even after restoring the old counter", [] {
        ScsiDrive drive;
        WriteDiscInternal::ReadbackMedia media(drive);
        if (!media.Unchanged()) return false;
        ++dev.generation;
        if (media.Unchanged()) return false;
        --dev.generation;
        return !media.Unchanged() && drive.MonitoredReadStopped();
    });
    test("3: missing generation cannot certify a readback", [] {
        ScsiDrive drive;
        dev.generation = 0;
        WriteDiscInternal::ReadbackMedia media(drive);
        return !media.Unchanged();
    });
    test("3: malformed directives, track gaps and overlap fail before drive selection", [] {
        for (const auto& layout : {audio + "TRAK 02 AUDIO\n", audio + "TRACK 03 AUDIO\nINDEX 01 00:06:00\n",
            audio + "INDEX 02 00:10:00\nTRACK 02 AUDIO\nINDEX 01 00:06:00\n",
            audio + "INDEX 02 00:06:00\nTRACK 02 AUDIO\nINDEX 00 00:06:00\nINDEX 01 00:07:00\n"}) {
            RunImage(layout);
            if (dev.status != 1 || dev.selected) return false;
        }
        return true;
    });
    const std::string imageMetadata = "CATALOG 0123456789012\nTRACK 01 AUDIO\nflags PRE\n"
        "ISRC USABC2600001\nINDEX 01 00:00:00\n";
    test("3: CUE-only metadata loss needs informed consent before erase", [&] {
        dev.medium = Disc::Complete;
        RunImage(imageMetadata);
        return dev.status == 2 && !dev.selected && !dev.eraseRequests &&
            dev.fallback.find("PRE") != std::string::npos && dev.fallback.find("catalog") != std::string::npos &&
            dev.fallback.find("ISRC") != std::string::npos;
    });
    test("3: accepted CUE metadata loss proceeds with the full image", [&] {
        dev.acceptLoss = true;
        RunImage(imageMetadata);
        return !dev.fallback.empty() && dev.written.size() == (length + 150) * stride && dev.verified == 1;
    });
    test("3: archival source with unrecovered PCM prompts before recorder selection", [] {
        dev.modeChoice = 2;
        RunImage(audio, length, R"("recovery":{"unrecovered":1,"subchannel_failures":0})");
        return dev.status == 2 && dev.lost == 1 && !dev.selected && !dev.rawCalls;
    });
    test("3: CUE-only unreadable sector count prompts before recorder selection", [] {
        RunImage(audio, 0, R"("copy_read":{"unreadable_sectors":1})");
        return dev.status == 2 && dev.lost == 1 && !dev.selected;
    });
    test("3: accepted source warning proceeds with the saved P-W", [] {
        dev.modeChoice = 2;
        dev.acceptLoss = true;
        RunImage(audio, length, R"("recovery":{"unrecovered":1,"subchannel_failures":0})");
        return dev.lost == 1 && dev.rawCalls == 1 && dev.verified == 1;
    });
    test("3: successful raw submission survives release and reopen failure", [] {
        using namespace BurnFidelity;
        dev.fault = Fault::Release;
        RunImage(audio, length);
        return dev.status == RecordingUnconfirmed && dev.rawCalls == 1 && !dev.layouts && !dev.verified &&
            AfterRecorderReopen(Result::FinalizationUnconfirmed,false,true) == Result::FinalizationUnconfirmed &&
            AfterMediaRelease(Result::Failed,false) == Result::Failed;
    });
    test("3: successful Windows fallback with release failure stays unconfirmed", [] {
        dev.acceptLoss = true;
        dev.fault = Fault::RejectLayout;
        RunImage();
        return dev.status == RecordingUnconfirmed && !dev.verified && dev.layouts == 1;
    });
    test("3: Stop after session close retains the submitted recording", [] {
        dev.fault = Fault::StopClose;
        RunImage();
        return dev.closes == 1 && g_interrupt.IsInterrupted() && !dev.verified &&
            MenuOutcome::StepOutcome(3, dev.status, true) == RecordingUnconfirmed;
    });
    test("3: late Stop preserves successful verification only for a published step", [] {
        return MenuOutcome::StepOutcome(3, RecordingOutcome(Recording::Verified), true) == 0 &&
            MenuOutcome::StepOutcome(3, RecordingOutcome(Recording::VerifiedWithOffset), true) == 0 &&
            MenuOutcome::StepOutcome(3, 1, true) == 2 && MenuOutcome::StepOutcome(24, 0, true) == 2;
    });
    test("3: explicit Cancel reports cancellation", [] {
        dev.medium = Disc::Complete;
        dev.imageChoice = 3;
        RunImage();
        return dev.status == 2 && !dev.eraseRequests && !dev.eraseOnly;
    });
    test("3: invalid as-saved SUB reports validation failure", [] {
        dev.modeChoice = 3;
        RunImage(audio, 1);
        return dev.status == 1 && !dev.selected && !g_interrupt.IsInterrupted();
    });
    std::cout << count - failures << "/" << count << " CUE workflow checks passed\n";
    return failures ? 1 : 0;
}
