#define NOMINMAX
#include "OpticalDrive.h"
#include "ConsoleColors.h"
#include "Progress.h"
#include "WriteDiscInternal.h"
#include "BurnVerification.h"
#include "FileUtils.h"
#include "WorkflowChecks.h"
#include "InterruptHandler.h"
#include <iostream>
#include <algorithm>
#include <fstream>
#include <windows.h>

// ============================================================================
// VerifyWriteCompletion - Flush cache and close session
// ============================================================================
bool OpticalDrive::VerifyWriteCompletion(const std::wstring& /*binFile*/) {
    Console::Info("Flushing write cache...\n");
    const bool flushed = WriteDiscInternal::SynchronizeCache(m_drive);
    if (!flushed) Console::Warning("Cache flush failed; checking final session state.\n");
    if (!WriteDiscInternal::WaitForDriveReady(m_drive, 60)) {
        Console::Error("Drive did not become ready for session finalization.\n");
        return false;
    }
    BYTE closeCmd[10] = {0x5B, 0, 2};
    BYTE sk = 0, asc = 0, ascq = 0;
    const bool closed = m_drive.SendSCSIWithSense(closeCmd, sizeof(closeCmd),
        nullptr, 0, &sk, &asc, &ascq, false);
    // SAO may have finalized already, and asynchronous close may be busy.
    // Neither case proves success until READ DISC INFORMATION confirms it.
    if (!closed && sk != 0x05 && !(sk == 0x02 && asc == 0x04)) {
        Console::Error("Session close failed.\n");
        return false;
    }
    for (int attempt = 0; attempt < 120; ++attempt) {
        if (g_interrupt.IsInterrupted()) return false;
        if (m_drive.TestUnitReady()) {
            BYTE command[10] = {0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0};
            BYTE data[34]{};
            if (m_drive.SendSCSI(command, sizeof(command), data, sizeof(data)) &&
                WorkflowChecks::DiscSessionComplete(data, sizeof(data))) {
                Console::Success("Disc and last session finalized.\n");
                return true;
            }
        }
        Sleep(1000);
    }
    Console::Error("Could not confirm a complete disc/session.\n");
    return false;
}

// ============================================================================
// VerifyWrittenDisc - Read back and verify written sectors
// ============================================================================
bool OpticalDrive::VerifyWrittenDisc(const std::vector<TrackWriteInfo>& tracks) {
	if (tracks.empty()) {
		Console::Warning("No tracks to verify\n");
		return false;
	}

	Console::Info("Verifying written sectors...\n");

	ProgressIndicator progress(35);
	progress.SetLabel("Verifying");
	progress.Start();

	int verifyCount = 0;
	int successCount = 0;
	DWORD totalChecks = 0;
	for (const auto& track : tracks) {
		totalChecks++; // start sector
		if (track.endLBA > track.startLBA)
			totalChecks++; // end sector
	}

	for (const auto& track : tracks) {
		BYTE audio[AUDIO_SECTOR_SIZE] = { 0 };
		BYTE subchannel[SUBCHANNEL_SIZE] = { 0 };

		if (m_drive.ReadSector(track.startLBA, audio, subchannel)) {
			successCount++;
		}
		verifyCount++;
		progress.Update(verifyCount, totalChecks);

		if (track.endLBA > track.startLBA) {
			if (m_drive.ReadSector(track.endLBA, audio, subchannel)) {
				successCount++;
			}
			verifyCount++;
		}
	}

	progress.Finish(successCount == verifyCount);
	Console::Success("Verification: ");
	std::cout << successCount << "/" << verifyCount << " sectors readable\n";
	return successCount == verifyCount;
}

namespace {
using namespace BurnFidelity;

Match CheckLayout(ScsiDrive& drive, const Image& image, bool rawWritten) {
    // Formatted TOC, binary LBA addresses. Do not repair or rescan this TOC.
    BYTE toc[804]{};
    BYTE cdb[10] = {0x43, 0, 0, 0, 0, 0, 0, BYTE(sizeof(toc) >> 8), BYTE(sizeof(toc)), 0};
    DWORD actual = 0;
    if (!drive.SendSCSIWithSense(cdb, sizeof(cdb), toc, sizeof(toc),
        nullptr, nullptr, nullptr, true, 10, &actual) || actual < 4 ||
        actual < DWORD(toc[0] * 256 + toc[1] + 2)) return Match::Unknown;
    return SameTOC(image, toc, actual, rawWritten) ? Match::Same : Match::Different;
}

class BoundaryReader {
    ScsiDrive& drive;
    const Image& image;
    ReadbackRetries& retries;
    ReadbackRetries::Samples cache;

