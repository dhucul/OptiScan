#define NOMINMAX
#include "CopyWorkflow.h"
#include "CopyQRecovery.h"
#include "InterruptHandler.h"
#include "WriteDiscInternal.h"
#include "ArtifactTransaction.h"
#include <algorithm>
#include <fstream>
#include <new>
#include <ostream>

namespace {
const char* AudioResult(bool hasAudio, CopyVerificationStatus audio) {
    if (!hasAudio) return "[N/A] Audio integrity | No audio tracks in this copy.";
    switch (audio) {
    case CopyVerificationStatus::Verified:
        return "[OK] Audio integrity | Verified by AccurateRip.";
    case CopyVerificationStatus::Mismatch:
        return "[WARN] Audio integrity | AccurateRip mismatch on one or more tracks.";
    case CopyVerificationStatus::Inconclusive:
        return "[WARN] Audio integrity | AccurateRip inconclusive.";
    default:
        return "[SKIP] Audio integrity | AccurateRip not performed.";
    }
}

// Assess only the saved source. Recorder and medium checks still belong to Write Disc.
std::string BurnResult(OpticalDrive& copier, const std::wstring& base, bool prepared) {
    const auto stopped = [] { return g_interrupt.IsInterrupted(); };
    constexpr auto cancelled = "[SKIP] Burn suitability | Source check cancelled.";
    if (stopped()) return cancelled;
    const auto bin = base + L".bin", cue = base + L".cue", sub = base + L".sub";
    std::vector<OpticalDrive::TrackWriteInfo> tracks;
    DWORD sectors = 0;
    std::string title, performer, catalog;
    if (!copier.LoadWriteSource(bin, cue, sub, tracks, sectors, title, performer, catalog, false))
        return "[WARN] Burn suitability | The saved BIN/CUE failed the writer's layout checks.";

    BurnSource source;
    const auto image = WriteDiscInternal::InspectSource(source, bin, cue, sub,
        prepared ? BurnMode::Playback : BurnMode::Archival, sectors, tracks, stopped);
    if (stopped()) return cancelled;
    if (prepared) {
        if (!image.ready || image.repaired)
            return "[WARN] Burn suitability | Generated P/Q failed the playback check. " + image.reason;
        return "[OK] Burn suitability | Generated P/Q passed playback checks. "
            "Choose Write Disc option 1 (Playback compatibility). Decline SAO fallback to keep these positions.";
    }
    if (!image.ready) {
        const auto reason = image.reason.empty() ? "CUE does not declare the SUB" : image.reason;
        const bool hasFullFile = image.sub.size() == sectors;
        return "[WARN] Burn suitability | Archival checks failed (" + reason +
            "). SAO would regenerate subchannels." +
            (hasFullFile ? " Raw P-W as saved keeps the errors." : "");
    }
    if (image.repaired)
        return "[WARN] Burn suitability | Archival mode requires " + std::to_string(image.repaired) +
            " Q packet repair(s) at write time. Saved SUB unchanged.";
    return "[OK] Burn suitability | Captured P-W passed archival checks. Requires a compatible recorder and medium.";
}
}

PlaybackCopyWarnings ReviewPlaybackCopy(const DiscInfo& disc, bool generateSubchannel) {
    std::string unresolved, emphasis;
    auto add = [](std::string& list, int number) {
        if (!list.empty()) list += ", ";
        list += std::to_string(number);
    };
    for (const auto& track : disc.tracks) {
        if (!track.isAudio || (disc.selectedSession && track.session != disc.selectedSession)) continue;
        if (track.pregapUnresolved) add(unresolved, track.trackNumber);
        if (!generateSubchannel && track.hasPreemphasis) add(emphasis, track.trackNumber);
    }
    PlaybackCopyWarnings warnings;
    if (!unresolved.empty())
        warnings.unresolved = "Unknown or conflicting pre-gaps on tracks " + unresolved +
            ". Option 4 would turn these into zero-length gaps.\n\n"
            "Choose another extraction option or cancel and rescan the disc.";
    if (!emphasis.empty())
        warnings.preEmphasis = "Pre-emphasis detected on tracks " + emphasis +
            ". OptiScan's SAO writer omits the PRE flags, which can make playback sound too bright. "
            "Raw P-W keeps the flags on a compatible recorder.";
    return warnings;
}

void PrintCopyResults(std::ostream& out, OpticalDrive& copier, const DiscInfo& disc,
    const std::wstring& base, CopyVerificationStatus audio, const CopyQRecovery::Report& q,
    const RecoveryRipResult* recovery, bool prepared) {
    bool hasAudio = false, hasData = false, omittedPregaps = false;
    for (const auto& track : disc.tracks) {
        if (disc.selectedSession > 0 && track.session != disc.selectedSession) continue;
        if (track.isAudio) hasAudio = true;
        else hasData = true;
        if (disc.pregapMode != PregapMode::Include && track.pregapLBA < track.startLBA)
            omittedPregaps = true;
    }

    out << "\nCopy results\n" << AudioResult(hasAudio, audio) << '\n';
    if (prepared && !disc.includeSubchannel) {
        const auto warnings = ReviewPlaybackCopy(disc, false);
        if (!warnings.preEmphasis.empty()) out << "[WARN] " << warnings.preEmphasis << '\n';
    }
    if (!prepared) q.PrintSummary(out);
    if (!q.originalPW.empty()) out<<"Original P-W preserved in the .original.sub file. The CUE uses the working .sub.\n";
    if (!hasAudio)
        out << "[N/A] Burn suitability | The audio CD writer requires audio tracks.\n";
    else if (hasData)
        out << "[WARN] Burn suitability | The audio CD writer cannot preserve data tracks.\n";
    else if (prepared && !disc.badSectors.empty())
        out << "[WARN] Burn suitability | The image includes unreadable audio sectors.\n";
    else if (prepared && !disc.includeSubchannel)
        out << "SAO image | Open the saved CUE in Write Disc. The recorder generates P/Q.\n";
    else if (!disc.includeSubchannel)
        out << "[SKIP] Burn suitability | No P-W captured. A CUE-only burn regenerates subchannels.\n";
    else if (omittedPregaps)
        out << "[WARN] Burn suitability | Pregaps are missing from the main image. Full P-W cannot be preserved.\n";
    else if (disc.missingSubchannelSectors || (recovery && recovery->subchannelFailures))
        out << "[WARN] Burn suitability | " << BurnSource::IncompletePW
            << " Raw P-W as saved keeps any missing data as placeholders.\n";
    else if (!disc.badSectors.empty() || (recovery && recovery->unrecovered))
        out << "[WARN] Burn suitability | Unreadable sectors prevent a complete archival copy. Raw P-W as saved keeps the placeholders.\n";
    else {
        try {
            out << BurnResult(copier, base, prepared) << '\n';
        } catch (const std::bad_alloc&) {
            out << "[SKIP] Burn suitability | Insufficient memory for the source check.\n";
        }
    }
}

