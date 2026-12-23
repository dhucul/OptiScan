// ============================================================================
// WriteFromCueWorkflow.cpp - Write an audio CD from a CUE sheet plus the WAV or
// FLAC files it references.
//
// Workflow:
//   1. Pick a CUE sheet. Parse it, resolving every FILE against the sheet's
//      own directory.
//   2. Probe each referenced file (decoding FLAC to a temp WAV first) so its
//      true length in sectors is known.
//   3. Resolve the sheet into an absolute BIN layout - a segment list of file
//      ranges and generated silence - and show the user the resulting track
//      table before anything touches a disc.
//   4. Materialize the validated inputs before switching media.
//   5. Apply any selected offset, review the image, then prepare the target.
//
// Nothing here reads a source disc. The ordering above is deliberate: every
// way this can fail on bad input happens before the drive is asked to blank
// anything, so a malformed CUE can never cost the user a CD-RW.
// ============================================================================
#define NOMINMAX
#include "WriteFromCueWorkflow.h"
#include "AudioFileSource.h"
#include "ArtifactTransaction.h"
#include "ConsoleColors.h"
#include "CdRwErase.h"
#include "Constants.h"
#include "CueSheetImport.h"
#include "Drive.h"
#include "DriveSelection.h"
#include "FileUtils.h"
#include "GuiInput.h"
#include "InterruptHandler.h"
#include "MenuHelpers.h"
#include "Progress.h"
#include "PlaybackSubchannel.h"
#include "WriteDiscInternal.h"
#include "WorkflowChecks.h"
#include "WriteFeatureGuard.h"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>
#include <windows.h>

