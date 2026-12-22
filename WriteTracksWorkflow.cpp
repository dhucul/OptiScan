// ============================================================================
// WriteTracksWorkflow.cpp - Write ripped track files to disc using the
// pregap layout of the disc currently in the drive.
//
// Track files use the TOC extraction split. Reinsert only skipped PCM,
// then apply the measured Q countdown independently to the CUE indexes.
#define NOMINMAX
#include "WriteTracksWorkflow.h"
#include "CueValidation.h"
#include "AudioFileSource.h"
#include "ArtifactTransaction.h"
#include "ConsoleColors.h"
#include "Constants.h"
#include "Drive.h"
#include "DriveSelection.h"
#include "FileUtils.h"
#include "GuiInput.h"
#include "InterruptHandler.h"
#include "MenuHelpers.h"
#include "PioneerVendor.h"
#include "ImageSource.h"
#include "PlaybackSubchannel.h"
#include "WorkflowChecks.h"
#include "WriteDiscInternal.h"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <windows.h>

namespace {

// A skipped interval belongs to the PCM stream. A Q countdown describes the
// placement of INDEX 00 in that stream. They need not have the same length.
struct TrackSource : WavPayload {
    const TrackInfo* track = nullptr;
    DWORD skippedSectors = 0;
    DWORD cueGap = 0;
    DWORD binStartLBA = 0;
    DWORD CueEdge() const { return binStartLBA - cueGap; }
    std::vector<BYTE> gapAudio;
    // Only the stereo samples that crossed a skipped interval during ripping
    // are candidates for repair. Zero offset never changes file audio.
    std::vector<BYTE> crossed, corrected;
    uint64_t repairAt = 0;
};

bool PlanSourceTracks(const DiscInfo& disc, std::vector<TrackSource>& sources) {
    std::string unresolved;
    for (const auto& t : disc.tracks) {
        if (!t.isAudio) continue;
        auto& input = sources.emplace_back();
        input.track = &t;
        if (sources.size() == 1) continue;  // No track-one prefix in this workflow.
        if (t.pregapUnresolved) {
            if (!unresolved.empty()) unresolved += ", ";
            unresolved += std::to_string(t.trackNumber);
            continue;
        }
        const auto& previous = *sources[sources.size() - 2].track;
        if (t.startLBA <= previous.startLBA || t.pregapLBA <= previous.startLBA ||
            t.pregapLBA > t.startLBA || t.startLBA > t.endLBA) {
            Console::Error("Invalid source pregap boundaries. Rescan the disc.\n");
            return false;
        }
        input.skippedSectors = t.startLBA - t.pregapLBA;
        input.cueGap = input.skippedSectors;
        if (t.qIndexes) {
            const auto [edge, start] = *t.qIndexes;
            if (edge <= previous.startLBA || edge > start || start > t.endLBA ||
                start - edge >= t.startLBA - previous.startLBA) {
                Console::Error("Invalid Q indexes. Rescan the disc.\n");
                return false;
            }
            input.cueGap = start - edge;
        }
    }
    if (sources.empty()) {
        Console::Error("No audio tracks on this disc - pregap layout cannot be derived.\n");
        return false;
    }
    if (!unresolved.empty()) {
        Console::Error(("Unknown or conflicting pregaps on tracks " + unresolved +
            ". Rescan the disc before writing tracks.\n").c_str());
        return false;
    }
    return true;
}

bool PlanBin(std::vector<TrackSource>& sources, DWORD& total) {
    uint64_t cursor = 0;
    DWORD previousStart = 0;
    for (auto& source : sources) {
        cursor += source.skippedSectors;
        if (cursor + source.sectorCount > CueValidation::maxProgram) {
            Console::Error("Track files and gaps exceed the absolute MSF address range.\n");
            return false;
        }
        if (source.cueGap && cursor <= uint64_t(previousStart) + source.cueGap) {
            Console::Error("The preceding audio file is too short for the measured pregap.\n");
            return false;
        }
        source.binStartLBA = previousStart = static_cast<DWORD>(cursor);
        cursor += source.sectorCount;
    }
    total = static_cast<DWORD>(cursor);
    return true;
}

bool SameSource(OpticalDrive& copier, const DiscInfo& disc) {
    const auto now = copier.GetDriveRef().ReadMediaIdentity();
    if (disc.mediaIdentity || now) return disc.mediaIdentity == now;
    // Some storage drivers never provide a change counter. Compare a fresh
    // TOC under the tray lock instead of relying on Test Unit Ready.
    DiscInfo live;
    return copier.ReadFullTOC(live) && disc.leadOutLBA == live.leadOutLBA &&
        std::equal(disc.tracks.begin(), disc.tracks.end(), live.tracks.begin(), live.tracks.end(),
            [](const TrackInfo& a, const TrackInfo& b) {
                return a.trackNumber == b.trackNumber && a.startLBA == b.startLBA &&
                    a.isAudio == b.isAudio && a.session == b.session && a.hasPreemphasis == b.hasPreemphasis;
            });
}

// In byte coordinates the rip omitted [A,B). Corrected audio for that gap
// comes from [A+shift,B+shift). A positive shift carries bytes from B into
// the previous WAV tail. A negative shift carries bytes before A into the
// next WAV head. Read their union once, without speculative margin sectors.
bool ReadPregapAudio(ScsiDrive& drive, const TrackSource& previous, TrackSource& source,
    int offset, bool& missing) {
    const auto& t = *source.track;
    const auto& prev = *previous.track;
    constexpr int64_t sectorSize = AUDIO_SECTOR_SIZE;
    const int64_t shift = int64_t(offset) * 4;
    const int64_t a = int64_t(t.pregapLBA) * sectorSize;
    const int64_t b = int64_t(t.startLBA) * sectorSize;
    const int64_t first = a + std::min<int64_t>(0, shift);
    const int64_t end = b + std::max<int64_t>(0, shift);
    if (first < int64_t(prev.startLBA) * sectorSize || end > (int64_t(t.endLBA) + 1) * sectorSize) {
        Console::Error("The read offset extends beyond the adjacent tracks.\n");
        return false;
    }

    const auto gapBytes = static_cast<size_t>(b - a);
    const auto patchBytes = static_cast<size_t>(std::abs(shift));
    const auto gapOffset = static_cast<size_t>(a + shift - first);
    std::vector<BYTE> audio(gapBytes + patchBytes, 0);
    bool complete = true;
    missing = false;
    for (int64_t pos = first; pos < end;) {
        if (g_interrupt.IsInterrupted()) return false;
        const int64_t within = pos % sectorSize;
        const int64_t next = std::min(end, pos + sectorSize - within);
        BYTE sector[AUDIO_SECTOR_SIZE];
        if (drive.ReadSectorAudioOnly(static_cast<DWORD>(pos / sectorSize), sector)) {
            std::copy_n(sector + within, next - pos, audio.data() + (pos - first));
        } else {
            complete = false;
            // A failed optional repair read must never discard readable PCM.
            if (pos < b + shift && next > a + shift) missing = true;
        }
        pos = next;
    }

    const auto exact = [](const TrackSource& file) {
        const auto& tr = *file.track;
        return file.dataBytes == (int64_t(tr.endLBA) - tr.startLBA + 1) * AUDIO_SECTOR_SIZE;
    };
    if (!complete && !missing)
        Console::Warning("Gap audio is intact, but boundary repair data could not be read.\n");
    if (complete && shift && exact(previous) && exact(source) &&
        prev.session == t.session && prev.endLBA + 1 == t.pregapLBA &&
        patchBytes <= std::min(previous.dataBytes, source.dataBytes)) {
        const auto left = audio.begin(), right = audio.begin() + gapBytes;
        const auto crossed = shift > 0 ? right : left;
        const auto corrected = shift > 0 ? left : right;
        if (!std::equal(crossed, crossed + patchBytes, corrected)) {
            source.crossed.assign(crossed, crossed + patchBytes);
            source.corrected.assign(corrected, corrected + patchBytes);
            const uint64_t start = uint64_t(source.binStartLBA) * AUDIO_SECTOR_SIZE;
            source.repairAt = shift > 0 ? start - gapBytes - patchBytes : start;
        }
    }
    if (gapOffset) std::memmove(audio.data(), audio.data() + gapOffset, gapBytes);
    audio.resize(gapBytes);
    source.gapAudio = std::move(audio);
    return true;
}

bool WriteSourcesToBin(const std::wstring& binPath, std::vector<TrackSource>& sources) {
    std::ofstream bin(binPath, std::ios::binary | std::ios::trunc);
    if (!bin) return false;
    std::vector<char> buffer(1024 * 1024);
    for (auto& source : sources) {
        if (g_interrupt.IsInterrupted()) return false;
        if (source.gapAudio.size() != uint64_t(source.skippedSectors) * AUDIO_SECTOR_SIZE)
            return false;
        for (size_t pos = 0; pos < source.gapAudio.size();) {
            if (g_interrupt.IsInterrupted()) return false;
            const auto bytes = std::min(buffer.size(), source.gapAudio.size() - pos);
            if (!bin.write(reinterpret_cast<const char*>(source.gapAudio.data() + pos), bytes)) return false;
            pos += bytes;
        }
        source.gapAudio = std::vector<BYTE>{};
        std::ifstream wav(source.wavPath, std::ios::binary);
        if (!wav.seekg(source.dataOffset)) return false;
        size_t remaining = source.dataBytes;
        while (remaining) {
            if (g_interrupt.IsInterrupted()) return false;
            const auto bytes = std::min(remaining, buffer.size());
            if (!wav.read(buffer.data(), bytes) || !bin.write(buffer.data(), bytes)) return false;
            remaining -= bytes;
        }
        const DWORD padding = source.sectorCount * AUDIO_SECTOR_SIZE - source.dataBytes;
        if (padding) {
            std::fill_n(buffer.data(), padding, char{});
            if (!bin.write(buffer.data(), padding)) return false;
        }
    }
    bin.close();
    return bin.good();
}

bool RepairSkippedAudio(const std::wstring& path, const std::vector<TrackSource>& sources, int offset) {
    std::fstream bin(path, std::ios::binary | std::ios::in | std::ios::out);
    if (!bin) return false;
    std::vector<const TrackSource*> matches;
    std::string tracks;
    for (size_t i = 1; i < sources.size(); ++i) {
        const auto& source = sources[i];
        if (source.crossed.empty()) continue;
        std::vector<BYTE> actual(source.crossed.size());
        if (!bin.seekg(source.repairAt) ||
            !bin.read(reinterpret_cast<char*>(actual.data()), actual.size())) return false;
        if (actual != source.crossed) continue; // Different rip, edit or already gap-corrected.
        matches.push_back(&source);
        if (!tracks.empty()) tracks += ", ";
        tracks += std::to_string(sources[offset > 0 ? i - 1 : i].track->trackNumber);
    }
    if (matches.empty()) return true;
    const std::string message = "The " + std::string(offset > 0 ? "ends" : "starts") +
        " of these tracks match audio shifted across a skipped pregap: " + tracks +
        ".\n\nReplace " + std::to_string(std::abs(int64_t(offset))) +
        " stereo samples per track in the burn image with the aligned source audio? "
        "Choose No for edited tracks. Original files are unchanged.";
    if (g_interrupt.IsInterrupted()) return false;
    if (!GuiInput::PromptYesNo("Repair skipped pregap boundaries", message.c_str(), true))
        return !g_interrupt.IsInterrupted();
    for (const auto* match : matches) {
        if (g_interrupt.IsInterrupted() || !bin.seekp(match->repairAt) ||
            !bin.write(reinterpret_cast<const char*>(match->corrected.data()), match->corrected.size()))
            return false;
    }
    bin.close();
    return bin.good();
}

// Drive metadata is raw CD-Text. Preserve UTF-8 when present and convert
// legacy single-byte Latin-1 into a single, quoted UTF-8 CUE field.
std::string CueText(const std::string& text) {
    const bool utf8 = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        text.data(), static_cast<int>(text.size()), nullptr, 0) > 0;
    std::string out;
    for (unsigned char c : text) {
        if (c < 0x20 || c == 0x7f) out += ' ';
        else if (c == '"') out += '\'';
        else if (!utf8 && c >= 128) {
            out += static_cast<char>(0xc0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3f));
        } else out += static_cast<char>(c);
    }
    return out;
}

