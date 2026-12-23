// Menu 4 end-to-end image tests. Only the drive, prompts and physical writer
// are doubles. Exercise the production rip offset, WAV reader, CUE parser,
// SUB inspection and CD-Text pack builder without opening any device.
#define NOMINMAX
#include "ArtifactTransaction.h"
#include "Drive.h"
#include "DriveSelection.h"
#include "FileUtils.h"
#include "GuiInput.h"
#include "InterruptHandler.h"
#include "PioneerVendor.h"
#include "Preservation.h"
#include "WriteDiscInternal.h"
#include "WriteTracksWorkflow.h"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;
constexpr DWORD length = 320, gap = 15, size = AUDIO_SECTOR_SIZE;
using Bytes = std::vector<BYTE>;
struct Device {
    fs::path folder;
    DiscInfo toc;
    int offset = 0, locks = 0, writes = 0, repairs = 0, lossPrompts = 0;
    int emphasisChoice = 1, emphasisPrompts = 0, opens = 0, tocReads = 0;
    DWORD failed = MAXDWORD, changeAt = MAXDWORD, cancelAt = MAXDWORD;
    bool swapOnPick = false, denyRepair = false, acceptSilence = false;
    bool changed = false, loseCounter = false, openedFolder = false;
    bool raw = false, fallbackWarned = false;
    std::vector<DWORD> reads;
    Bytes image, packs;
    std::vector<OpticalDrive::TrackWriteInfo> layout;
    std::string title, performer;
} dev;

void Require(bool test, const char* error) {
    if (!test) throw std::runtime_error(error);
}

Bytes Sector(DWORD sector) {
    Bytes data(size);
    for (DWORD j = 0; j < size / 4; ++j) {
        const DWORD value = 1 + sector * (size / 4) + j;
        std::memcpy(data.data() + j * 4, &value, 4);
    }
    return data;
}

Bytes ReadFileBytes(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    Bytes bytes(static_cast<size_t>(fs::file_size(path)));
    Require(bool(stream.read(reinterpret_cast<char*>(bytes.data()), bytes.size())), "read fixture");
    return bytes;
}

void SaveWav(const fs::path& path, const Bytes& audio) {
    std::ofstream out(path, std::ios::binary);
    auto put = [&](DWORD value, int count = 4) { out.write(reinterpret_cast<char*>(&value), count); };
    const DWORD bytes = static_cast<DWORD>(audio.size());
    out.write("RIFF", 4); put(36 + bytes); out.write("WAVEfmt ", 8);
    put(16); put(1, 2); put(2, 2); put(44100); put(176400); put(4, 2); put(16, 2);
    out.write("data", 4); put(bytes); out.write(reinterpret_cast<const char*>(audio.data()), bytes);
    out.close();
    Require(out.good(), "write WAV fixture");
}

struct Fixture {
    OpticalDrive copier;
    DiscInfo disc;
    Bytes first, second, continuous;
    bool changed = false;
    int status = -1;

    Fixture(const fs::path& folder, int offset = 0, DWORD omitted = gap) {
        dev = {};
        dev.folder = folder;
        dev.offset = offset;
        g_interrupt.SetInterrupted(false);
        disc.mediaIdentity = MediaIdentity{1, 0};
        disc.tracks.resize(2);
        auto& a = disc.tracks[0];
        auto& b = disc.tracks[1];
        a.trackNumber = 1;
        a.endLBA = length - 1;
        b.trackNumber = 2;
        b.pregapLBA = length;
        b.startLBA = b.index01LBA = length + omitted;
        disc.leadOutLBA = b.startLBA + length;
        b.endLBA = disc.leadOutLBA - 1;
        // Use the same offset correction as Rip Tracks, once with the
        // omitted interval and once on an uninterrupted reference stream.
        DiscInfo rip = disc, whole = disc;
        rip.pregapMode = PregapMode::Skip;
        rip.driveOffset = whole.driveOffset = offset;
        for (DWORD j = 0; j < disc.leadOutLBA; ++j) {
            whole.rawSectors.push_back(Sector(j));
            if (j < length || j >= b.startLBA) rip.rawSectors.push_back(Sector(j));
        }
        copier.ApplyOffsetCorrection(rip);
        copier.ApplyOffsetCorrection(whole);
        for (size_t j = 0; j < rip.rawSectors.size(); ++j) {
            const auto& row = rip.rawSectors[j];
            auto& file = j < length ? first : second;
            file.insert(file.end(), row.begin(), row.end());
        }
        for (const auto& row : whole.rawSectors) continuous.insert(continuous.end(), row.begin(), row.end());
    }