namespace {

bool Cancelled() {
	return g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey();
}

std::wstring FileNameOf(const std::wstring& path) {
	const size_t slash = path.find_last_of(L"\\/");
	return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::string MsfText(uint64_t frames) {
	std::ostringstream out;
	out << std::setfill('0') << std::setw(2) << (frames / 4500) << ':'
		<< std::setw(2) << ((frames / 75) % 60) << ':'
		<< std::setw(2) << (frames % 75);
	return out.str();
}

// ============================================================================
// WriteSegmentsToBin - materialize the resolved layout as a flat 2352-byte
// image. WriteSourcesToBin in the write-tracks workflow can't serve here: it
// assumes one file per track laid out as pregap-then-body, whereas a single-
// FILE CUE is one file spanning every track and an appended-gap CUE has a
// track straddling two files.
// ============================================================================
bool WriteSegmentsToBin(const std::wstring& binPath,
	const std::vector<BinSegment>& segments,
	const std::vector<WavPayload>& files, std::vector<std::ifstream>& inputs,
	uint64_t totalSectors) {

	std::ofstream bin(binPath, std::ios::binary | std::ios::trunc);
	if (!bin) {
		Console::Error("Cannot create the temporary image file.\n");
		return false;
	}

	constexpr uint32_t kBatchSectors = 64;
	std::vector<char> buffer(static_cast<size_t>(kBatchSectors) * AUDIO_SECTOR_SIZE, 0);
	const std::vector<char> silence(buffer.size(), 0);

	ProgressIndicator progress;
	progress.SetLabel("Building image");
	progress.Start();

	uint64_t written = 0;
	auto report = [&]() {
		// The indicator takes ints; a full disc is ~360k sectors, so this is
		// well inside range and the cast can't wrap.
		progress.Update(static_cast<int>(written), static_cast<int>(totalSectors));
	};

	for (const auto& segment : segments) {
		if (Cancelled()) { progress.Finish(false); return false; }

		if (segment.kind == BinSegment::Kind::Silence) {
			uint32_t remaining = segment.sectorCount;
			while (remaining > 0) {
				const uint32_t batch = (std::min)(remaining, kBatchSectors);
				bin.write(silence.data(),
					static_cast<std::streamsize>(batch) * AUDIO_SECTOR_SIZE);
				if (!bin) { progress.Finish(false); return false; }
				remaining -= batch;
				written += batch;
				report();
				if (Cancelled()) { progress.Finish(false); return false; }
			}
			continue;
		}

		const size_t fileIndex = segment.fileIndex;
		if (fileIndex >= files.size() || fileIndex >= inputs.size()) { progress.Finish(false); return false; }
		const WavPayload& payload = files[fileIndex];

		// Use the exact stream whose RIFF header was checked. No path
		// lookup or window for a header rewrite after the layout preview.
		auto& in = inputs[fileIndex];
		in.clear();
		in.seekg(static_cast<std::streamoff>(payload.dataOffset) +
			static_cast<std::streamoff>(segment.startSector) * AUDIO_SECTOR_SIZE);
		if (!in) { progress.Finish(false); return false; }

		// Bytes of real payload still available from this segment's start. Only
		// the file's genuine tail may fall short of a whole sector.
		const uint64_t segmentStartByte =
			static_cast<uint64_t>(segment.startSector) * AUDIO_SECTOR_SIZE;
		uint64_t available = payload.dataBytes > segmentStartByte
			? payload.dataBytes - segmentStartByte : 0;
		const bool reachesFileTail =
			(segment.startSector + segment.sectorCount) >= payload.sectorCount;

		uint32_t remaining = segment.sectorCount;
		while (remaining > 0) {
			const uint32_t batch = (std::min)(remaining, kBatchSectors);
			const uint64_t want = static_cast<uint64_t>(batch) * AUDIO_SECTOR_SIZE;
			const uint64_t request = (std::min)(want, available);

			std::fill(buffer.begin(), buffer.begin() + static_cast<size_t>(want), char{});
			if (request > 0) {
				in.read(buffer.data(), static_cast<std::streamsize>(request));
				if (static_cast<uint64_t>(in.gcount()) != request) {
					progress.Finish(false);
					Console::Error("An audio file ended earlier than its header promised.\n");
					std::wcout << L"  " << payload.originalPath << L"\n";
					return false;
				}
				available -= request;
			}
			if (request < want && !reachesFileTail) {
				// Padding here would silently insert silence in the middle of
				// the image and shift every following track, so refuse instead.
				progress.Finish(false);
				Console::Error("An audio file is shorter than the CUE's layout requires.\n");
				std::wcout << L"  " << payload.originalPath << L"\n";
				return false;
			}

			bin.write(buffer.data(), static_cast<std::streamsize>(want));
			if (!bin) { progress.Finish(false); return false; }
			remaining -= batch;
			written += batch;
			report();
			if (Cancelled()) { progress.Finish(false); return false; }
		}
	}

	bin.close();
	const bool ok = bin.good() && written == totalSectors;
	progress.Finish(ok, static_cast<int>(totalSectors));
	if (!ok) Console::Error("The temporary image was not written completely.\n");
	return ok;
}

// Print the resolved layout so the user can sanity-check it against the album
// they think they picked, before a blank is committed to anything.
void PrintTrackTable(const std::vector<TrackPlacement>& placements,
	uint64_t totalSectors) {
	Console::Info("\nResolved disc layout:\n");
	for (size_t i = 0; i < placements.size(); i++) {
		const auto& p = placements[i];
		const uint64_t end = (i + 1 < placements.size())
			? placements[i + 1].FirstSector()
			: totalSectors;
		std::cout << "  Track " << std::setw(2) << p.trackNumber
			<< "  start " << MsfText(p.binIndex01)
			<< "  length " << MsfText(end > p.binIndex01 ? end - p.binIndex01 : 0);
		if (p.hasIndex00) {
			std::cout << "  gap " << std::setw(3)
				<< (p.binIndex01 - p.binIndex00) << "f";
		}
		else {
			std::cout << "          ";
		}
		if (p.preEmphasis) std::cout << "  PRE";
		if (!p.isrc.empty()) std::cout << "  ISRC " << p.isrc;
		if (!p.title.empty()) std::cout << "  \"" << p.title << "\"";
		std::cout << "\n";
	}
	Console::Info("  Total: ");
	std::cout << placements.size() << " tracks, " << MsfText(totalSectors)
		<< " (" << totalSectors << " sectors)\n";
}

// Generate only playback P/Q. The ordinary BIN/CUE path remains sufficient
// for discs with no identifiers and no pre-emphasis.
bool WriteCueSubchannel(const std::wstring& path, const std::vector<TrackPlacement>& placements,
    const std::string& catalog, DWORD sectors) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    for (size_t i = 0; i < placements.size(); ++i) {
        const auto& p = placements[i];
        TrackInfo track;
        track.trackNumber = p.trackNumber;
        track.startLBA = p.binIndex01;
        track.endLBA = (i + 1 == placements.size() ? sectors : placements[i + 1].FirstSector()) - 1;
        track.hasPreemphasis = p.preEmphasis;
        track.isrc = p.isrc;
        for (DWORD at = p.FirstSector(); at <= track.endLBA; ++at) {
            if (at % 1024 == 0 && Cancelled()) return false;
            BYTE raw[SUBCHANNEL_SIZE];
            BuildPlaybackSubchannel(raw, track, at, catalog);
            if (!out.write(reinterpret_cast<const char*>(raw), sizeof(raw))) return false;
        }
    }
    out.close();
    return out.good();
}

// Check the actual playback plan, including metadata that may have no
// eligible packet positions on an unusually short track.
bool MatchesCue(const BurnFidelity::Image& plan, const std::vector<TrackPlacement>& placements,
    const std::string& catalog) {
    if (!plan.CanWriteRaw() || plan.repaired || plan.tracks.size() != placements.size() ||
        plan.sub.size() != plan.sectors) return false;
    bool haveCatalog = catalog.empty();
    for (size_t i = 0; i < placements.size(); ++i) {
        const auto& p = placements[i];
        const auto t = plan.Expected(plan.tracks[i]);
        if (t.index01 != p.binIndex01 || t.edge != p.FirstSector() ||
            bool(t.control & 1) != p.preEmphasis) return false;
        bool haveIsrc = p.isrc.empty();
        const DWORD end = i + 1 == placements.size() ? plan.sectors : plan.tracks[i + 1].cueEdge;
        for (DWORD at = t.index01; at < end && (!haveCatalog || !haveIsrc); ++at) {
            const auto q = BurnFidelity::Extract(plan.sub[at]);
            if ((q[0] & 15) == 2 && PregapCrc::DecodeQMetadata(q) == catalog) haveCatalog = true;
            if ((q[0] & 15) == 3 && PregapCrc::DecodeQMetadata(q) == p.isrc) haveIsrc = true;
        }
        if (!haveIsrc) return false;
    }
    return haveCatalog;
}

}  // namespace