bool WritePlaybackSub(const std::wstring& path, const std::vector<TrackSource>& sources,
    const std::string& catalog, DWORD total) {
    std::ofstream sub(path, std::ios::binary | std::ios::trunc);
    if (!sub) return false;
    for (size_t i = 0; i < sources.size(); ++i) {
        auto track = *sources[i].track;
        track.pregapLBA = sources[i].CueEdge();
        track.startLBA = sources[i].binStartLBA;
        track.endLBA = (i + 1 == sources.size() ? total : sources[i + 1].CueEdge()) - 1;
        for (DWORD at = track.pregapLBA; at <= track.endLBA; ++at) {
            if (at % 1024 == 0 && g_interrupt.IsInterrupted()) return false;
            BYTE raw[SUBCHANNEL_SIZE];
            BuildPlaybackSubchannel(raw, track, at, catalog);
            if (!sub.write(reinterpret_cast<const char*>(raw), sizeof(raw))) return false;
        }
    }
    sub.close();
    return sub.good();
}

bool WriteTempCue(const std::wstring& cuePath, const std::wstring& binPath,
    const std::vector<TrackSource>& sources, const DiscInfo& disc,
    const std::wstring& subPath) {
    std::ofstream cue(cuePath, std::ios::binary | std::ios::trunc);
    if (!cue) return false;
    if (!subPath.empty()) {
        // ArtifactTransaction creates ASCII scratch filenames.
        cue << GeneratedSubchannelCueMarker << "\nREM Subchannel in "
            << std::filesystem::path(subPath).filename().string() << '\n';
    }
    if (!disc.cdText.albumTitle.empty())
        cue << "TITLE \"" << CueText(disc.cdText.albumTitle) << "\"\n";
    if (!disc.cdText.albumArtist.empty())
        cue << "PERFORMER \"" << CueText(disc.cdText.albumArtist) << "\"\n";

    cue << "FILE \"" << std::filesystem::path(binPath).filename().string() << "\" BINARY\n";

    for (size_t i = 0; i < sources.size(); i++) {
        const auto& ts = sources[i];
        const auto& tr = *ts.track;

        cue << "  TRACK " << std::setfill('0') << std::setw(2) << tr.trackNumber << " AUDIO\n";
        cue << std::setfill(' ');

        // Per-track CD-Text
        if (tr.trackNumber > 0) {
            int idx0 = tr.trackNumber - 1;
            if (static_cast<size_t>(idx0) < disc.cdText.trackTitles.size() &&
                !disc.cdText.trackTitles[idx0].empty()) {
                cue << "    TITLE \"" << CueText(disc.cdText.trackTitles[idx0]) << "\"\n";
            }
            if (static_cast<size_t>(idx0) < disc.cdText.trackArtists.size() &&
                !disc.cdText.trackArtists[idx0].empty()) {
                cue << "    PERFORMER \"" << CueText(disc.cdText.trackArtists[idx0]) << "\"\n";
            }
        }
        if (!tr.isrc.empty()) {
            cue << "    ISRC " << tr.isrc << "\n";
        }

        if (ts.cueGap > 0) {
            std::ostringstream m;
            FormatMSF(ts.CueEdge(), m);
            cue << "    INDEX 00 " << m.str() << "\n";
        }
        std::ostringstream m;
        FormatMSF(ts.binStartLBA, m);
        cue << "    INDEX 01 " << m.str() << "\n";
    }

    cue.close();
    return cue.good();
}