    bool Run() {
        const auto one = dev.folder / "01.wav", two = dev.folder / "02.wav";
        SaveWav(one, first);
        SaveWav(two, second);
        dev.toc = disc;
        wchar_t letter = L'X';
        RunWriteTracksWorkflow(copier, disc, dev.folder.wstring(), letter, &status, &changed);
        Require(dev.locks == 0, "tray lock leaked");
        Require(!dev.writes || (changed && letter == L'Y'), "burner switch was not reported");
        const auto oneAfter = ReadFileBytes(one), twoAfter = ReadFileBytes(two);
        Require(oneAfter.size() == first.size() + 44 && twoAfter.size() == second.size() + 44 &&
            std::equal(first.begin(), first.end(), oneAfter.begin() + 44) &&
            std::equal(second.begin(), second.end(), twoAfter.begin() + 44), "original WAV modified");
        for (const auto& entry : fs::directory_iterator(dev.folder))
            Require(entry.path() == one || entry.path() == two, "temporary files retained");
        return status == 0 && dev.writes == 1;
    }
};
} // namespace

// An unexpected drive operation fails the test, including a real erasure request.
void ScsiDrive::Close() {}
bool ScsiDrive::Open(wchar_t letter) {
    Require(!dev.locks && letter == L'Y', "unexpected or locked drive switch");
    ++dev.opens;
    return true;
}
bool ScsiDrive::TestUnitReady() { return true; }
bool ScsiDrive::WaitForDriveReady(int) { return true; }
bool ScsiDrive::Eject() { throw std::runtime_error("unexpected eject"); }
bool ScsiDrive::LookupAccurateRipOffset(DriveOffsetInfo&) { return false; }
bool ScsiDrive::SeekToLBA(DWORD) { return false; }
bool ScsiDrive::PreventMediumRemoval(bool lock) {
    dev.locks += lock ? 1 : -1;
    Require(dev.locks == int(lock), "unbalanced tray lock");
    return true;
}
bool ScsiDrive::SendSCSIWithSense(void*, BYTE, void*, DWORD, BYTE*, BYTE*, BYTE*, bool, DWORD, DWORD*) {
    throw std::runtime_error("unexpected SCSI command");
}
std::string ScsiDrive::GetSenseDescription(BYTE, BYTE, BYTE) { return {}; }
std::optional<MediaIdentity> ScsiDrive::ReadMediaIdentity() const {
    Require(dev.locks == 1, "source identity checked outside lock");
    if (!dev.toc.mediaIdentity || dev.loseCounter) return {};
    return MediaIdentity{1, dev.changed ? 1u : 0u};
}
bool ScsiDrive::ReadSectorAudioOnly(DWORD at, BYTE* audio, C2ReadTrace*) {
    Require(dev.locks == 1, "unlocked source read");
    dev.reads.push_back(at);
    if (at == dev.changeAt) dev.changed = true;
    if (at == dev.cancelAt) g_interrupt.SetInterrupted(true);
    if (at == dev.failed) return false;
    const auto block = Sector(at + (dev.changed ? 5000 : 0));
    std::memcpy(audio, block.data(), size);
    return true;
}
bool OpticalDrive::ReadFullTOC(DiscInfo& disc) {
    Require(dev.locks == 1, "TOC compared outside lock");
    ++dev.tocReads;
    disc = dev.toc;
    if (dev.changed) ++disc.tracks.back().startLBA;
    return true;
}
bool OpticalDrive::RunPreflightChecks(DiscInfo&, std::vector<std::string>&) { return true; }
bool OpticalDrive::DetectDriveCapabilities(DriveCapabilities& caps) { caps.writesCDR = true; return true; }
bool OpticalDrive::DetectDriveOffset(OffsetDetectionResult& r) { r.offset = dev.offset; return true; }
int OpticalDrive::SelectWriteSpeed() { return 1; }
bool OpticalDrive::CheckRewritableDisk(bool& full, bool& rewritable, bool, bool*) {
    full = rewritable = false;
    return true;
}
EraseResult OpticalDrive::BlankRewritableDisk(bool) { throw std::runtime_error("unexpected erase"); }
Recording OpticalDrive::WriteDisc(const std::wstring& bin, const std::wstring& cue, const std::wstring& sub,
    int, bool, bool, BurnMode mode, bool, WriteDiscInternal::SourceReview*, WriteDiscInternal::ErasePolicy) {
    ++dev.writes;
    dev.image = ReadFileBytes(bin);
    DWORD sectors = 0;
    std::string mcn;
    Require(LoadWriteSource(bin, cue, sub, dev.layout, sectors, dev.title, dev.performer, mcn, false)
        && dev.layout.size() == 2 && sectors * size == dev.image.size(), "invalid image passed to writer");
    dev.packs = WriteDiscInternal::BuildCDTextPacks(dev.title, dev.performer, dev.layout);
    if (!sub.empty()) {
        BurnSource source;
        const auto plan = WriteDiscInternal::InspectSource(source, bin, cue, sub, mode, sectors, dev.layout,
            [] { return false; });
        dev.raw = source.HasGeneratedPW() && plan.CanWriteRaw() && plan.tracks[0].control == 0 &&
            plan.tracks[1].control == 1 && !plan.repaired && plan.sub.size() == sectors;
        BurnFidelity::AllowSAO(plan, true, [](const std::string& message) {
            dev.fallbackWarned = message.find("PRE") != std::string::npos;
            return false;
        });
    }
    return Recording::Simulated;
}
bool WriteDiscInternal::WaitForDriveReady(ScsiDrive&, int) { return true; }
bool HashFileForPreservation(const std::wstring&, FileHashSet&) { throw std::runtime_error("unexpected manifest"); }
void ReportRecording(Recording r, int* status) { *status = RecordingOutcome(r); }
bool PioneerVendor::IsPioneerDrive() { return false; }
PioneerPureReadModeGuard::PioneerPureReadModeGuard(ScsiDrive& drive, bool, PureReadMode, bool) : m_pioneer(drive) {}
PioneerPureReadModeGuard::~PioneerPureReadModeGuard() = default;
bool PioneerPureReadModeGuard::Restore() { return true; }
std::wstring NormalizePath(const std::wstring& path) { return path; }
std::vector<wchar_t> ScanDrives(std::vector<wchar_t>&, bool) { return {L'X', L'Y'}; }
wchar_t SelectWriterDrive(const std::vector<wchar_t>&, wchar_t) { return L'Y'; }
void PrintDriveIdentity(wchar_t, const char*) {}
namespace GuiInput {
int PromptInt(const char*, const char*, int, int, int value, bool* ok) { *ok = true; return value; }
bool PromptYesNo(const char* title, const char*, bool defaultNo) {
    if (std::string_view(title) == "Repair skipped pregap boundaries") {
        Require(defaultNo, "repair must be opt-in");
        ++dev.repairs;
        return !dev.denyRepair;
    }
    if (std::string_view(title) == "Incomplete pregap audio") {
        Require(defaultNo, "silence must be opt-in");
        ++dev.lossPrompts;
        return dev.acceptSilence;
    }
    if (std::string_view(title) == "Continue?") return true;
    throw std::runtime_error("unexpected confirmation");
}
int PromptYesNoCancel(const char*, const char* message) {
    Require(std::string_view(message).find("PRE") != std::string_view::npos, "no PRE warning");
    ++dev.emphasisPrompts;
    return dev.emphasisChoice;
}
std::wstring PromptForFolder(const wchar_t*, const std::wstring&) {
    dev.openedFolder = true;
    if (dev.swapOnPick) dev.changed = true;
    return dev.folder.wstring();
}
bool PromptForBlankDisc(wchar_t, wchar_t) { throw std::runtime_error("unexpected swap"); }
} // namespace GuiInput

