// ============================================================================
// TrackRipWorkflow.cpp - Rip individual tracks to WAV or FLAC
//
// Workflow: track selection → format (WAV/FLAC) → speed → burst/safe mode →
// verification prompt → read disc → optional physical compare → check and publish files.
//
// FLAC output requires flac.exe on the system PATH.  If not found the track
// is saved as WAV and the user is notified.
// ============================================================================
#define NOMINMAX
#include "TrackRipWorkflow.h"
#include "ConsoleColors.h"
#include "FileUtils.h"
#include "GuiInput.h"
#include "InterruptHandler.h"
#include "MenuHelpers.h"
#include "PioneerVendor.h"
#include "Preservation.h"
#include "Progress.h"
#include "AudioFileSource.h"
#include "TrackFileOutput.h"
#include "TrackRipPlan.h"
#include <charconv>
#include <optional>
#include <algorithm>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <windows.h>

// Writes a standard 44-byte RIFF/WAVE file (16-bit stereo 44100 Hz PCM).
// Sectors are batched into a write buffer to reduce I/O call overhead.
static bool WriteWavFile(const std::wstring& path,
    const DiscInfo& read, const TrackRip::Slice& slice) {
    const DWORD sectorCount = slice.count;
    unsigned long long dataSize64 =
        static_cast<unsigned long long>(sectorCount) * AUDIO_SECTOR_SIZE;
    if (dataSize64 > 0xFFFFFFFFull - 36ull)
        return false;

    std::ofstream out(path, std::ios::binary);
    if (!out) return false;

    uint32_t dataSize = static_cast<uint32_t>(dataSize64);
    uint32_t fileSize = dataSize + 36;
    uint16_t audioFmt = 1, ch = 2, bps = 16;
    uint32_t rate = 44100;
    uint16_t blockAlign = ch * (bps / 8);
    uint32_t byteRate = rate * blockAlign;
    uint32_t fmtSize = 16;

    out.write("RIFF", 4);
    out.write(reinterpret_cast<const char*>(&fileSize), 4);
    out.write("WAVE", 4);
    out.write("fmt ", 4);
    out.write(reinterpret_cast<const char*>(&fmtSize), 4);
    out.write(reinterpret_cast<const char*>(&audioFmt), 2);
    out.write(reinterpret_cast<const char*>(&ch), 2);
    out.write(reinterpret_cast<const char*>(&rate), 4);
    out.write(reinterpret_cast<const char*>(&byteRate), 4);
    out.write(reinterpret_cast<const char*>(&blockAlign), 2);
    out.write(reinterpret_cast<const char*>(&bps), 2);
    out.write("data", 4);
    out.write(reinterpret_cast<const char*>(&dataSize), 4);

    // Batch writes: ~150 KB per I/O call instead of one per sector
    constexpr size_t WRITE_BATCH = 64;
    std::vector<BYTE> buf(WRITE_BATCH * AUDIO_SECTOR_SIZE);
    size_t buffered = 0;

    for (size_t i = 0; i < sectorCount; i++) {
        if (g_interrupt.IsInterrupted()) return false;
        TrackRip::Pcm pcm;
        if (!slice.Sector(read, static_cast<DWORD>(i), pcm)) return false;
        memcpy(buf.data() + buffered * AUDIO_SECTOR_SIZE, pcm.data(), pcm.size());
        buffered++;
        if (buffered == WRITE_BATCH) {
            out.write(reinterpret_cast<const char*>(buf.data()),
                buffered * AUDIO_SECTOR_SIZE);
            buffered = 0;
        }
    }
    if (buffered > 0) {
        out.write(reinterpret_cast<const char*>(buf.data()),
            buffered * AUDIO_SECTOR_SIZE);
    }

    out.close();
    return out.good();
}