namespace DiscCopy {
uint64_t SpaceRequired(const DiscInfo& disc, bool generateSub, const SecureRipConfig& config) {
    // Separate pregaps move to their own files but still consume image space.
    // Allow for both CSV logs, Q repair history, validation and manifest LBAs.
    uint64_t required = 1024 * 1024;
    const bool sub = disc.includeSubchannel || generateSub;
    const uint64_t secureRows = config.mode > SecureRipMode::Disabled
        ? static_cast<uint64_t>(config.maxPasses) + 1 : 0; // sweeps plus rescue
    const uint64_t perSector = (sub ? RAW_SECTOR_SIZE : AUDIO_SECTOR_SIZE)
        + 96 + (disc.includeSubchannel ? 192 + SUBCHANNEL_SIZE : 0) + 96 * secureRows;
    for (const auto& t : disc.tracks) {
        if (disc.selectedSession && disc.selectedSession != t.session) continue;
        const DWORD start = disc.pregapMode == PregapMode::Skip ? t.startLBA : t.pregapLBA;
        if (start <= t.endLBA) required += (uint64_t{t.endLBA} - start + 1) * perSector;
        if (disc.pregapMode == PregapMode::Separate && t.pregapLBA < t.startLBA)
            required += sub ? 8192 : 4096; // extra file allocation rounding
    }
    return required;
}

bool MissingAudio(const DiscInfo& disc) {
    size_t index = 0;
    bool expected = false;
    for (const auto& t : disc.tracks) {
        if (disc.selectedSession && disc.selectedSession != t.session) continue;
        const DWORD start = disc.pregapMode == PregapMode::Skip ? t.startLBA : t.pregapLBA;
        if (start > t.endLBA) continue;
        expected |= t.isAudio;
        for (uint64_t at = start; at <= t.endLBA && index < disc.rawSectors.size(); ++at, ++index) {
            if (!t.isAudio) continue;
            const auto& bytes = disc.rawSectors[index];
            if (bytes.size() >= AUDIO_SECTOR_SIZE && std::any_of(bytes.begin(),
                bytes.begin() + AUDIO_SECTOR_SIZE, [](BYTE b) { return b != 0; })) return false;
        }
    }
    return expected;
}

bool MustAbort(const DiscInfo& disc, int errorMode, bool invalidData) {
    return errorMode == 1 && (disc.errorCount || invalidData ||
        (disc.includeSubchannel && disc.missingSubchannelSectors));
}

void CorrectOffset(OpticalDrive& drive, DiscInfo& disc) {
    if (disc.driveOffset) drive.ApplyOffsetCorrection(disc, disc.pregapMode == PregapMode::Skip);
}

bool StageLogs(OpticalDrive& drive, const DiscInfo& disc, const CopyQRecovery::Report& q,
    const SecureRipResult* secure, ArtifactTransaction& publication, const std::wstring& base,
    std::vector<std::wstring>& artifacts) {
    if (publication.Stopped() || disc.readLog.empty()) return false;
    if (!q.originalPW.empty()) {
        if (!disc.includeSubchannel || q.originalPW.size()!=disc.rawSectors.size()) return false;
        const auto original=publication.StageNamed(base+L".original.sub");
        if (original.empty()) return false;
        std::ofstream file(original,std::ios::binary);
        file.write(reinterpret_cast<const char*>(q.originalPW.data()),
            std::streamsize(q.originalPW.size())*SUBCHANNEL_SIZE);
        file.close();
        if (!file || publication.Stopped()) return false;
        // Verify the independently archived bytes before hashing and publishing.
        std::ifstream saved(original,std::ios::binary);
        std::array<BYTE,SUBCHANNEL_SIZE> pw{};
        for (const auto& expected:q.originalPW)
            if (!saved.read(reinterpret_cast<char*>(pw.data()),pw.size()) || pw!=expected) return false;
        if (saved.peek()!=std::char_traits<char>::eof() || saved.bad()) return false;
        artifacts.push_back(original.wstring());
    }
    const auto readPath = publication.StageNamed(base + L".log");
    if (readPath.empty() || !drive.SaveReadLog(disc, readPath.wstring(), &q)) return false;
    artifacts.push_back(readPath.wstring());
    if (secure) {
        const auto securePath = publication.StageNamed(base + L"_secure.log");
        if (securePath.empty() || !drive.SaveSecureRipLog(*secure, securePath.wstring(),
            disc.pregapDiagnostics)) return false;
        artifacts.push_back(securePath.wstring());
    }
    return !publication.Stopped();
}
}