int main() {
    // Only this process is affected. No physical writer is linked.
    SetEnvironmentVariableW(L"OPTISCAN_SIMULATE_WRITE", L"0");
    ArtifactTransaction temp(fs::temp_directory_path() / L"OptiScan-WriteTracks");
    const auto folder = temp.ScratchFile(L"tracks");
    if (folder.empty() || !fs::create_directory(folder)) return 1;
    int failures = 0, count = 0;
    auto test = [&](const std::string& description, auto run) {
        ++count;
        std::ostringstream log;
        std::wostringstream wide;
        auto out = std::cout.rdbuf(log.rdbuf());
        auto wout = std::wcout.rdbuf(wide.rdbuf());
        try {
            Require(run(), "unexpected result");
            std::cerr << "PASS " << description << '\n';
        } catch (const std::exception& e) {
            std::cerr << "FAIL " << description << " - " << e.what() << '\n' << log.str();
            ++failures;
        }
        std::cout.rdbuf(out);
        std::wcout.rdbuf(wout);
    };

    for (int offset : {0, 6, -6, 582, -582, 588, -588, 667, -1164}) {
        test("continuous PCM at offset " + std::to_string(offset), [&] {
            Fixture f(folder, offset);
            return f.Run() && dev.image == f.continuous && dev.repairs == (offset != 0) &&
                dev.layout[1].pregapLBA == length && dev.layout[1].startLBA == length + gap;
        });
    }
    for (int offset : {0, 6, -6}) {
        test("edited boundary preserved at offset " + std::to_string(offset), [&] {
            Fixture f(folder, offset);
            std::fill_n(f.first.end() - 2 * size, 2 * size, BYTE{0xa5});
            std::fill_n(f.second.begin(), 2 * size, BYTE{0x5a});
            std::copy(f.first.begin(), f.first.end(), f.continuous.begin());
            std::copy(f.second.begin(), f.second.end(), f.continuous.end() - f.second.size());
            return f.Run() && dev.image == f.continuous && !dev.repairs;
        });
    }
    for (int offset : {-1164, 667}) {
        test("offset spans a one-sector gap " + std::to_string(offset), [&] {
            Fixture f(folder, offset, 1);
            return f.Run() && dev.image == f.continuous && dev.repairs == 1;
        });
    }
    test("declined repair preserves matching input", [&] {
        Fixture f(folder, -6);
        dev.denyRepair = true;
        return f.Run() && dev.repairs == 1 && std::equal(f.second.begin(), f.second.end(),
            dev.image.end() - f.second.size());
    });
    test("unequal input lengths suppress automatic repair", [&] {
        Fixture f(folder, 6);
        f.second.resize(f.second.size() - size);
        return f.Run() && !dev.repairs && std::equal(f.first.begin(), f.first.end(), dev.image.begin());
    });
    test("disc changed during folder selection", [&] {
        Fixture f(folder);
        dev.swapOnPick = true;
        return !f.Run() && f.changed && dev.reads.empty() && !dev.opens && !dev.writes;
    });
    test("disc changed during capture", [&] {
        Fixture f(folder);
        dev.changeAt = length + 2;
        return !f.Run() && f.changed && !dev.opens && !dev.writes && !dev.lossPrompts;
    });
    test("lost media counter invalidates the scan", [&] {
        Fixture f(folder);
        dev.loseCounter = true;
        return !f.Run() && f.changed && !dev.opens && !dev.writes;
    });
    for (bool swap : {false, true}) {
        test(swap ? "missing counter with changed TOC" : "missing counter with stable TOC", [&] {
            Fixture f(folder);
            f.disc.mediaIdentity.reset();
            if (swap) dev.changeAt = length + 1;
            const bool ok = f.Run();
            return dev.tocReads == 2 && (swap ? !ok && f.changed && !dev.writes : ok && dev.image == f.continuous);
        });
    }
    test("cancellation releases the source lock and skips the writer", [&] {
        Fixture f(folder);
        dev.cancelAt = length;
        return !f.Run() && dev.reads.size() == 1 && !dev.writes && !dev.lossPrompts;
    });
    test("three-frame Q gap after TOC does not duplicate PCM", [&] {
        Fixture f(folder, 0, 0);
        f.disc.tracks[1].qIndexes = QTrackIndexes{length, length + 3};
        return f.Run() && dev.reads.empty() && dev.image == f.continuous && dev.layout[1].hasPregap &&
            dev.layout[1].pregapLBA == length - 3 && dev.layout[1].startLBA == length;
    });
    for (DWORD duration : {0u, 7u, 20u}) {
        test("displaced Q countdown " + std::to_string(duration) + " preserves TOC split", [&] {
            Fixture f(folder, -6);
            f.disc.tracks[1].qIndexes = QTrackIndexes{length, length + duration};
            return f.Run() && dev.image == f.continuous && dev.layout[1].startLBA == length + gap &&
                dev.layout[1].hasPregap == (duration != 0) &&
                WriteDiscInternal::CueEdge(dev.layout[1]) == length + gap - duration;
        });
    }
    test("short replacement cannot move INDEX 00 over the preceding start", [&] {
        Fixture f(folder, 0, 0);
        f.first.resize(3 * size);
        f.disc.tracks[1].qIndexes = QTrackIndexes{length, length + 3};
        return !f.Run() && dev.reads.empty() && !dev.writes;
    });
    test("invalid Q indexes stop preparation", [&] {
        Fixture f(folder);
        f.disc.tracks[1].qIndexes = QTrackIndexes{length + 4, length};
        return !f.Run() && !dev.openedFolder && !dev.writes;
    });
    test("unresolved gap cannot become zero", [&] {
        Fixture f(folder, 0, 0);
        f.disc.tracks[1].pregapUnresolved = true;
        return !f.Run() && !dev.openedFolder && !dev.writes;
    });
    test("measured zero is valid", [&] {
        Fixture f(folder, 0, 0);
        f.disc.tracks[1].qIndexes = QTrackIndexes{length, length};
        return f.Run() && !dev.layout[1].hasPregap && dev.image == f.continuous;
    });
    test("no speculative reads outside a zero-offset gap", [&] {
        Fixture f(folder);
        dev.failed = length + gap + 1;
        return f.Run() && dev.image == f.continuous && dev.reads.size() == gap &&
            dev.reads.front() == length && dev.reads.back() == length + gap - 1 && !dev.lossPrompts;
    });
    test("unavailable repair-only sector leaves readable gap intact", [&] {
        Fixture f(folder, 588);
        dev.failed = length;
        std::copy(f.first.begin(), f.first.end(), f.continuous.begin());
        return f.Run() && dev.image == f.continuous && !dev.lossPrompts && !dev.repairs;
    });
    test("real read failure defaults to cancelling", [&] {
        Fixture f(folder);
        dev.failed = length + 3;
        return !f.Run() && dev.lossPrompts == 1 && !dev.opens && !dev.writes;
    });
    test("approved silence affects only the unreadable samples", [&] {
        Fixture f(folder);
        dev.failed = length + 3;
        dev.acceptSilence = true;
        std::fill_n(f.continuous.begin() + dev.failed * size, size, BYTE{0});
        return f.Run() && dev.lossPrompts == 1 && dev.image == f.continuous;
    });
    test("failed partial sector affects just six required gap samples", [&] {
        Fixture f(folder, 6);
        dev.failed = length + gap;
        dev.acceptSilence = true;
        std::copy(f.first.begin(), f.first.end(), f.continuous.begin());
        std::fill_n(f.continuous.begin() + dev.failed * size - 24, 24, BYTE{0});
        return f.Run() && dev.lossPrompts == 1 && !dev.repairs && dev.image == f.continuous;
    });
    for (int choice : {-1, 0, 1}) {
        test("pre-emphasis choice " + std::to_string(choice), [&] {
            Fixture f(folder);
            f.disc.tracks[1].hasPreemphasis = true;
            f.disc.tracks[1].qIndexes = QTrackIndexes{length, length + 10};
            dev.emphasisChoice = choice;
            const bool ok = f.Run();
            if (dev.emphasisPrompts != 1) return false;
            if (choice < 0) return !ok && !dev.openedFolder && !dev.writes;
            return ok && dev.image == f.continuous && dev.raw == (choice == 1) && dev.fallbackWarned == dev.raw;
        });
    }
    test("Latin-1 and UTF-8 round trip to one-byte CD-Text and quoted CUE fields stay on one line", [&] {
        Fixture f(folder);
        f.disc.cdText.albumTitle = "Caf\xe9";
        f.disc.cdText.albumArtist = "Bj\xc3\xb6rk";
        f.disc.cdText.trackTitles = {"D\xe9j\xe0", "A\"B\nC"};
        f.disc.cdText.trackArtists = {"\xc9tude", "B"};
        return f.Run() && dev.title == "Café" && dev.performer == "Björk" &&
            dev.layout[0].title == "Déjà" && dev.layout[0].performer == "Étude" &&
            dev.layout[1].title == "A'B C" && dev.packs.size() >= 5 * 18 &&
            dev.packs[7] == 0xe9 && dev.packs[dev.packs.size() - 3 * 18 + 4] == 0;
    });
    std::cerr << count << " tests, " << failures << " failures\n";
    return failures ? 1 : 0;
}