// Wait until the drive reports media is ready (after disc swap).
bool WaitForDiscReady(OpticalDrive& copier, int timeoutSec) {
    for (int i = 0; i < timeoutSec; i++) {
        if (InterruptHandler::Instance().IsInterrupted() ||
            InterruptHandler::Instance().CheckEscapeKey()) {
            return false;
        }
        // TEST UNIT READY also works before a blank disc has a TOC.
        BYTE testCmd[6] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
        BYTE sk = 0, asc = 0, ascq = 0;
        if (copier.GetDriveRef().SendSCSIWithSense(testCmd, sizeof(testCmd),
            nullptr, 0, &sk, &asc, &ascq, true)) {
            return true;
        }
        Sleep(1000);
    }
    return false;
}

// Refuse a damaged or misaligned generated SUB before a media swap or erase.
bool ValidatePlaybackImage(OpticalDrive& copier, const std::wstring& bin, const std::wstring& cue,
    const std::wstring& sub, const std::vector<TrackSource>& sources) {
    std::vector<OpticalDrive::TrackWriteInfo> tracks;
    DWORD sectors = 0;
    std::string title, performer, catalog;
    if (!copier.LoadWriteSource(bin, cue, sub, tracks, sectors, title, performer, catalog) ||
        tracks.size() != sources.size()) return false;
    if (sub.empty()) return true;
    BurnSource files;
    const auto plan = WriteDiscInternal::InspectSource(files, bin, cue, sub, BurnMode::Playback,
        sectors, tracks, [] { return g_interrupt.IsInterrupted(); });
    if (!files.HasGeneratedPW() || !plan.CanWriteRaw() || plan.repaired ||
        plan.tracks.size() != sources.size()) return false;
    for (size_t i = 0; i < sources.size(); ++i) {
        const auto t = plan.Expected(plan.tracks[i]);
        if (t.index01 != sources[i].binStartLBA || t.edge != sources[i].CueEdge() ||
            bool(t.control & 1) != sources[i].track->hasPreemphasis) return false;
    }
    return true;
}

}  // namespace