    auto Query(std::optional<ScopedDriveSpeed>& slow, int speed) {
        return [this, &slow, speed](DWORD first, DWORD count, ScsiDrive::PregapRead mode,
            ScsiDrive::PregapReadStats& stats, bool retry) {
            if (g_interrupt.IsInterrupted()) return std::vector<ScsiDrive::QPosition>{};
            if (retry && !slow) slow.emplace(drive, speed);
            return drive.ReadPregapQBlock(first, count, mode, stats);
        };
    }
public:
    BoundaryReader(ScsiDrive& d, const Image& im, ReadbackRetries& recovery)
        : drive(d), image(im), retries(recovery) {}
    void Log(std::ostream& output) const {
        if (cache.empty()) return;
        output << "\nSampled Q positions (LBA, track, index, relative frames)\n";
        for (const auto& [at, point] : cache) {
            output << at << ' ';
            if (!point) output << "no usable Q";
            else if (point->evidence == QEvidence::Conflict) output << "conflicting Q";
            else if (point->evidence == QEvidence::MetadataMismatch) output << "different metadata";
            else if (point->evidence == QEvidence::MatchingMetadata) output << "matching metadata";
            else if (point->evidence == QEvidence::GeneratedMetadata) output << "drive-generated metadata";
            else {
                if (point->evidence == QEvidence::UnconfirmedPosition) output << "unconfirmed vote ";
                output << point->track << ' ' << point->index << ' ' << point->relative
                    << " control=" << unsigned(point->control);
            }
            output << '\n';
        }
    }
    std::optional<Point> operator()(DWORD at) {
        if (auto found = cache.find(at); found != cache.end()) return found->second;
        std::optional<ScopedDriveSpeed> slow;
        return cache[at] = retries.Position(image, at, Query(slow, 2));
    }
    bool RecheckMissing() {
        std::optional<ScopedDriveSpeed> slow;
        return retries.RecheckMissing(image, cache, Query(slow, 4));
    }
};

struct Findings {
    std::vector<int> changed, unknown;
    void Add(int track, Match match) {
        if (match == Match::Different) changed.push_back(track);
        if (match == Match::Unknown) unknown.push_back(track);
    }
    Match Status() const {
        if (!changed.empty()) return Match::Different;
        return unknown.empty() ? Match::Same : Match::Unknown;
    }
    void Print(const char* difference = " changed ", bool showUnknown = true) const {
        if (Status() == Match::Same) std::cout << " match";
        auto list = [](const char* label, const std::vector<int>& tracks) {
            if (tracks.empty()) return;
            std::cout << label;
            for (size_t i = 0; i < tracks.size(); ++i)
                std::cout << (i ? "," : "") << tracks[i];
        };
        list(difference, changed);
        if (showUnknown) list(" unknown ", unknown);
    }
};
} // namespace