namespace {
bool Stopped() {
    return g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey();
}

bool ConfirmReplacement(const std::vector<std::filesystem::path>& existing) {
    std::string message = "Replace " + std::to_string(existing.size()) + " existing file(s)?\n";
    for (size_t i = 0; i < existing.size(); ++i) {
        std::wcout << L"Existing file: " << existing[i].wstring() << L"\n";
        if (i >= 8) continue;
        const auto path = existing[i].u8string();
        message += "\n";
        message.append(path.begin(), path.end());
    }
    if (existing.size() > 8) message += "\n... See the log for the complete list.";
    message += "\n\nChoose No to keep all existing files and discard this rip.";
    return GuiInput::PromptYesNo("Replace existing rip files?", message.c_str(), true);
}

bool MatchesWav(const std::wstring& path, const DiscInfo& read, const TrackRip::Slice& slice) {
    WavPayload wav;
    std::string error;
    if (!ProbeWavFile(path, wav, error) || wav.dataBytes != uint64_t{slice.count} * AUDIO_SECTOR_SIZE)
        return false;
    std::ifstream file(path, std::ios::binary);
    file.seekg(wav.dataOffset);
    TrackRip::Pcm saved, expected;
    for (DWORD i = 0; i < slice.count; ++i) {
        if (g_interrupt.IsInterrupted() || !slice.Sector(read, i, expected) ||
            !file.read(reinterpret_cast<char*>(saved.data()), saved.size()) || saved != expected)
            return false;
    }
    return true;
}

bool ConvertWavToFlac(const std::wstring& wav, const std::wstring& flac, ArtifactTransaction& scratch) {
    std::wstring cmd = L"flac --best --verify --silent --force -o \"" + flac + L"\" \"" + wav + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (Stopped() || !CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return false;
    const auto wait = WaitForDecoder(
        [&](DWORD ms) { return WaitForSingleObject(pi.hProcess, ms); },
        [&] { TerminateProcess(pi.hProcess, ERROR_CANCELLED); }, Stopped);
    DWORD exitCode = 1;
    const bool ok = wait == DecoderWait::Finished &&
        GetExitCodeProcess(pi.hProcess, &exitCode) && exitCode == 0;
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (wait == DecoderWait::Unconfirmed) {
        scratch.RetainScratch();
        Console::Error("Encoder exit unconfirmed. Retaining temporary files.\n");
        g_interrupt.SetInterrupted(true);
    }
    return ok && !Stopped();
}

bool StageTrack(ArtifactTransaction& album, const std::wstring& base, bool flac,
    const DiscInfo& read, const TrackRip::Slice& slice, std::wstring& path) {
    auto write = [&](const auto& wav) { return WriteWavFile(wav, read, slice); };
    auto validate = [&](const std::wstring& file, bool compressed, ArtifactTransaction& scratch) {
        if (!compressed) return MatchesWav(file, read, slice);
        const auto decoded = scratch.ScratchFile(L"decoded.wav").wstring();
        return !decoded.empty() && DecodeFlacToWav(file, decoded, scratch) && MatchesWav(decoded, read, slice);
    };
    bool fallback = false;
    if (!StageTrackArtifact(album, base, flac, write, ConvertWavToFlac, validate, path, fallback))
        return false;
    if (fallback) {
        Console::Warning("FLAC conversion or PCM validation failed. Using checked WAV fallback for track ");
        std::cout << slice.number << ".\n";
    }
    return true;
}

std::wstring TrackName(const DiscInfo& disc, const TrackInfo& t) {
    // Build filename: "02. Artist - Title" or "Track 02"
    std::wostringstream prefix;
    prefix << std::setfill(L'0') << std::setw(2) << t.trackNumber << L". ";

    std::wstring baseName;
    bool hasCDText = (t.trackNumber > 0 &&
        static_cast<size_t>(t.trackNumber) <= disc.cdText.trackTitles.size() &&
        !disc.cdText.trackTitles[t.trackNumber - 1].empty());

    if (hasCDText) {
        std::string title = disc.cdText.trackTitles[t.trackNumber - 1];
        std::string artist;
        if (t.trackNumber > 0 &&
            static_cast<size_t>(t.trackNumber) <= disc.cdText.trackArtists.size() &&
            !disc.cdText.trackArtists[t.trackNumber - 1].empty()) {
            artist = disc.cdText.trackArtists[t.trackNumber - 1];
        }
        std::string narrow = artist.empty() ? title : (artist + " - " + title);

        std::wstring wide;
        if (Utf8ToWide(narrow, wide)) {
            std::wstring sanitized = SanitizeFilename(wide);
            if (!sanitized.empty()) {
                baseName = prefix.str() + sanitized;
            }
        }
    }

    if (baseName.empty()) {
        baseName = L"Track " + prefix.str().substr(0, 2);
    }
    return baseName;
}

// Track selection — returns indices into disc.tracks (audio only).
static std::vector<int> SelectTracks(const DiscInfo& disc) {
    std::vector<int> audioIdx;
    for (int i = 0; i < static_cast<int>(disc.tracks.size()); i++) {
        if (disc.tracks[i].isAudio && disc.tracks[i].session == 1)
            audioIdx.push_back(i);
    }
    if (audioIdx.empty()) {
        Console::Warning("No session 1 audio tracks available.\n");
        return {};
    }

    std::cout << "\n=== Track Selection ===\n";
    std::cout << "0. Back to menu\n";
    std::cout << "1. All audio tracks (" << audioIdx.size() << " tracks)\n";
    std::cout << "2. Select individual tracks\n";
    std::cout << "Choice: ";

    std::string trackSelMsg =
        "0. Back to menu\n"
        "1. All audio tracks (" + std::to_string(audioIdx.size()) + " tracks)\n"
        "2. Select individual tracks";
    int c = GetMenuChoice("Track Selection", trackSelMsg.c_str(), 0, 2, 1);

    if (c == 0) return {};
    if (c == 1) return audioIdx;

    // List tracks
    std::cout << "\nAudio tracks:\n";
    for (int idx : audioIdx) {
        const auto& t = disc.tracks[idx];
        DWORD sectors = t.endLBA - t.startLBA + 1;
        int secs = static_cast<int>(sectors / 75);
        std::cout << "  " << std::setw(2) << t.trackNumber << ". "
            << std::setw(2) << secs / 60 << ":"
            << std::setfill('0') << std::setw(2) << secs % 60
            << std::setfill(' ');
        if (t.trackNumber > 0 &&
            static_cast<size_t>(t.trackNumber) <= disc.cdText.trackTitles.size() &&
            !disc.cdText.trackTitles[t.trackNumber - 1].empty()) {
            std::cout << "  " << disc.cdText.trackTitles[t.trackNumber - 1];
        }
        std::cout << "\n";
    }

    std::string line = GuiInput::PromptString("Track selection",
        "Enter track numbers separated by spaces (e.g. 1 3 5), or 0 to cancel:",
        std::string());
    if (line.empty() || line == "0") return {};

    std::istringstream input(line);
    std::string token;
    std::vector<int> selected;
    while (input >> token) {
        int number = 0;
        const auto end = token.data() + token.size();
        auto parsed = std::from_chars(token.data(), end, number);
        auto match = std::find_if(audioIdx.begin(), audioIdx.end(), [&](int i) {
            return disc.tracks[i].trackNumber == number;
        });
        if (parsed.ec != std::errc{} || parsed.ptr != end || match == audioIdx.end()) {
            Console::Warning("Invalid selection. Enter only available audio track numbers separated by spaces.\n");
            return {};
        }
        if (std::find(selected.begin(), selected.end(), *match) == selected.end())
            selected.push_back(*match);
    }
    std::sort(selected.begin(), selected.end());
    return selected;
}

static int SelectOutputFormat() {
    std::cout << "\n=== Output Format ===\n";
    std::cout << "0. Back to menu\n";
    std::cout << "1. WAV (uncompressed, maximum compatibility)\n";
    std::cout << "2. FLAC (lossless compressed - requires flac.exe on PATH)\n";
    std::cout << "Choice: ";
    int c = GetMenuChoice("Output Format",
        "0. Back to menu\n"
        "1. WAV (uncompressed, maximum compatibility)\n"
        "2. FLAC (lossless compressed - requires flac.exe on PATH)",
        0, 2, 1);
    if (c == 0) return -1;
    std::cout << (c == 1 ? "Output format: WAV\n" : "Output format: FLAC\n");
    return c - 1;  // 0 = WAV, 1 = FLAC
}

static int SelectRipMode(int selectedSpeed) {
    std::string speedLabel = (selectedSpeed == 0)
        ? "maximum speed" : (std::to_string(selectedSpeed) + "x");
    std::cout << "\n=== Rip Mode ===\n";
    std::cout << "0. Back to menu\n";
    std::cout << "1. Safe (re-reads on error, C2-guided, recommended)\n";
    std::cout << "2. Burst (" << speedLabel << ", no secure re-reads, fastest)\n";
    std::cout << "Choice: ";
    std::string ripModeMsg =
        "0. Back to menu\n"
        "1. Safe (re-reads on error, C2-guided, recommended)\n"
        "2. Burst (" + speedLabel + ", no secure re-reads, fastest)";
    int c = GetMenuChoice("Rip Mode", ripModeMsg.c_str(), 0, 2, 1);
    if (c == 0) return -1;
    std::cout << (c == 1 ? "Safe mode selected\n" : "Burst mode selected\n");
    return c;  // 1 = safe, 2 = burst
}

static int SelectVerifyMode() {
    std::cout << "\n=== Verification ===\n";
    std::cout << "0. Back to menu\n";
    std::cout << "1. None (rip only)\n";
    std::cout << "2. Verify ripped track(s) against physical disk (Test & Copy)\n";
    std::cout << "3. Verify with auto-retry on mismatch (up to 3 retries)\n";
    std::cout << "Choice: ";
    int c = GetMenuChoice("Verification",
        "0. Back to menu\n"
        "1. None (rip only)\n"
        "2. Verify ripped track(s) against physical disk (Test & Copy)\n"
        "3. Verify with auto-retry on mismatch (up to 3 retries)",
        0, 3, 1);
    if (c == 0) return -1;
    if (c == 1) std::cout << "No verification selected\n";
    else if (c == 2) std::cout << "Verify against disk selected\n";
    else std::cout << "Verify with auto-retry selected\n";
    return c;  // 1 = skip, 2 = verify once, 3 = verify with retry
}
// Only change settings whose previous state can be restored. Quiet and
// Fragile are independent of whether the requested PureRead mode engaged.
class ExtractionSettings {
    ScsiDrive& drive;
    PioneerVendor pioneer;
    std::optional<PioneerPureReadModeGuard> pureRead;
    std::optional<PioneerSpeedMode> previousSpeed;
    bool restoreFragile = false;
    PioneerCapabilities caps{};
public:
    // The minimum-speed probe itself sends SET CD SPEED, including the
    // Pioneer speed-mode byte. Snapshot before that probe, even on Cancel.
    explicit ExtractionSettings(ScsiDrive& device) : drive(device), pioneer(device) {
        if (!pioneer.IsPioneerDrive()) return;
        if (!pioneer.ReadCapabilities(caps) || !caps.valid) {
            Console::Warning("Pioneer settings unavailable. Leaving the extraction preset unchanged.\n");
            return;
        }
        if (caps.advancedQuietSupport && caps.advancedQuietCurrent <= 3)
            previousSpeed = static_cast<PioneerSpeedMode>(caps.advancedQuietCurrent);
    }
    bool IsPioneer() { return pioneer.IsPioneerDrive(); }
    bool Apply() {
        if (Stopped() || !caps.valid) return !Stopped();
        if (caps.pureReadSupport) {
            const int choice = GetMenuChoice("Pioneer PureRead Mode",
                "1. Master - allow interpolation after retries\n"
                "2. Perfect - report unreadable samples without interpolation", 1, 2, 1);
            if (Stopped()) return false;
            const auto requested = choice == 2 ? PureReadMode::Perfect : PureReadMode::Master;
            pureRead.emplace(drive, true, requested, caps.realTimePureReadSupport);
            if (!pureRead->engaged()) {
                Console::Error("Cannot confirm the requested PureRead mode. Rip cancelled.\n");
                return false;
            }
            Console::Success(choice == 2 ? "PureRead Perfect confirmed.\n" : "PureRead Master confirmed.\n");
        }
        if (!Stopped() && previousSpeed) {
            if (!pioneer.SetSpeedMode(PioneerSpeedMode::Quiet, false))
                Console::Warning("Could not enable Quiet mode.\n");
        }
        if (!Stopped() && caps.fragileCdSupport && !caps.fragileCdOn) {
            restoreFragile = true;
            if (!pioneer.SetFragileCdMode(true, false))
                Console::Warning("Could not enable Fragile CD mode.\n");
        }
        return !Stopped();
    }
    bool Restore() {
        if (restoreFragile && pioneer.SetFragileCdMode(false, false)) restoreFragile = false;
        if (previousSpeed && pioneer.SetSpeedMode(*previousSpeed, false)) previousSpeed.reset();
        const bool restored = !pureRead || pureRead->Restore();
        return restored && !previousSpeed && !restoreFragile;
    }
    ~ExtractionSettings() {
        if (!Restore()) Console::Warning("Failed to restore previous Pioneer drive settings.\n");
    }
};

struct ReadPass {
    DiscInfo data;
    SecureRipResult secure;
    std::vector<DWORD> errors;
};

struct Reader {
    OpticalDrive& drive;
    const DiscInfo& layout;
    const TrackRip::Plan& plan;
    SecureRipConfig config;
    int speed, errorMode;
    bool burst;

    bool Run(ReadPass& pass, bool verify, const char* label) const {
        if (Stopped()) return false;
        auto& data = pass.data;
        data.tracks = plan.reads;
        data.leadOutLBA = layout.leadOutLBA;
        data.audioLeadOutLBA = layout.audioLeadOutLBA;
        data.mediaIdentity = layout.mediaIdentity;
        data.includeSubchannel = false;
        data.pregapMode = PregapMode::Skip;
        data.enableC2Detection = !burst && config.useC2;
        data.enableCacheDefeat = !burst || verify;
        ProgressIndicator progress;
        progress.SetLabel(label);
        progress.Start();
        auto report = MakeProgressCallback(&progress);
        const bool read = burst
            ? drive.ReadDiscBurst(data, report, speed, verify ? 2 : errorMode, verify ? &layout : nullptr)
            : drive.ReadDiscSecure(data, config, pass.secure, report, &layout);
        progress.Finish(read && !Stopped());
        if (!read || Stopped()) return false;
        std::sort(data.badSectors.begin(), data.badSectors.end());
        pass.errors = TrackRip::ProblemSectors(data, pass.secure);
        return true;
    }
};

bool EqualAudio(const TrackRip::Slice& slice, const DiscInfo& a, const DiscInfo& b) {
    TrackRip::Pcm first, second;
    for (DWORD i = 0; i < slice.count; ++i) {
        if (g_interrupt.IsInterrupted() || !slice.Sector(a, i, first) ||
            !slice.Sector(b, i, second) || first != second) return false;
    }
    return true;
}

// Only the last complete comparison determines success. Keep all earlier
// instability, even on tracks that matched before a retry for another track.
bool Verify(const Reader& reader, const ReadPass& rip, int mode, PreservationManifestContext& manifest) {
    const auto& tracks = reader.plan.tracks;
    std::vector<bool> affected(tracks.size());
    bool canVerify = false;
    for (size_t i = 0; i < tracks.size(); ++i) {
        affected[i] = tracks[i].Affected(rip.errors);
        if (!affected[i]) canVerify = true;
    }
    bool passed = false;
    const int attempts = mode == 3 ? 4 : (mode == 2 ? 1 : 0);
    for (int attempt = 0; canVerify && attempt < attempts && !passed; ++attempt) {
        if (Stopped()) return false;
        if (attempt) std::cout << "Verification retry " << attempt << " of 3.\n";
        ReadPass check;
        const bool completed = reader.Run(check, true, attempt ? "  Retrying" : "  Verifying");
        if (Stopped()) return false;
        if (!completed) {
            Console::Warning("Independent verification read could not be completed.\n");
            std::fill(affected.begin(), affected.end(), true);
            continue;
        }
        bool retryable = false;
        passed = true;
        for (size_t i = 0; i < tracks.size(); ++i) {
            const auto& track = tracks[i];
            const bool badRip = track.Affected(rip.errors);
            const bool badRead = badRip || track.Affected(check.errors);
            const bool match = !badRead && EqualAudio(track, rip.data, check.data);
            if (Stopped()) return false;
            std::cout << "  Track " << track.number << (badRead ? " [READ ERRORS OR UNCONFIRMED]\n"
                : match ? " [MATCH]\n" : " [MISMATCH]\n");
            if (!match) {
                passed = false;
                affected[i] = true;
                if (!badRip) retryable = true;
            }
        }
        if (!retryable) break;
    }
    for (size_t i = 0; i < tracks.size(); ++i)
        if (affected[i]) manifest.verificationAffectedTracks.push_back(tracks[i].number);

    manifest.verificationMethod = attempts ? "Physical byte comparison" : "Not performed";
    if (!attempts) {
        manifest.verificationStatus = "UNVERIFIED";
        manifest.verificationNote = rip.errors.empty() ? "No independent physical re-read was requested."
            : "No comparison requested. Extraction includes unreadable or unconfirmed sectors.";
    } else if (!passed) {
        manifest.verificationStatus = "NOT VERIFIED";
        manifest.verificationNote = "One or more tracks lack a confirmed byte-identical physical re-read.";
    } else if (!manifest.verificationAffectedTracks.empty()) {
        manifest.verificationStatus = "VERIFIED WITH CAUTION";
        manifest.verificationNote = "A later read matched, but earlier verification instability was observed.";
    } else {
        manifest.verificationStatus = "VERIFIED";
        manifest.verificationNote = "Each saved track matched an independent physical re-read.";
    }
    return !Stopped();
}

} // namespace

bool RunTrackRipWorkflow(OpticalDrive& copier, DiscInfo& source, const std::wstring& /*workDir*/) {
    if (Stopped()) return false;
    // The menu owns the original TOC, cached reads and previous settings.
    // Keep the full TOC for disc IDs. Only Reader uses trimmed physical spans.
    DiscInfo disc;
    disc.tracks = source.tracks;
    disc.cdText = source.cdText;
    disc.rawTocEntries = source.rawTocEntries;
    disc.leadOutLBA = source.leadOutLBA;
    disc.audioLeadOutLBA = source.audioLeadOutLBA;
    disc.sessionCount = source.sessionCount;
    disc.mediaIdentity = source.mediaIdentity;
    disc.subchannelWarnings = source.subchannelWarnings;
    disc.selectedSession = 1;
    disc.pregapMode = PregapMode::Skip;
    disc.includeSubchannel = false;
    std::vector<std::string> warnings;
    if (!copier.RunPreflightChecks(disc, warnings)) {
        std::string message = "Disc preflight reported issues:\n";
        for (const auto& warning : warnings) message += "  - " + warning + "\n";
        message += "\nContinue anyway?";
        if (!GuiInput::PromptYesNo("Disc preflight", message.c_str())) return false;
    }
    if (disc.sessionCount > 1) Console::Info("Multi-session disc - using session 1 audio only.\n");
    const auto selected = SelectTracks(disc);
    if (selected.empty()) return false;
    const int format = SelectOutputFormat();
    if (format < 0) return false;
    const bool flac = static_cast<TrackOutputFormat>(format) == TrackOutputFormat::FLAC;
    if (flac && !FlacDecoderAvailable())
        Console::Warning("FLAC is unavailable. Tracks will be saved as WAV.\n");

    ScopedDriveSpeed restoreSpeed(copier.GetDriveRef());
    ExtractionSettings settings(copier.GetDriveRef());
    if (Stopped()) return false;
    const int speed = copier.SelectSpeed();
    const int mode = SelectRipMode(speed);
    if (mode < 0) return false;
    const bool burst = mode == 2;
    const int errorMode = copier.SelectErrorHandling();
    if (errorMode < 0) return false;
    const int verifyMode = SelectVerifyMode();
    if (verifyMode < 0) return false;
    bool offsetOk = false;
    disc.driveOffset = copier.SelectOffset(&offsetOk);
    if (!offsetOk || Stopped()) return false;

    TrackRip::Plan plan;
    if (!plan.Build(disc, selected)) {
        Console::Error("Invalid audio boundaries or drive offset. No tracks were written.\n");
        return false;
    }
    auto folder = GuiInput::PromptForFolder(L"Choose output directory for ripped tracks");
    if (folder.empty() || Stopped()) return false;
    folder = NormalizePath(folder);
    if (!CreateDirectoryRecursive(folder)) {
        Console::Error("Cannot create output directory.\n");
        return false;
    }
    const auto required = plan.SpaceRequired(flac);
    const auto sectors = (required + AUDIO_SECTOR_SIZE - 1) / AUDIO_SECTOR_SIZE;
    if (sectors > MAXDWORD || !copier.CheckDiskSpace(folder, static_cast<DWORD>(sectors))) {
        const auto message = "The rip and temporary files need approximately " +
            std::to_string((required + 1048575) / 1048576) + " MB. Continue anyway?";
        if (!GuiInput::PromptYesNo("Low disk space", message.c_str(), true)) return false;
    }
    if (Stopped()) return false;

    DriveCapabilities caps{};
    const bool detected = copier.DetectDriveCapabilities(caps);
    if (Stopped()) return false;
    const bool pioneer = settings.IsPioneer();
    if (!settings.Apply()) return false;
    SecureRipConfig config{};
    if (!burst) {
        config = copier.GetSecureRipConfig(SecureRipMode::Standard);
        config.maxSpeed = speed;
        config.cacheDefeat = true;
        config.useC2 = config.c2Guided = detected && caps.supportsC2ErrorReporting && !pioneer;
        if (!detected) Console::Warning("Capabilities unavailable. Using Standard without C2.\n");
    }
    PioneerPureReadSession monitoring(copier.GetDriveRef());
    const bool monitor = pioneer && monitoring.Begin();
    Reader reader{copier, disc, plan, config, speed, errorMode, burst};
    ReadPass rip;
    if (!reader.Run(rip, false, "  Ripping")) {
        if (!Stopped()) Console::Error("Disc read failed. No tracks were written.\n");
        return false;
    }
    disc.mediaIdentity = rip.data.mediaIdentity;
    disc.errorCount = rip.data.errorCount;
    disc.badSectors = rip.data.badSectors;
    if (disc.errorCount && errorMode == 1) {
        Console::Error("Aborting on unreadable sectors. No tracks were written.\n");
        return false;
    }
    if (!rip.errors.empty()) {
        std::cout << "Unreadable sectors: " << disc.errorCount
                  << ". Unconfirmed sectors (including partial recovery): "
                  << rip.errors.size() - disc.badSectors.size() << ".\n";
        Console::Warning("Audio may contain silence or unconfirmed samples. See the manifest for affected LBAs.\n");
    }

    PreservationManifestContext manifest;
    manifest.workflow = "Selected-track rip";
    manifest.drive = detected ? &caps : nullptr;
    manifest.copyReadMode = burst ? "Burst" : "Standard";
    manifest.copyRead = burst ? nullptr : &rip.secure;
    if (!Verify(reader, rip, verifyMode, manifest)) {
        Console::Warning("Verification cancelled. No tracks were written.\n");
        return false;
    }
    PioneerPureReadSummary summary;
    const bool haveSummary = monitor && monitoring.Finish(summary);
    if (haveSummary) PrintPioneerPureReadSummary(summary);
    else if (monitor) Console::Warning("Pioneer counters unavailable for this extraction.\n");
    if (!settings.Restore()) {
        Console::Error("Could not restore Pioneer settings. No tracks were written.\n");
        return false;
    }
    if (Stopped()) return false;

    const std::filesystem::path directory(folder);
    const auto manifestPath = directory / L"OptiScan_tracks.manifest.json";
    ArtifactTransaction album{manifestPath, Stopped, ConfirmReplacement};
    for (size_t i = 0; i < selected.size(); ++i) {
        const auto& track = disc.tracks[selected[i]];
        const auto base = directory / TrackName(disc, track);
        std::wstring staged;
        if (!StageTrack(album, base.wstring(), flac, rip.data, plan.tracks[i], staged)) {
            if (!Stopped()) Console::Error("Track write or PCM validation failed. Discarding this rip.\n");
            return false;
        }
        manifest.artifacts.push_back(staged);
    }
    if (haveSummary) {
        const auto report = album.StageNamed(directory / L"PioneerPureRead.log");
        if (report.empty() || !SavePioneerPureReadSummary(report.wstring(), summary, manifest.workflow,
            manifest.verificationStatus)) {
            Console::Error("Could not stage the PureRead report. Discarding this rip.\n");
            return false;
        }
        manifest.artifacts.push_back(report.wstring());
    }
    const auto writeOffset = AnalyzePreservationWriteOffset(rip.data);
    manifest.writeOffset = &writeOffset;
    if (!PublishPreservationSet(album, disc, manifest, manifestPath.wstring())) {
        Console::Warning("The track set was not published.\n");
        return false;
    }
    std::wcout << L"Preservation manifest saved to " << manifestPath.wstring() << L"\n";
    std::cout << manifest.verificationStatus << ". " << manifest.verificationNote << "\n";
    if (!manifest.verificationAffectedTracks.empty()) {
        std::cout << "Affected tracks:";
        for (int number : manifest.verificationAffectedTracks) std::cout << ' ' << number;
        std::cout << "\n";
    }
    if (manifest.verificationStatus == "NOT VERIFIED") {
        Console::Warning("Rip files were saved, but physical verification was unsuccessful.\n");
        return false;
    }
    if (manifest.verificationStatus == "VERIFIED WITH CAUTION")
        Console::Warning("VERIFIED WITH CAUTION - intermittent read instability.\n");
    Console::Success("Rip complete.\n");
    return true;
}