void RunWriteTracksWorkflow(OpticalDrive& copier, DiscInfo& disc,
    const std::wstring& workDir, wchar_t& audioDrive, int* outStatus,
    bool* outDriveOrMediaChanged) {
    if (outStatus) *outStatus = 1;
    if (outDriveOrMediaChanged) *outDriveOrMediaChanged = false;

    Console::Info("\n(Enter 0 at any prompt to go back to menu)\n");
    Console::BoxHeading("How this workflow uses discs");
    {
        char msg[320];
        std::snprintf(msg, sizeof(msg),
            "  1. SOURCE disc (the audio CD you want to copy) must be in drive %c: NOW.\n"
            "     Pregap timing and pregap audio are read from it.\n"
            "  2. After the source-disc reads finish, you'll be asked to insert a\n"
            "     BLANK CD-R or CD-RW (same drive, or a different burner drive).\n",
            static_cast<char>(audioDrive));
        Console::Info(msg);
    }

    {
        std::vector<std::string> preflightWarnings;
        if (!copier.RunPreflightChecks(disc, preflightWarnings)) {
            std::string msg = "Source disc preflight reported issues:\n";
            for (const auto& w : preflightWarnings) {
                msg += "  - " + w + "\n";
            }
            msg += "\nContinue anyway?";
            if (!GuiInput::PromptYesNo("Disc preflight", msg.c_str())) {
                Console::Info("Write cancelled.\n");
                return;
            }
        }
    }

    // Validate the audio layout before selecting the writer.
    std::vector<TrackSource> sources;
    if (!PlanSourceTracks(disc, sources)) return;
    std::string emphasis;
    for (const auto& source : sources) {
        if (!source.track->hasPreemphasis) continue;
        if (!emphasis.empty()) emphasis += ", ";
        emphasis += std::to_string(source.track->trackNumber);
    }
    bool generateSub = false;
    if (!emphasis.empty()) {
        const auto warning = "The source disc uses pre-emphasis on tracks " + emphasis +
            ". SAO omits PRE flags. Unprocessed audio may sound too bright.";
        Console::Warning((warning + "\n").c_str());
        if (WorkflowChecks::SimulationRequested()) {
            if (!GuiInput::PromptYesNo("Pre-emphasis", (warning +
                "\n\nOnly SAO simulation is available. Simulate without PRE?").c_str(), true)) return;
        } else {
            const auto message = warning +
                "\n\nPreserve the PRE flags with generated Raw P-W?\n"
                "Yes = preserve PRE on a compatible burner. Decline SAO fallback to keep PRE.\n"
                "No = write without PRE, for example if the files have been de-emphasized.\n"
                "Cancel = stop.";
            const int answer = GuiInput::PromptYesNoCancel("Preserve pre-emphasis", message.c_str());
            if (answer < 0 || g_interrupt.IsInterrupted()) return;
            generateSub = answer == 1;
        }
    }

    // Pick burner drive up front
    // Mirrors the Write Disc (option 3) flow: surface the drive selector now
    // so the user knows which drive will burn before sitting through the long
    // source-disc reads. The actual swap (close source / open burner) is
    // deferred until after the source disc has been fully read.
    wchar_t burnerDrive = audioDrive;
    {
        std::vector<wchar_t> audioDrives;
        // Quiet scan — SelectWriterDrive prints the numbered list itself.
        std::vector<wchar_t> cdDrives = ScanDrives(audioDrives, /*verbose=*/false);
        if (cdDrives.empty()) {
            Console::Error("No CD/DVD drives detected.\n");
            return;
        }
        if (cdDrives.size() > 1) {
            char msg[160];
            std::snprintf(msg, sizeof(msg),
                "\nSource disc is in drive %c:. Pick the BURNER drive next "
                "(it can be the same drive — you'll swap discs later — or a "
                "different drive on this system).\n",
                static_cast<char>(audioDrive));
            Console::Info(msg);
            burnerDrive = SelectWriterDrive(cdDrives, audioDrive);
            if (!burnerDrive) {
                Console::Info("Write cancelled.\n");
                return;
            }
            if (burnerDrive == audioDrive) {
                Console::Info("Same drive selected — you'll be prompted to "
                    "eject the source and insert a blank after the reads finish.\n");
            }
            else {
                char m2[160];
                std::snprintf(m2, sizeof(m2),
                    "Burner drive %c: selected — the source disc can stay in "
                    "drive %c: while you load a blank into %c:.\n",
                    static_cast<char>(burnerDrive),
                    static_cast<char>(audioDrive),
                    static_cast<char>(burnerDrive));
                Console::Info(m2);
            }
        }
        PrintDriveIdentity(burnerDrive, "Selected burner drive");
        if (burnerDrive == audioDrive) {
            // Same drive — confirm it actually supports writing before we
            // commit to all the source-disc reads. (Cross-drive: write-
            // capability is checked after the swap, when we're open on the
            // burner.)
            DriveCapabilities caps;
            if (copier.DetectDriveCapabilities(caps) &&
                !(caps.writesCDR || caps.writesCDRW)) {
                Console::Error("Drive does not support CD-R/CD-RW writing.\n");
                return;
            }
        }
    }

    // Show the measured playback layout.
    Console::BoxHeading("Source disc pregap layout");
    uint64_t totalPregapFrames = 0;
    int tracksWithPregap = 0;
    for (const auto& input : sources) {
        const auto& tr = *input.track;
        const DWORD pregap = input.cueGap;
        DWORD sectors = (tr.endLBA >= tr.startLBA) ? (tr.endLBA - tr.startLBA + 1) : 0;
        int sec = static_cast<int>(sectors / 75);
        std::cout << "  Track " << std::setw(2) << tr.trackNumber
            << "  " << std::setw(2) << sec / 60 << ":"
            << std::setfill('0') << std::setw(2) << sec % 60 << std::setfill(' ');
        if (pregap > 0) {
            std::cout << "  Pregap " << std::setw(2) << pregap / 75 << "s "
                << std::setw(2) << pregap % 75 << "f";
            totalPregapFrames += pregap;
            tracksWithPregap++;
        }
        std::cout << "\n";
    }
    Console::Info("Total: ");
    std::cout << sources.size() << " audio track(s), "
        << tracksWithPregap << " with internal pregap ("
        << totalPregapFrames << " frames of pregap)\n";

    // Prompt for input folder via native folder picker
    Console::Info("\nChoose the folder containing the ripped track files (.wav / .flac)...\n");
    Console::Info("Files are matched to audio tracks in alphabetical order.\n");
    std::wstring folder = GuiInput::PromptForFolder(
        L"Choose folder with track files (.wav / .flac)", workDir);
    if (folder.empty()) {
        Console::Info("Cancelled (no source folder selected).\n");
        return;
    }
    folder = NormalizePath(folder);
    while (!folder.empty() && (folder.back() == L'\\' || folder.back() == L'/')) folder.pop_back();

    std::vector<std::wstring> files = ScanAudioFiles(folder);
    if (files.empty()) {
        Console::Error("No .wav or .flac files found in folder.\n");
        return;
    }
    if (files.size() != sources.size()) {
        Console::Error("File count mismatch: ");
        std::cout << files.size() << " audio file(s) in folder, but disc has "
            << sources.size() << " audio track(s).\n";
        return;
    }

    Console::Success("Matched files:\n");
    for (size_t i = 0; i < files.size(); i++) {
        std::cout << "  Track " << std::setw(2)
            << sources[i].track->trackNumber << " <- ";
        size_t slash = files[i].find_last_of(L"\\/");
        std::wcout << (slash == std::wstring::npos ? files[i] : files[i].substr(slash + 1)) << L"\n";
    }

    // Probe / decode each file
    ArtifactTransaction scratch(std::filesystem::path(workDir) / L"burn");
    const auto binPath = scratch.ScratchFile(L"image.bin").wstring();
    const auto cuePath = scratch.ScratchFile(L"image.cue").wstring();
    const auto subPath = generateSub ? scratch.ScratchFile(L"image.sub").wstring() : std::wstring{};
    if (binPath.empty() || cuePath.empty() || (generateSub && subPath.empty())) {
        Console::Error("Cannot create a private folder for burn preparation.\n");
        return;
    }

    bool anyMismatch = false;
    for (size_t i = 0; i < files.size(); i++) {
        if (g_interrupt.IsInterrupted()) return;
        TrackSource& ts = sources[i];
        const auto tempWav = scratch.ScratchFile(L"input-" + std::to_wstring(i) + L".wav").wstring();
        if (EndsWithLower(files[i], L".flac"))
            std::wcout << L"Decoding " << std::filesystem::path(files[i]).filename().wstring() << L"...\n";
        std::string err;
        if (!PrepareAudioFile(files[i], tempWav, ts, err, scratch)) {
            Console::Error("Track ");
            std::cout << ts.track->trackNumber << ": " << err << "\n";
            return;
        }
        const auto& tr = *ts.track;
        DWORD expectedSectors = (tr.endLBA >= tr.startLBA) ? (tr.endLBA - tr.startLBA + 1) : 0;
        if (expectedSectors != 0 && ts.sectorCount != expectedSectors) {
            anyMismatch = true;
            Console::Warning("Track ");
            std::cout << tr.trackNumber << ": expected " << expectedSectors
                << " sectors from TOC, file has " << ts.sectorCount << "\n";
        }
    }

    DWORD totalBinSectors = 0;
    if (!PlanBin(sources, totalBinSectors)) return;
    if (anyMismatch) {
        Console::Warning("Track lengths differ from the source TOC - the new disc's track\n");
        Console::Info("boundaries will follow the FILE lengths, not the source TOC.\n");
        if (!GuiInput::PromptYesNo("Continue?",
            "Track lengths differ from the source TOC. Continue?")) {
            return;
        }
    }

    // Check the original scan after file selection and again before releasing
    // the tray. Restore PureRead while the source drive is still open.
    int sourceReadOffset = 0;
    bool sourceReadOffsetKnown = false;
    std::string unreadable;
    {
        auto& drive = copier.GetDriveRef();
        DriveDoorLockGuard lock(drive);
        const auto unchanged = [&] {
            if (SameSource(copier, disc)) return true;
            if (outDriveOrMediaChanged) *outDriveOrMediaChanged = true;
            Console::Error("The source disc changed or could not be verified. Rescan before writing.\n");
            return false;
        };
        if (g_interrupt.IsInterrupted() || !unchanged()) return;
        PioneerVendor pioneerProbe(copier.GetDriveRef());
        const bool isPioneer = pioneerProbe.IsPioneerDrive();
        PioneerPureReadModeGuard sourceReadPureRead(copier.GetDriveRef(), isPioneer,
            PureReadMode::Perfect, /*requestRealTime=*/true);
        if (isPioneer) {
            if (sourceReadPureRead.engaged())
                Console::Success("Pioneer PureRead Perfect confirmed for source pregap reads.\n");
            else
                Console::Warning("Pioneer PureRead Perfect could not be enabled for source pregap reads.\n");
        }

        Console::Info("\nDetecting drive read offset...\n");
        OffsetDetectionResult sourceOffsetResult;
        sourceReadOffsetKnown = copier.DetectDriveOffset(sourceOffsetResult);
        sourceReadOffset = sourceReadOffsetKnown ? sourceOffsetResult.offset : 0;
        if (sourceReadOffsetKnown) {
            Console::Success("Source-drive read offset detected: ");
            std::cout << sourceReadOffset << " samples ("
                << sourceOffsetResult.details << ")\n";
        }
        else {
            Console::Warning("Source-drive read offset is unknown; using 0 samples "
                "for pregap alignment.\n");
        }
        if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
            Console::Warning("\n*** Cancelled by user ***\n");
            return;
        }

        for (size_t i = 1; i < sources.size(); ++i) {
            auto& input = sources[i];
            if (!input.skippedSectors) continue;
            if (g_interrupt.IsInterrupted() || (disc.mediaIdentity && !unchanged())) return;
            std::cout << "Reading " << input.skippedSectors << " omitted sector(s) before track "
                << input.track->trackNumber << "...\n";
            bool missing = false;
            if (!ReadPregapAudio(drive, sources[i - 1], input, sourceReadOffset, missing)) return;
            if (missing) {
                if (!unreadable.empty()) unreadable += ", ";
                unreadable += std::to_string(input.track->trackNumber);
            }
        }
        if (isPioneer && !sourceReadPureRead.Restore()) {
            Console::Error("Failed to restore the source drive's previous PureRead state. Burn aborted.\n");
            return;
        }
        if (g_interrupt.IsInterrupted() || !unchanged()) return;
    }
    if (!unreadable.empty()) {
        const std::string warning = "Unreadable pregap audio before tracks " + unreadable +
            ". Only the missing samples would be replaced with silence.";
        Console::Warning((warning + "\n").c_str());
        if (!GuiInput::PromptYesNo("Incomplete pregap audio", (warning + "\n\nContinue?").c_str(), true))
            return;
    }

    int burnerReadOffset = 0;
    bool burnerReadOffsetKnown = false;
    if (burnerDrive == audioDrive) {
        burnerReadOffset = sourceReadOffset;
        burnerReadOffsetKnown = sourceReadOffsetKnown;
    }
    else {
        Console::Info("Looking up the selected burner's AccurateRip read offset...\n");
        std::string burnerOffsetSource;
        burnerReadOffsetKnown = LookupDriveReadOffset(burnerDrive,
            burnerReadOffset, burnerOffsetSource);
        if (burnerReadOffsetKnown) {
            Console::Success("Selected-burner read offset: ");
            std::cout << burnerReadOffset << " samples (" << burnerOffsetSource << ")\n";
        }
        else {
            Console::Warning("No AccurateRip offset entry was found for the selected burner.\n");
        }
    }

    int writeOffsetCompensation = SelectWriteOffset(burnerReadOffset,
        burnerReadOffsetKnown);
    if (writeOffsetCompensation == WRITE_OFFSET_BACK || g_interrupt.IsInterrupted()) return;

    Console::Info("Building temp image (");
    std::cout << totalBinSectors << " sectors, "
        << (static_cast<long long>(totalBinSectors) * AUDIO_SECTOR_SIZE / (1024 * 1024))
        << " MB)...\n";

    if (!WriteSourcesToBin(binPath, sources) || !RepairSkippedAudio(binPath, sources, sourceReadOffset)) {
        if (!g_interrupt.IsInterrupted()) Console::Error("Failed writing the temporary audio image.\n");
        return;
    }
    for (const auto& input : sources)
        if (!input.tempWavPath.empty()) DeleteFileW(input.tempWavPath.c_str());

    if (writeOffsetCompensation != 0) {
        Console::Info("Applying write-offset compensation: ");
        std::cout << writeOffsetCompensation << " samples ("
            << (writeOffsetCompensation * 4) << " bytes)...\n";
        const uint64_t totalBytes = static_cast<uint64_t>(totalBinSectors) * AUDIO_SECTOR_SIZE;
        if (!ApplyFileSampleOffset(binPath, writeOffsetCompensation, totalBytes)) {
            Console::Error("Failed applying write-offset compensation.\n");
            return;
        }
    }

    if ((generateSub && !WritePlaybackSub(subPath, sources, disc.mcn, totalBinSectors)) ||
        !WriteTempCue(cuePath, binPath, sources, disc, subPath) ||
        !ValidatePlaybackImage(copier, binPath, cuePath, subPath, sources)) {
        if (!g_interrupt.IsInterrupted()) Console::Error("Could not prepare a valid playback image.\n");
        return;
    }
    if (g_interrupt.IsInterrupted()) return;
    Console::Success("Temp image ready.\n");

    // Load blank into the burner drive (chosen at step 2)
    if (burnerDrive == audioDrive) {
        // Same drive — eject the source disc and wait for the user to insert a blank.
        Console::BoxHeading("Time to swap discs");
        char info[200];
        std::snprintf(info, sizeof(info),
            "Drive %c: will eject. Remove the SOURCE disc and load a BLANK "
            "CD-R or CD-RW into the same drive, then click OK.\n",
            static_cast<char>(audioDrive));
        Console::Info(info);
        const bool sourceEjected = copier.Eject();
        if (sourceEjected && outDriveOrMediaChanged) {
            *outDriveOrMediaChanged = true;
        }

        if (!GuiInput::PromptForBlankDisc(audioDrive, audioDrive)) {
            Console::Info("Cancelled.\n");
            return;
        }
        if (outDriveOrMediaChanged) *outDriveOrMediaChanged = true;

        // Reopen so the drive re-detects the new media.
        copier.Close();
        Sleep(2000);
        if (!copier.Open(audioDrive)) {
            Console::Error("Failed to reopen drive after disc swap.\n");
            return;
        }
        if (!WaitForDiscReady(copier, 30)) {
            Console::Error("Drive did not become ready with the new disc.\n");
            return;
        }
        PrintDriveIdentity(audioDrive, "Using burner drive");
    }
    else {
        // Different drive — close source drive, open burner, prompt for blank
        // if the burner has no media loaded yet.
        wchar_t sourceDrive = audioDrive;
        Console::BoxHeading("Switching to burner drive");
        char switchMsg[240];
        std::snprintf(switchMsg, sizeof(switchMsg),
            "The source disc can stay in drive %c: (it's been fully read).\n"
            "Load a BLANK CD-R or CD-RW into drive %c: for burning.\n",
            static_cast<char>(sourceDrive),
            static_cast<char>(burnerDrive));
        Console::Info(switchMsg);

        copier.Close();
        if (!copier.Open(burnerDrive)) {
            Console::Error("Failed to open burner drive.\n");
            // Reopen the original audio drive so the rest of the program still has one.
            if (!copier.Open(audioDrive) && outDriveOrMediaChanged) {
                *outDriveOrMediaChanged = true;
            }
            return;
        }
        if (outDriveOrMediaChanged) *outDriveOrMediaChanged = true;
        audioDrive = burnerDrive;
        PrintDriveIdentity(audioDrive, "Using burner drive");

        if (!copier.GetDriveRef().TestUnitReady()) {
            if (!GuiInput::PromptForBlankDisc(burnerDrive, sourceDrive)) {
                Console::Info("Cancelled.\n");
                return;
            }
            if (!copier.GetDriveRef().WaitForDriveReady(30)) {
                Console::Error("Drive did not become ready with a disc.\n");
                return;
            }
        }

        // Now that we're open on the burner, verify it actually supports writing.
        DriveCapabilities caps;
        if (copier.DetectDriveCapabilities(caps) &&
            !(caps.writesCDR || caps.writesCDRW)) {
            Console::Error("Selected burner drive does not support CD-R/CD-RW writing.\n");
            return;
        }
    }

    // Detect rewritable / blank if necessary
    // Quiet: WriteDisc re-reports the media type just before the burn, so
    // suppress the duplicate readout here.
    bool isFull = false, isRewritable = false;
    if (!copier.CheckRewritableDisk(isFull, isRewritable, /*quiet=*/true)) {
        Console::Error("Cannot determine inserted disc type.\n");
        return;
    }
    if (isFull && !isRewritable) {
        Console::Error("Inserted disc is full and not rewritable.\n");
        return;
    }

    bool wasBlanked = false;

    if (isRewritable && isFull) {
        Console::Warning("CD-RW is full. Erase first?\n");
        std::cout << "1. Quick erase\n2. Full erase\n3. Cancel\nChoice: ";
        bool ok = false;
        int c = GetMenuChoice("Erase full CD-RW before writing?",
            "1. Quick erase\n"
            "2. Full erase\n"
            "3. Cancel",
            1, 3, 1, &ok);
        if (!ok || c == 3) { Console::Info("Cancelled.\n"); return; }
        if (!ContinueAfterErase(copier.BlankRewritableDisk(c == 1), outStatus) ||
            g_interrupt.IsInterrupted()) return;
        wasBlanked = true;
    }
    else if (isRewritable && !isFull) {
        Console::Info("CD-RW with available space.\n");
        std::cout << "1. Write directly\n2. Quick erase first\n3. Full erase first\nChoice: ";
        bool ok = false;
        int c = GetMenuChoice("CD-RW with free space - what now?",
            "1. Write directly\n"
            "2. Quick erase first\n"
            "3. Full erase first",
            1, 3, 1, &ok);
        if (!ok) { Console::Info("Cancelled.\n"); return; }
        if (c == 2 || c == 3) {
            if (!ContinueAfterErase(copier.BlankRewritableDisk(c == 2), outStatus) ||
                g_interrupt.IsInterrupted()) return;
            wasBlanked = true;
        }
    }

    int speed = copier.SelectWriteSpeed();

    Console::Info("\nUse power calibration?\n1. Yes (recommended)\n2. No\nChoice: ");
    bool calibrationOk = false;
    int calibChoice = GetMenuChoice("Use power calibration?",
        "Optical Power Calibration tunes laser power to the loaded disc.\n\n"
        "1. Yes (recommended)\n"
        "2. No",
        1, 2, 1, &calibrationOk);
    if (!calibrationOk) {
        Console::Info("Write cancelled.\n");
        return;
    }
    bool useCal = (calibChoice == 1);

    ReportRecording(copier.WriteDisc(binPath, cuePath, subPath, speed, useCal, wasBlanked), outStatus);
}