// ============================================================================
// RunWriteFromCueWorkflow
// ============================================================================
void RunWriteFromCueWorkflow(OpticalDrive& copier, const std::wstring& workDir,
	wchar_t& audioDrive, int* outStatus) {

	if (outStatus) *outStatus = 1;
    ArtifactTransaction scratch(std::filesystem::path(workDir) / L"burn");
    const auto binPath = scratch.ScratchFile(L"image.bin").wstring();
    const auto cueOutPath = scratch.ScratchFile(L"image.cue").wstring();
    if (binPath.empty() || cueOutPath.empty()) {
        Console::Error("Cannot create a private folder for burn preparation.\n");
        return;
    }


	Console::BoxHeading("Write Disc from CUE Sheet");
	Console::Info("Burns an audio CD from a CUE sheet and the WAV/FLAC files it\n"
		"references. No source disc is needed -- the track layout, gaps and\n"
		"CD-Text all come from the CUE.\n\n");

	// ── 1. Pick and parse the CUE ───────────────────────────────────────
	// A file picker rather than a folder picker: a rip folder routinely holds
	// several CUE sheets (one per format, or one per gap mode) beside a dozen
	// WAVs, so "the first .cue we find" would be a coin flip.
	const std::wstring cuePath = GuiInput::PromptForFile(
		L"Choose a CUE sheet", L"CUE sheets", L"*.cue", workDir);
	if (cuePath.empty()) {
		Console::Info("Cancelled (no CUE sheet selected).\n");
		return;
	}
	std::wcout << L"CUE: " << cuePath << L"\n";

	CueImportSheet sheet;
	std::string err;
	if (!ParseCueSheetForImport(cuePath, sheet, err)) {
		Console::Error("Could not read the CUE sheet.\n");
		Console::Info("  ");
		std::cout << err << "\n";
		return;
	}

	if (sheet.encoding == CueSourceEncoding::AnsiFallback) {
		Console::Warning("The CUE sheet is not UTF-8; it was decoded as the system "
			"ANSI code page. Check any accented CD-Text below.\n");
	}
	Console::Success("Parsed CUE sheet: ");
	std::cout << sheet.tracks.size() << " tracks across " << sheet.files.size()
		<< (sheet.files.size() == 1 ? " file" : " files")
		<< " (" << CueEncodingName(sheet.encoding) << ")\n";
	Console::Info("  Layout: ");
	std::cout << (sheet.singleFileLayout ? "single image split by INDEX offsets"
	                                     : "one audio file per track")
		<< "; " << CueGapModeName(ClassifyGapMode(sheet)) << "\n";
	if (!sheet.performer.empty() || !sheet.title.empty()) {
		Console::Info("  CD-Text: ");
		if (!sheet.performer.empty()) std::cout << sheet.performer;
		if (!sheet.performer.empty() && !sheet.title.empty()) std::cout << " - ";
		if (!sheet.title.empty()) std::cout << sheet.title;
		std::cout << "\n";
	}

	// ── 2. Probe every referenced file ──────────────────────────────────
	bool needsFlac = false;
	for (const auto& f : sheet.files)
		if (f.typeKeyword != L"BINARY" && EndsWithLower(f.path, L".flac")) needsFlac = true;
	if (needsFlac && !FlacDecoderAvailable()) {
		Console::Error("This CUE references FLAC files but flac.exe was not found.\n");
		Console::Info("Install FLAC (and put flac.exe on PATH), or supply WAV files.\n");
		return;
	}

	if (needsFlac) {
		// Decoded WAVs plus the image can be ~1.5 GB for a full single-FILE
		// FLAC rip, and running out mid-build wastes the whole decode.
		ULARGE_INTEGER freeBytes{};
		if (GetDiskFreeSpaceExW(workDir.c_str(), &freeBytes, nullptr, nullptr)) {
			constexpr ULONGLONG kNeeded = 1500ull * 1024 * 1024;
			if (freeBytes.QuadPart < kNeeded) {
				Console::Warning("The output folder has under 1.5 GB free. "
					"Decoding FLAC and building the image may run out of space.\n");
				if (!GuiInput::PromptYesNo("Low disk space",
					"The output folder may not have room for the decoded audio "
					"and the disc image.\n\nContinue anyway?")) {
					Console::Info("Write cancelled.\n");
					return;
				}
			}
		}
	}

	Console::Info("\nReading the audio files the CUE names...\n");
	std::vector<WavPayload> payloads(sheet.files.size());
	std::vector<std::ifstream> inputs(sheet.files.size());
	std::vector<uint32_t> sectorCounts(sheet.files.size(), 0);
	for (size_t i = 0; i < sheet.files.size(); i++) {
		if (Cancelled()) { Console::Warning("Cancelled.\n"); return; }

        const auto tempWav = scratch.ScratchFile(
            L"input-" + std::to_wstring(i) + L".wav").wstring();

		std::string fileErr;
        // A separate trailing BINARY data file contributes no PCM, but
        // its indices still need validation against the real sector count.
        if (sheet.files[i].typeKeyword == L"BINARY") {
            for (const auto& t : sheet.tracks) {
                if (t.isAudio && (t.index01File == i || t.index00File == i)) {
                    Console::Error("Use the BIN image workflow for binary audio.\n");
                    return;
                }
            }
            std::error_code ec;
            const auto bytes = std::filesystem::file_size(sheet.files[i].path, ec);
            if (ec || !bytes || bytes % AUDIO_SECTOR_SIZE || bytes / AUDIO_SECTOR_SIZE > UINT32_MAX) {
                Console::Error("Invalid trailing 2352-byte data image.\n");
                return;
            }
            sectorCounts[i] = static_cast<uint32_t>(bytes / AUDIO_SECTOR_SIZE);
            continue;
        }
		if (!PrepareAudioFile(sheet.files[i].path, tempWav, payloads[i], fileErr, scratch, &inputs[i])) {
			Console::Error("Cannot use an audio file the CUE names:\n");
			std::wcout << L"  " << sheet.files[i].path << L"\n";
			Console::Info("  ");
			std::cout << fileErr << "\n";
			return;
		}
		sectorCounts[i] = payloads[i].sectorCount;

		std::cout << "  " << std::setw(2) << (i + 1) << ". ";
		std::wcout << FileNameOf(sheet.files[i].path);
		std::cout << "  (" << MsfText(payloads[i].sectorCount) << ")\n";
	}

	// ── 3. Resolve the absolute layout ──────────────────────────────────
	std::vector<BinSegment> segments;
	std::vector<TrackPlacement> placements;
	uint64_t totalSectors = 0;
	if (!BuildBinLayout(sheet, sectorCounts, segments, placements, totalSectors, err)) {
		Console::Error("The CUE sheet and the audio files do not agree.\n");
		Console::Info("  ");
		std::cout << err << "\n";
		return;
	}
	// A file whose payload is not a whole number of sectors gets its tail
	// zero-padded. That only matters when something follows it in the image:
	// at the very end it is inaudible, but in the middle it shifts every later
	// track by up to a sector. Driven by the resolved segments rather than the
	// file list, so a file the layout trimmed away or never reached cannot draw
	// a warning about a shift it does not cause.
	for (size_t s = 0; s + 1 < segments.size(); s++) {
		if (segments[s].kind != BinSegment::Kind::FileRange) continue;
		const WavPayload& padded = payloads[segments[s].fileIndex];
		if ((padded.dataBytes % AUDIO_SECTOR_SIZE) == 0) continue;
		// Only the segment running to the file's own tail carries the padding;
		// a split range that stops earlier is exact.
		if (segments[s].startSector + segments[s].sectorCount != padded.sectorCount)
			continue;
		Console::Warning("\"");
		std::wcout << FileNameOf(padded.originalPath);
		std::cout << "\" does not end on a sector boundary; its tail is padded "
			"and every later track shifts by up to one sector\n";
	}

	PrintTrackTable(placements, totalSectors);

	if (!GuiInput::PromptYesNo("Write this disc?",
		"The layout above was resolved from the CUE sheet.\n\n"
		"Continue to burner selection?")) {
		Console::Info("Write cancelled.\n");
		return;
	}

	// 4. Capture the reviewed audio while every input is still held open.
	if (!WriteSegmentsToBin(binPath, segments, payloads, inputs, totalSectors)) {
		if (Cancelled()) Console::Warning("Cancelled.\n");
		return;
	}
	inputs.clear();
	CleanupTempWavs(payloads);

	if (!PrepareFileWriter(copier, audioDrive) || g_interrupt.IsInterrupted()) return;

	DriveCapabilities caps;
	if (copier.DetectDriveCapabilities(caps)) {
		if (!(caps.writesCDR || caps.writesCDRW)) {
			Console::Error("Drive does not support CD-R/CD-RW writing\n");
			return;
		}
	}

	// ── 5. Write-offset compensation ────────────────────────────────────
	// Available here because it needs no disc read - the burner's offset comes
	// from the AccurateRip database, not from anything in the tray.
	int burnerReadOffset = 0;
	std::string offsetSource;
	const bool offsetKnown =
		LookupDriveReadOffset(audioDrive, burnerReadOffset, offsetSource);
	if (offsetKnown && !offsetSource.empty()) {
		Console::Info("Burner read offset from ");
		std::cout << offsetSource << ": " << burnerReadOffset << " samples\n";
	}
	const int writeOffset = SelectWriteOffset(burnerReadOffset, offsetKnown);
	if (writeOffset == WRITE_OFFSET_BACK) {
		Console::Info("Write cancelled.\n");
		return;
	}

	if (writeOffset != 0 &&
		!ApplyFileSampleOffset(binPath, writeOffset,
			totalSectors * AUDIO_SECTOR_SIZE)) {
		Console::Error("Failed to apply the write-offset compensation.\n");
		return;
	}

	// Collect the write settings and validate every generated artifact before
	// allowing any erase. Keep a single simulation decision through handoff.
	bool plxTestWrite = false, plxVariRecOn = false;
	int plxVariRecOff = 0;
	if (copier.SelectPlextorWriteOptions(plxTestWrite, plxVariRecOn, plxVariRecOff) == -1 ||
		Cancelled()) return;
	const bool simulate = plxTestWrite || WorkflowChecks::SimulationRequested();
	const bool identifiers = !sheet.catalog.empty() || std::any_of(placements.begin(), placements.end(),
		[](const auto& p) { return !p.isrc.empty(); });
	bool preservePre = std::any_of(placements.begin(), placements.end(),
		[](const auto& p) { return p.preEmphasis; });
	if (simulate && (preservePre || identifiers)) {
		Console::Warning("SAO simulation omits PRE, catalog and ISRC subchannels.\n");
	} else if (preservePre) {
		const int choice = GuiInput::PromptYesNoCancel("Preserve pre-emphasis",
			"The CUE declares FLAGS PRE. Without PRE, unprocessed audio may sound too bright.\n\n"
			"Yes = preserve PRE with Raw P-W on a compatible burner.\n"
			"No = omit PRE if the files have been de-emphasized.\nCancel = stop.");
		if (choice < 0 || Cancelled()) return;
		preservePre = choice == 1;
		if (!preservePre) {
			for (auto& p : placements) p.preEmphasis = false;
		}
	}

	std::wstring subPath;
	if (!simulate && (preservePre || identifiers)) {
		Console::Info("Preparing Raw P-W to preserve the CUE playback information.\n");
		subPath = scratch.ScratchFile(L"image.sub").wstring();
		if (!WriteCueSubchannel(subPath, placements, sheet.catalog, static_cast<DWORD>(totalSectors))) {
			Console::Error("Could not prepare the playback subchannels.\n");
			return;
		}
	}
	if (!WriteImportedCue(cueOutPath, FileNameOf(binPath), sheet, placements, FileNameOf(subPath))) {
		Console::Error("Failed to write the temporary CUE sheet.\n");
		return;
	}
	std::vector<OpticalDrive::TrackWriteInfo> tracks;
	DWORD sectors = 0;
	std::string title, artist, catalog;
	if (!copier.LoadWriteSource(binPath, cueOutPath, subPath, tracks, sectors, title, artist, catalog) ||
		sectors != totalSectors || tracks.size() != placements.size()) return;
	WriteDiscInternal::SourceReview review;
	if (!simulate) {
		const auto plan = review.Check(binPath, cueOutPath, subPath, BurnMode::Playback, sectors, tracks, catalog);
		if (!plan) return;
		if (!subPath.empty() && !MatchesCue(*plan, placements, sheet.catalog)) {
			Console::Error("Cannot preserve the requested CUE positions, PRE or identifiers. Write cancelled.\n");
			return;
		}
	}

	const int speed = copier.SelectWriteSpeed();
	bool useCal = false;
	if (!simulate) {
		bool ok = false;
		useCal = GetMenuChoice("Use power calibration?",
			"Optical Power Calibration tunes laser power to the loaded disc.\n\n"
			"1. Yes (recommended)\n2. No", 1, 2, 1, &ok) == 1;
		if (!ok) return;
	}

	bool full = false, rewritable = false, blank = false;
	if (Cancelled()) return;
	if (!copier.CheckRewritableDisk(full, rewritable, true, &blank)) {
		Console::Error("Cannot confirm writable CD status.\n");
		return;
	}
	bool wasBlanked = false;
	if (!blank) {
		if (simulate) {
			Console::Error("Simulation requires a blank disc. No erase will be attempted.\n");
			return;
		}
		if (!rewritable) {
			Console::Error("A recorded CD-R cannot be reused. Insert a blank disc.\n");
			return;
		}
		Console::Info(full ? "Complete CD-RW. Writing requires erasure.\n" :
			"Appendable CD-RW. This writer requires a blank disc and cannot append.\n");
		if (!ContinueAfterErase(CdRwErase::PrepareForWrite(copier.GetDriveRef(), sectors), outStatus))
			return;
		wasBlanked = true;
	}
	if (Cancelled()) return;

	bool restoreTest = false, restoreVariRec = false;
	WriteFeatureGuard featureGuard{copier.GetDriveRef(), restoreTest, restoreVariRec};
	if (plxTestWrite) {
        restoreTest = true;
		if (copier.GetDriveRef().SetPlextorTestWrite(true)) {
			Console::Warning("TEST WRITE MODE - laser will stay at read power; "
				"nothing will be burned.\n");
		}
		else {
			Console::Error("Test Write is unavailable. Write cancelled.\n");
            return;
		}
	}
	if (plxVariRecOn) {
        restoreVariRec = true;
		if (copier.GetDriveRef().SetVariRecCD(true, plxVariRecOff)) {
			Console::Info("VariRec applied (offset ");
			std::cout << plxVariRecOff << ")\n";
		}
		else {
			Console::Warning("VariRec: drive rejected the request - using factory "
				"strategy.\n");
			plxVariRecOn = false;
		}
	}

	// The shared writer rechecks the medium. A swap must never open another erase path.
	ReportRecording(copier.WriteDisc(binPath, cueOutPath, subPath, speed, useCal, wasBlanked,
		BurnMode::Playback, simulate, &review, WriteDiscInternal::ErasePolicy::RequireBlank), outStatus);
}