Recording WriteDiscInternal::VerifyBurn(ScsiDrive& drive, const std::wstring& bin,
    const BurnFidelity::Image& image, WriteMethod method) {
    const bool rawWritten = method == WriteMethod::RawPW;
    using namespace BurnFidelity;
    const bool archival = image.mode == BurnMode::Archival;
    const bool compareSource = UsesCapturedQ(image.mode, rawWritten);
    std::ostringstream log;
    const auto filename = std::filesystem::path(bin).u8string();
    log << "Drive " << char(drive.GetDriveLetter()) << ": | "
        << (image.mode == BurnMode::RawAsSaved ? "Raw P-W as saved (unverified)" :
            archival ? "Archival preservation" : "Playback compatibility") << " | "
        << (rawWritten ? "Raw P-W" : method == WriteMethod::ImapiFallback ? "IMAPI fallback" : "SAO")
        << "\nBIN " << reinterpret_cast<const char*>(filename.c_str())
        << "\nExpected lead-out LBA " << image.sectors << " | SUB "
        << (image.ready ? "validated" : image.playbackPlanned ? "playback timing only" :
            image.partial ? "partial" : "CUE reference only")
        << " | Q repairs " << image.repaired << '\n';
    if (!image.reason.empty()) log << "SUB warning: " << image.reason << '\n';
    if (archival && !rawWritten) log << "Captured P-W preservation cannot be confirmed.\n";
    if (archival && method == WriteMethod::SAO)
        log << "Pregap and track start readback use the written CUE. Captured SUB evidence is separate.\n";
    auto finish = [&](Recording result) {
        log << "\nResult: " << Describe(result) << '\n';
        const auto path = SaveBurnLog(GetWorkingDirectory(), log.str());
        if (path.empty()) Console::Warning("Could not save burn verification log.\n");
        else std::wcout << L"Burn log: " << path.native() << std::endl;
        return result;
    };
    ReadbackRetries retries(log, !rawWritten);
    BoundaryReader reader(drive, image, retries);
    if (!drive.IsOpen()) {
        Console::Warning("Disc recorded. Could not reopen the recorder for verification.\n");
        log << "Recorder reopen failed after recording. Readback unavailable.\n";
        return finish(Recording::Inconclusive);
    }
    Match toc = Match::Unknown;
    Match audioStatus = Match::Unknown;
    std::vector<TrackReadback> checks;
    auto incomplete = [&] {
        reader.Log(log);
        log << (g_interrupt.IsInterrupted() ? "Verification cancelled.\n" : "Drive not ready.\n");
        return finish(IncompleteReadback(image, method, toc, checks, audioStatus));
    };
    if (g_interrupt.IsInterrupted() || !WaitForDriveReady(drive, 60)) return incomplete();
    toc = CheckLayout(drive, image, rawWritten);
    auto label = [](Match match) {
        return match == Match::Same ? "match" : match == Match::Different ? "different" : "unknown";
    };
    log << "Recorded TOC " << label(toc) << "\nTrack boundaries in LBAs (pregaps in frames)\n";
    auto checkBoundaries = [&](bool recheck) {
        for (size_t i = 0; i < image.tracks.size(); ++i) {
            if (g_interrupt.IsInterrupted()) return false;
            const auto current = CheckTrackQ(image, i, toc, std::ref(reader), rawWritten);
            if (recheck) {
                const auto previous = checks[i];
                checks[i].Update(current);
                if (checks[i] == previous) continue;
            } else {
                checks.push_back(current);
            }
            const auto& track = image.tracks[i];
            const auto target = image.Expected(track, rawWritten);
            const auto& result = checks[i];
            log << "Track " << track.number << " TOC=" << track.toc << " CUE gap=" << track.toc - track.cueEdge;
            if ((image.ready || image.playbackPlanned || image.partial) && track.knownStart) {
                log << " captured 01=" << track.index01;
                if (track.exactEdge) log << " captured gap=" << track.index01 - track.edge;
                else log << " captured gap=unknown";
            }
            if (track.unconfirmedClock) log << " [Q clocks unconfirmed, using CUE gap]";
            if (target.knownStart) {
                log << " expected 01=" << target.index01;
                if (target.exactEdge) log << " expected gap=" << target.index01 - target.edge
                    << " boundary=" << target.edge;
            }
            log << " | Pregap readback " << label(result.gap);
            if (result.bracketed) log << " (metadata at previous boundary, adjacent clocks agree)";
            log << " | Q start " << label(result.index)
                << " | TOC/Q timing " << label(result.timing);
            if (compareSource) log << " | Source Q timing/metadata " << label(result.captured);
            log << '\n';
        }
        return !g_interrupt.IsInterrupted();
    };
    if (!checkBoundaries(false)) return incomplete();
    BurnAccurateRip ar(log);
    const auto observe = ar.Prepare(image, toc);
    if (g_interrupt.IsInterrupted()) return incomplete();
    std::ifstream source(bin, std::ios::binary);
    ProgressIndicator progress(35);
    progress.SetLabel("Audio readback");
    progress.Start();
    const auto readBlock = [&](DWORD first, DWORD count, BYTE* dest) {
        if (g_interrupt.IsInterrupted()) return false;
        if (drive.ReadSectorsAudioOnly(first, count, dest)) return true;
        for (DWORD i = 0; i < count; ++i) {
            if (g_interrupt.IsInterrupted()) return false;
            if (!drive.ReadSectorAudioOnly(first + i, dest + i * AUDIO_SECTOR_SIZE)) {
                log << "Disc read failed at LBA " << first + i << ".\n";
                return false;
            }
        }
        return true;
    };
    const auto confirm = [&](DWORD first, DWORD count, DWORD different, BYTE* block) {
        if (g_interrupt.IsInterrupted()) return false;
        ScopedDriveSpeed restore(drive);
        unsigned previous = 2;
        return retries.Confirm(image.sectors, first, count, different, block,
            [&](unsigned pass, DWORD at, DWORD length, BYTE* data) {
                if (g_interrupt.IsInterrupted()) return false;
                if (previous != pass) {
                    previous = pass;
                    const int speed = pass ? 2 : 4;
                    drive.SetSpeed(speed);
                    log << "  Requested " << speed << "x read speed.\n";
                    // Read outside the suspect region before each retry.
                    // A drive may cache reads even across a seek.
                    const DWORD distance = pass ? 1500 : 750;
                    if (image.sectors > distance * 2 && !g_interrupt.IsInterrupted()) {
                        const DWORD farLba = first >= distance ? first - distance : first + distance;
                        std::array<BYTE, AUDIO_SECTOR_SIZE> discard{};
                        if (!drive.ReadSectorAudioOnly(farLba, discard.data()))
                            log << "  Reposition read unavailable at LBA " << farLba << ".\n";
                    }
                }
                return readBlock(at, length, data);
            });
    };
    const auto audio = CompareAudio(image.sectors,
        [&](DWORD first, DWORD count, BYTE* dest) {
            if (g_interrupt.IsInterrupted()) return false;
            source.seekg(std::streamoff(first) * AUDIO_SECTOR_SIZE);
            if (source.read(reinterpret_cast<char*>(dest), std::streamsize(count) * AUDIO_SECTOR_SIZE))
                return true;
            log << "BIN read failed at LBA " << first << " (" << count << " sectors).\n";
            return false;
        },
        [&](DWORD first, DWORD count, BYTE* dest) {
            if (g_interrupt.IsInterrupted()) return false;
            if (!readBlock(first, count, dest)) return false;
            if (count == 24 || first + count == image.sectors)
                progress.Update(first + count, image.sectors);
            return true;
        }, observe, confirm);
    audioStatus = audio.match;
    progress.Finish(audio.match == Match::Same, -1,
        audio.match == Match::Unknown ? "Audio readback incomplete" :
        audio.match == Match::Different ? "Audio readback found differences" : "Audio readback complete");
    log << Describe(audio) << '\n';
    if (audio.match == Match::Same) log << "Stereo samples compared: "
        << image.sectors * (AUDIO_SECTOR_SIZE / 4) - std::abs(audio.shift) << '\n';
    if (g_interrupt.IsInterrupted()) return incomplete();
    // The sequential audio pass moves the head away from the first set of
    // Q requests. Only revisit missing samples, with the same disc layout.
    if (toc == Match::Same && retries.CanRecheck()) {
        toc = CheckLayout(drive, image, rawWritten);
        log << "Post-audio Q recheck | TOC " << label(toc) << '\n';
        if (g_interrupt.IsInterrupted()) return incomplete();
        if (toc == Match::Same) {
            log << "Requesting 4x for missing Q frames.\n";
            if (reader.RecheckMissing()) {
                log << "Updated track boundaries after Q recheck\n";
                if (!checkBoundaries(true)) return incomplete();
            }
        }
    }
    if (g_interrupt.IsInterrupted()) return incomplete();
    reader.Log(log);
    Findings gaps, indexes, timing, capturedTiming;
    for (size_t i = 0; i < checks.size(); ++i) {
        const auto number = image.tracks[i].number;
        gaps.Add(number, checks[i].gap);
        indexes.Add(number, checks[i].index);
        timing.Add(number, checks[i].timing);
        if (compareSource) capturedTiming.Add(number, checks[i].captured);
    }
    const auto reference = ar.Finish(audio);
    log << "AccurateRip " << Describe(reference) << '\n';
    std::cout << "Readback | TOC " << label(toc);
    std::cout << " | Pregap readback";
    gaps.Print(" changed ", false);
    const auto unconfirmed = UnconfirmedPregaps(image, checks, rawWritten);
    if (!unconfirmed.empty()) std::cout << " unconfirmed " << unconfirmed;
    std::cout << " | Q starts";
    indexes.Print();
    if (compareSource) {
        std::cout << " | Source Q timing/metadata";
        if (archival && !image.ready) std::cout << " unavailable (no validated SUB)";
        else capturedTiming.Print();
    }
    std::cout << " | TOC/Q timing";
    timing.Print(" mismatch ");
    if (retries.qRecovered) std::cout << " | Q positions recovered " << retries.qRecovered;
    if (image.partial) std::cout << " | Partial SUB evidence";
    else if (!image.ready && !image.playbackPlanned) std::cout << " | CUE reference only";
    std::cout << '\n' << Describe(audio) << " | AccurateRip " << Describe(reference) << '\n';
    if (retries.audioBlocks && audio.match == Match::Same)
        Console::Warning("Audio matched on reread. See the burn log for the initial differences.\n");
    if (compareSource && timing.Status() == Match::Different)
        Console::Warning("TOC and Q timing differ. Track seeking may vary between players.\n");
    const auto local = EvaluateReadback(image, method, toc,
        {gaps.Status(), indexes.Status(), timing.Status(), capturedTiming.Status()}, audio);
    const auto overall = WithDatabase(local, reference);
    if (overall != local) log << "Local readback: " << Describe(local) << '\n';
    if (g_interrupt.IsInterrupted() && overall != Recording::Differences) {
        log << "Verification cancelled after audio readback.\n";
        return finish(Recording::Inconclusive);
    }
    return finish(overall);
}

void ReportRecording(Recording result, int* outcome) {
    if (outcome) *outcome = RecordingOutcome(result);
    const std::string message = std::string(BurnFidelity::Describe(result)) + "\n";
    switch (result) {
    case Recording::Verified:
    case Recording::VerifiedWithOffset:
    case Recording::Simulated: Console::Success(message.c_str()); break;
    case Recording::Failed: Console::Error(message.c_str()); break;
    default: Console::Warning(message.c_str()); break;
    }
}
