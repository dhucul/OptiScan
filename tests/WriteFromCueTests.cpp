// Menu 5 integration tests. Exercise the production importer, image builder,
// playback validation, SAO command builder and sector writer. No device I/O.
#define NOMINMAX
#include "ArtifactTransaction.h"
#include "CdRwErase.h"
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
struct Device {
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
    if (std::string(title) == "Write this disc?") {
        dev.preview = true;
        if (dev.tryRewrite) {
            std::ofstream replacement(dev.folder / "one.wav", std::ios::binary | std::ios::trunc);
            dev.locked = !replacement;
        }
        return true;
    }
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
    if (std::string(title) == "Use power calibration?") {
        ++dev.opcPrompts;
        *ok = !dev.cancelOpc;
    } else Require(std::string(title) == "Write Offset Compensation", "unexpected erase/direct-write menu");
    return value;
}
}

bool PrepareFileWriter(OpticalDrive&, wchar_t&) {
    if (dev.tryRewrite) {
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
EraseResult OpticalDrive::BlankRewritableDisk(bool) { throw std::runtime_error("unplanned erase"); }
void ReportRecording(Recording r, int* status) { *status = RecordingOutcome(r); }

bool ScsiDrive::SendSCSIWithSense(void* command, BYTE, void* data, DWORD bytes, BYTE*, BYTE*, BYTE*,
    bool, DWORD, DWORD* transferred) {
    auto c = static_cast<BYTE*>(command);
    auto b = static_cast<BYTE*>(data);
    if (transferred) *transferred = bytes;
    switch (c[0]) {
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
    case 0x5d: dev.cue.assign(b, b + bytes); return true;
    case 0x2a:
        Require(bytes == stride * ((c[7] << 8) | c[8]), "unexpected SAO sector format");
        dev.written.insert(dev.written.end(), b, b + bytes);
        return true;
    default: throw std::runtime_error("unexpected SCSI command");
    }
}
bool ScsiDrive::SendSCSI(void* command, BYTE, void* data, DWORD bytes, bool, DWORD) {
    Require(*static_cast<BYTE*>(command) == 0x5a && bytes == dev.mode.size(), "mode sense");
    std::memcpy(data, dev.mode.data(), bytes);
    return true;
}
void ScsiDrive::Close() {}
bool ScsiDrive::Open(wchar_t) { return false; }
bool ScsiDrive::Reopen() { return false; }
bool ScsiDrive::TestUnitReady() { return true; }
bool ScsiDrive::LookupAccurateRipOffset(DriveOffsetInfo&) { return false; }
bool ScsiDrive::SetPlextorTestWrite(bool enable) { dev.testMode = enable; return true; }
bool ScsiDrive::SetVariRecCD(bool, int) { return true; }
std::string ScsiDrive::GetSenseDescription(BYTE, BYTE, BYTE) { return {}; }
bool ScsiDrive::DetectCapabilities(DriveCapabilities&) { return false; }
void ScsiDrive::SetSpeed(int, int) {}
bool ScsiDrive::TrySetSpeedAndVerify(int, int, WORD*, WORD*) { return true; }
bool ScsiDrive::GetDriveInfo(std::string&, std::string&) { return false; }
bool ScsiDrive::GetPoweRec(bool&) { return false; }
bool PioneerVendor::IsPioneerDrive() { return false; }
const PioneerCapabilities& PioneerVendor::Capabilities() { static PioneerCapabilities pc; return pc; }
bool PioneerVendor::ClearAudioExtractionPreset() { return true; }
bool OpticalDrive::VerifyWriteCompletion(const std::wstring&) { return true; }
bool OpticalDrive::WriteDiscIMAPI(const std::wstring&, const std::vector<TrackWriteInfo>&, DWORD, int) {
    throw std::runtime_error("unexpected Windows fallback");
}
std::vector<wchar_t> ScanDrives(std::vector<wchar_t>&, bool) { return {}; }
void PrintDriveIdentity(wchar_t, const char*) {}
bool HashFileForPreservation(const std::wstring&, FileHashSet&) { throw std::runtime_error("unexpected manifest"); }
namespace WriteDiscInternal {
bool WaitForDriveReady(ScsiDrive&, int) { return true; }
void DeinterleaveSubchannel(const BYTE*, BYTE*) { throw std::runtime_error("unexpected SUB"); }
size_t FindTrackForSector(const std::vector<OpticalDrive::TrackWriteInfo>&, DWORD, bool&) {
    throw std::runtime_error("unexpected subchannel synthesis");
}
BurnFidelity::Result TryRawPW(ScsiDrive&, const std::wstring& bin,
    const std::shared_ptr<BurnFidelity::Image>& image, int, bool simulate) {
    ++dev.rawCalls;
    Require(!simulate && image->CanWriteRaw() && !image->repaired, "unexpected raw attempt");
    dev.sub = image->sub;
    std::ifstream in(bin, std::ios::binary);
    dev.rawAudio.resize(image->sectors * stride);
    Require(bool(in.read(reinterpret_cast<char*>(dev.rawAudio.data()), dev.rawAudio.size())), "raw image");
    return dev.unavailable ? BurnFidelity::Result::Unavailable : BurnFidelity::Result::Written;
}
Recording VerifyBurn(ScsiDrive&, const std::wstring&, const BurnFidelity::Image&, WriteMethod method) {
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
    std::cout << count - failures << "/" << count << " CUE workflow checks passed\n";
    return failures ? 1 : 0;
}
