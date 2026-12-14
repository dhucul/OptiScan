#define NOMINMAX
#include "OpticalDrive.h"
#include "ConsoleColors.h"
#include "Progress.h"
#include "WriteDiscInternal.h"
#include "WorkflowChecks.h"
#include "InterruptHandler.h"
#include <iostream>
#include <algorithm>
#include <fstream>
#include <map>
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

Match CheckLayout(ScsiDrive& drive, const Image& image) {
    // Formatted TOC, binary LBA addresses. Do not repair or rescan this TOC.
    BYTE toc[804]{};
    BYTE cdb[10] = {0x43, 0, 0, 0, 0, 0, 0, BYTE(sizeof(toc) >> 8), BYTE(sizeof(toc)), 0};
    DWORD actual = 0;
    if (!drive.SendSCSIWithSense(cdb, sizeof(cdb), toc, sizeof(toc),
        nullptr, nullptr, nullptr, true, 10, &actual) || actual < 4 ||
        actual < DWORD(toc[0] * 256 + toc[1] + 2)) return Match::Unknown;
    return SameTOC(image, toc, actual) ? Match::Same : Match::Different;
}

class BoundaryReader {
    ScsiDrive& drive;
    const Image& image;
    std::map<DWORD, std::optional<Point>> cache;
public:
    BoundaryReader(ScsiDrive& d, const Image& im) : drive(d), image(im) {}
    std::optional<Point> operator()(DWORD at) {
        if (auto found = cache.find(at); found != cache.end()) return found->second;
        using Mode = ScsiDrive::PregapRead;
        const DWORD first = at > 4 ? at - 4 : 0;
        const DWORD count = std::min(DWORD(9), image.sectors - first);
        for (auto mode : {Mode::RawPW, Mode::QOnly, Mode::AudioQ}) {
            if (g_interrupt.IsInterrupted()) return {};
            ScsiDrive::PregapReadStats stats;
            stats.trace.requested = at;
            for (const auto& p : drive.ReadPregapQBlock(first, count, mode, stats)) {
                if (p.lba == at && p.crcChecked && p.relativeFrames >= 0)
                    return cache[at] = Point{p.track, p.index, p.relativeFrames};
            }
            const auto& q = stats.trace.bytes;
            if (mode == Mode::RawPW && (image.ready || image.partial) && stats.trace.present &&
                ((q[0] & 15) == 2 || (q[0] & 15) == 3) && Valid(q) &&
                q[9] == BinToBcd(BYTE(at % 75)) && q == Extract(image.sub[at]))
                return cache[at] = Point{0, 0, -1, true};
        }
        return cache[at] = std::nullopt;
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
    void Print() const {
        if (Status() == Match::Same) std::cout << " match";
        auto list = [](const char* label, const std::vector<int>& tracks) {
            if (tracks.empty()) return;
            std::cout << label;
            for (size_t i = 0; i < tracks.size(); ++i)
                std::cout << (i ? "," : "") << tracks[i];
        };
        list(" changed ", changed);
        list(" unknown ", unknown);
    }
};
} // namespace

Recording WriteDiscInternal::VerifyBurn(ScsiDrive& drive, const std::wstring& bin, const BurnFidelity::Image& image) {
    using namespace BurnFidelity;
    if (g_interrupt.IsInterrupted() || !WaitForDriveReady(drive, 60)) return Recording::Inconclusive;
    const Match toc = CheckLayout(drive, image);
    Findings gaps, indexes;
    BoundaryReader reader(drive, image);
    for (const auto& track : image.tracks) {
        if (g_interrupt.IsInterrupted()) return Recording::Inconclusive;
        const auto outcome = Compare(track, std::ref(reader));
        gaps.Add(track.number, outcome.gap);
        indexes.Add(track.number, outcome.index);
    }

    std::ifstream source(bin, std::ios::binary);
    ProgressIndicator progress(35);
    progress.SetLabel("Audio readback");
    progress.Start();
    const auto audio = CompareAudio(image.sectors,
        [&](DWORD first, DWORD count, BYTE* dest) {
            if (!source || g_interrupt.IsInterrupted()) return false;
            source.seekg(std::streamoff(first) * AUDIO_SECTOR_SIZE);
            return bool(source.read(reinterpret_cast<char*>(dest), std::streamsize(count) * AUDIO_SECTOR_SIZE));
        },
        [&](DWORD first, DWORD count, BYTE* dest) {
            if (g_interrupt.IsInterrupted()) return false;
            if (!drive.ReadSectorsAudioOnly(first, count, dest)) {
                for (DWORD i = 0; i < count; ++i)
                    if (g_interrupt.IsInterrupted() ||
                        !drive.ReadSectorAudioOnly(first + i, dest + i * AUDIO_SECTOR_SIZE)) return false;
            }
            if (count == 24 || first + count == image.sectors)
                progress.Update(first + count, image.sectors);
            return true;
        });
    progress.Finish(audio.match == Match::Same);
    if (g_interrupt.IsInterrupted()) return Recording::Inconclusive;
    auto label = [](Match match) {
        return match == Match::Same ? "match" : match == Match::Different ? "different" : "unknown";
    };
    std::cout << "Readback | TOC " << label(toc) << " | Pregaps";
    gaps.Print();
    std::cout << " | Q starts";
    indexes.Print();
    std::cout << " | Audio " << label(audio.match);
    if (audio.firstDifference != MAXDWORD) std::cout << " at source LBA " << audio.firstDifference;
    if (audio.shift) std::cout << " (overlap only, offset " << audio.shift << " samples)";
    if (image.partial) std::cout << " | Partial SUB evidence";
    else if (!image.ready) std::cout << " | CUE reference only";
    std::cout << '\n';
    return Verdict(toc, gaps.Status(), indexes.Status(), audio, image.reason.empty());
}

void ReportRecording(Recording result, int* outcome) {
    if (outcome) *outcome = RecordingOutcome(result);
    switch (result) {
    case Recording::Verified: Console::Success("Disc recorded and verified.\n"); break;
    case Recording::Differences: Console::Warning("Disc recorded with readback differences.\n"); break;
    case Recording::Inconclusive: Console::Warning("Disc recorded. Verification inconclusive.\n"); break;
    case Recording::Simulated: Console::Success("Simulation completed. No data burned.\n"); break;
    case Recording::Failed: Console::Error("Disc recording failed.\n"); break;
    }
}
