#define NOMINMAX
#include "OpticalDrive.h"
#include "ConsoleColors.h"
#include "GuiInput.h"
#include "Progress.h"
#include "InterruptHandler.h"
#include "WriteDiscInternal.h"
#include "WorkflowChecks.h"
#include "BurnSource.h"
#include "PioneerVendor.h"
#include <algorithm>
#include <iostream>
#include <vector>
#include <windows.h>

// ============================================================================
// WriteDisc - Write disc from .bin/.cue/.sub files
// ============================================================================
namespace {
std::string SaoLoss(const std::vector<OpticalDrive::TrackWriteInfo>& tracks, const std::string& catalog) {
    std::string loss;
    if (!catalog.empty() || std::any_of(tracks.begin(), tracks.end(),
        [](const auto& t) { return !t.isrcCode.empty(); }))
        loss += "SAO omits catalog and ISRC metadata.\n";
    if (std::any_of(tracks.begin(), tracks.end(), [](const auto& t) { return t.preEmphasis; }))
        loss += "SAO drops pre-emphasis (PRE) flags. Playback may sound too bright.\n";
    return loss;
}

bool ConfirmSAO(const std::string& message) {
    Console::Warning("Raw P-W unavailable. ");
    std::cout << message << '\n';
    if (!g_interrupt.IsInterrupted() &&
        GuiInput::PromptYesNo("Confirm SAO fallback", message.c_str(), true) &&
        !g_interrupt.IsInterrupted()) return true;
    g_interrupt.SetInterrupted(true);
    Console::Info("Write cancelled before recording.\n");
    return false;
}
}

bool WriteDiscInternal::SourceReview::Pin(const std::wstring& binFile, const std::wstring& cueFile) {
    if (source.Pin(binFile, cueFile)) return true;
    Console::Error("Cannot lock the matching CUE and BIN for recording.\n");
    return false;
}

std::shared_ptr<BurnFidelity::Image> WriteDiscInternal::SourceReview::Check(
    const std::wstring& binFile, const std::wstring& cueFile, const std::wstring& subFile,
    BurnMode mode, DWORD sectors, const std::vector<OpticalDrive::TrackWriteInfo>& tracks,
    const std::string& catalog) {
    if (g_interrupt.IsInterrupted()) return {};
    if (checked) {
        // The writer reparses the CUE and BIN before using the reviewed plan.
        if (bin == binFile && cue == cueFile && sub == subFile && checked->mode == mode &&
            checked->sectors == sectors && std::equal(tracks.begin(), tracks.end(),
                checked->tracks.begin(), checked->tracks.end(), [&](const auto& t, const auto& ref) {
                    return t.trackNumber == ref.number && t.startLBA == ref.toc && CueEdge(t) == ref.cueEdge;
                })) return checked;
        Console::Error("Image layout changed after validation. Select the image again.\n");
        return {};
    }
    if (!Pin(binFile, cueFile)) return {};
    auto image = std::make_shared<BurnFidelity::Image>(InspectSource(source, binFile,
        cueFile, subFile, mode, sectors, tracks, [] { return g_interrupt.IsInterrupted(); },menu3));
    if (g_interrupt.IsInterrupted()) return {};
    if (!image->subchannelReview.empty()) std::cout<<image->subchannelReview;
    if (mode == BurnMode::Archival && source.HasGeneratedPW()) {
        Console::Error(image->reason.c_str());
        std::cout << '\n';
        return {};
    }
    if (mode == BurnMode::RawAsSaved) {
        bool prompted = false;
        if (!image->ConfirmAsSaved([&](const std::string& message) {
            prompted = true;
            return GuiInput::PromptYesNo("Confirm raw P-W as saved", message.c_str(), true);
        })) {
            if (!prompted) {
                Console::Error("Cannot write raw P-W as saved. ");
                std::cout << (image->reason.empty() ? "No associated SUB." : image->reason) << '\n';
            } else {
                g_interrupt.SetInterrupted(true);
                Console::Info("Write cancelled before recording.\n");
            }
            return {};
        }
    }
    if (g_interrupt.IsInterrupted()) return {};
    if (image->missingAudio && !GuiInput::PromptYesNo("Unrecovered source audio",
        "The preservation manifest reports unreadable audio sectors. The BIN may contain silence "
        "or other replacement samples. Readback can only check this damaged image.\n\n"
        "Write it anyway?", true)) {
        g_interrupt.SetInterrupted(true);
        return {};
    }
    if (g_interrupt.IsInterrupted()) return {};
    const auto loss = SaoLoss(tracks, catalog);
    if (!image->CanWriteRaw() && image->reason.empty() && !loss.empty() &&
        !ConfirmSAO(loss + "\nContinue with SAO?")) return {};
    if (!BurnFidelity::AllowSAO(*image, false,
        [&](const std::string& message) { return ConfirmSAO(loss + message); })) return {};
    bin = binFile;
    cue = cueFile;
    sub = subFile;
    checked = image;
    return image;
}

Recording OpticalDrive::WriteDisc(const std::wstring& binFile,
	const std::wstring& cueFile, const std::wstring& subFile,
	int speed, bool usePowerCalibration, bool discAlreadyBlanked,
	BurnMode mode, bool simulate, WriteDiscInternal::SourceReview* review,
    WriteDiscInternal::ErasePolicy erasePolicy) {

	if (g_interrupt.IsInterrupted()) return Recording::Failed;
	Console::BoxHeading("Write Disc from Files");

    simulate = simulate || WorkflowChecks::SimulationRequested();
    std::vector<TrackWriteInfo> tracks;
    std::string discTitle, discPerformer, discMCN;
    DWORD totalSectors = 0;
    if (!LoadWriteSource(binFile, cueFile, subFile, tracks, totalSectors,
        discTitle, discPerformer, discMCN)) return Recording::Failed;
    if (g_interrupt.IsInterrupted()) return Recording::Failed;
    const bool audioOnly = std::all_of(tracks.begin(), tracks.end(),
        [](const TrackWriteInfo& t) { return t.isAudio; });
    WriteDiscInternal::SourceReview localReview;
    auto image = audioOnly && !simulate
        ? (review ? *review : localReview).Check(binFile, cueFile, subFile, mode, totalSectors, tracks, discMCN)
        : std::make_shared<BurnFidelity::Image>();
    if (!image || g_interrupt.IsInterrupted()) return Recording::Failed;
    if (mode == BurnMode::RawAsSaved && !image->CanWriteRaw()) {
        Console::Error("Raw P-W as saved requires a confirmed audio image and a real write.\n");
        return Recording::Failed;
    }
    const bool captured = image->CanWriteRaw() || !image->reason.empty();
    const bool hasIdentifiers = !discMCN.empty() || std::any_of(tracks.begin(), tracks.end(),
        [](const TrackWriteInfo& t) { return !t.isrcCode.empty(); });
    const auto cueTracks = tracks; // Preserve the original input for the non-exact Windows fallback.
    WriteDiscInternal::ApplyPlaybackPregaps(*image, tracks);
    using WriteDiscInternal::WriteMethod;
    const auto completed = [&](WriteMethod method) {
        return audioOnly ? WriteDiscInternal::VerifyBurn(*this, binFile, *image, method)
                         : Recording::Inconclusive;
    };

    const bool hasSubchannel = false;
    const bool needsDeinterleave = false;

	bool blankedForThisWrite = discAlreadyBlanked;
	Recording preparationFailure = Recording::Failed;

	auto readDiscState = [&](BYTE& discStatus, bool& isErasable) -> bool {
		if (!WriteDiscInternal::WaitForDriveReady(m_drive, 15)) {
			Console::Error("Drive did not become ready for media validation\n");
			return false;
		}
		bool full = false, blank = false;
		if (!CheckRewritableDisk(full, isErasable, true, &blank)) {
			Console::Error("Could not verify a writable CD and its recording status.\n");
			return false;
		}
		discStatus = blank ? 0 : full ? 2 : 1;
		return true;
	};

	auto ensureBlankWritableMedia = [&](bool allowBlanking, bool announce) -> bool {
		BYTE discStatus = 0;
		bool isErasable = false;
		if (!readDiscState(discStatus, isErasable)) return false;

		if (announce) {
			Console::Success("Disc type: ");
			std::cout << (isErasable ? "CD-RW (rewritable)\n" : "CD-R (write-once)\n");
		}

		if (discStatus == 0x00) {
			if (announce)
				Console::Success("Disc is empty and ready for writing\n");
			return true;
		}

		if (discStatus != 0x01 && discStatus != 0x02) {
			Console::Error("Drive returned an unsupported disc status (0x");
			std::cout << std::hex << static_cast<int>(discStatus)
				<< std::dec << ")\n";
			return false;
		}

		if (!isErasable) {
			Console::Error("CD-R already contains data and cannot be erased\n");
			Console::Info("Insert a blank CD-R disc and try again\n");
			return false;
		}

		if (!allowBlanking) {
			Console::Error("Expected a blank disc, but the loaded CD-RW contains data\n");
			return false;
		}

		Console::Warning(discStatus == 0x01
			? "CD-RW disc has an incomplete session\n"
			: "CD-RW disc is fully written\n");
		if (simulate) return false;
		const auto erased = BlankRewritableDisk(true);
		if (!CanWriteAfterErase(erased)) {
			preparationFailure = StoppedByErase(erased);
			return false;
		}
		if (g_interrupt.IsInterrupted()) return false;
		blankedForThisWrite = true;

		if (!readDiscState(discStatus, isErasable) || discStatus != 0x00) {
			Console::Error("Disc did not report a blank state after erasing\n");
			return false;
		}
		Console::Success("Disc blanking verified\n");
		return true;
	};

	DWORD programCapacity = 0;
	auto verifyCapacity = [&]() -> bool {
		if (!WriteDiscInternal::WaitForDriveReady(m_drive, 15)) {
			Console::Error("Drive did not become ready for capacity validation\n");
			return false;
		}

		// READ TRACK INFORMATION: type=1 (track number), track 0xFF (invisible/blank)
		BYTE trackInfoCmd[10] = { 0x52, 0x01, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x24, 0x00 };
		BYTE trackInfoResp[36] = { 0 };
		BYTE sk = 0, asc = 0, ascq = 0;
		DWORD transferred = 0;
		if (!m_drive.SendSCSIWithSense(trackInfoCmd, sizeof(trackInfoCmd),
			trackInfoResp, sizeof(trackInfoResp), &sk, &asc, &ascq, true, 60, &transferred)) {
			Console::Error("Could not determine writable disc capacity (");
			std::cout << m_drive.GetSenseDescription(sk, asc, ascq) << ")\n";
			return false;
		}

		const WORD responseLength =
			(static_cast<WORD>(trackInfoResp[0]) << 8) | trackInfoResp[1];
		if (transferred < 28 || transferred > sizeof(trackInfoResp) || responseLength < 26) {
			Console::Error("Drive returned incomplete track-capacity data\n");
			return false;
		}

		const DWORD freeBlocks =
			(static_cast<DWORD>(trackInfoResp[16]) << 24) |
			(static_cast<DWORD>(trackInfoResp[17]) << 16) |
			(static_cast<DWORD>(trackInfoResp[18]) << 8) |
			static_cast<DWORD>(trackInfoResp[19]);
		if (freeBlocks == 0) {
			Console::Error("Drive reports no writable program sectors on this disc\n");
			return false;
		}

		// Free Blocks is the writable program-area capacity beginning at LBA 0.
		// The pregap occupies negative LBAs and the recorder reserves/generates
		// the lead-out, so neither is charged against this program-area count.
		programCapacity = freeBlocks;
		if (totalSectors > freeBlocks) {
			Console::Error("Image too large for disc (need ");
			std::cout << totalSectors << " program sectors, disc has "
				<< freeBlocks << " free)\n";
			Console::Info("Use a higher-capacity disc (e.g., 80-min or 90-min CD-R)\n");
			return false;
		}
		return true;
	};

	Console::Info("Checking disc media status...\n");
	const bool allowErase = erasePolicy == WriteDiscInternal::ErasePolicy::PromptIfNeeded &&
        !discAlreadyBlanked && !simulate;
	if (!ensureBlankWritableMedia(allowErase, true) ||
		!verifyCapacity()) {
		return preparationFailure;
	}

	// ── Check CD-Text write capability early (before write mode setup) ──
	bool canWriteCDText = false;
	if (WriteDiscInternal::HasCDTextContent(discTitle, discPerformer, tracks)) {
		DriveCapabilities caps;
		canWriteCDText = m_drive.DetectCapabilities(caps) && caps.supportsWriteCDText;
		if (!canWriteCDText && !captured) {
			Console::Warning("Drive does not advertise CD-Text write support - skipping\n");
		}
	}

	// A rip immediately before this burn may have left a Pioneer drive in the
	// Quiet + Fragile/Rental-CD slow-spin read preset (ApplyAudioExtractionPreset).
	// Those read-optimized modes survive the eject/media-swap and stop the drive
	// from streaming a write -- the BDR-S13U aborts a few hundred sectors in with
	// COMMAND SEQUENCE ERROR (KEY=05 ASC=2C ASCQ=00). Restore the drive's default
	// write-capable state first. No-op on non-Pioneer drives.
	{
		PioneerVendor pioneer(m_drive);
		if (pioneer.IsPioneerDrive()) {
			// Detect whether the preset is actually engaged *before* clearing, so
			// the message reflects reality: ClearAudioExtractionPreset() returns
			// true whenever the vendor commands are accepted, not whether the modes
			// were on. fragileCdOn (cap byte 56) is the reliable signal; a non-
			// default Quiet level (byte 2) corroborates it. The reset itself runs
			// unconditionally -- it is idempotent, so the burn is always write-ready
			// even if the cap bits under-report -- but we only announce it when the
			// drive was genuinely left in the read preset.
			const PioneerCapabilities& pc = pioneer.Capabilities();
			bool inReadPreset = pc.valid &&
				(pc.fragileCdOn ||
					(pc.advancedQuietCurrent != 0xFF && pc.advancedQuietCurrent != 0));
			pioneer.ClearAudioExtractionPreset();
			if (inReadPreset) {
				Console::Info("Reset Pioneer read preset (Quiet/Fragile) left by the previous rip\n");
			}

			// Burn-after-copy failure: the rip leaves the drive's write channel /
			// buffer in a read-session state the BDR-S13U cannot stream a burn out
			// of. It accepts the cue sheet and starts writing, then aborts about
			// 567 sectors in (~ its write-buffer depth) with COMMAND SEQUENCE ERROR
			// (KEY=05 ASC=2C ASCQ=00). A CD-RW only recovers because BLANK cycles
			// the write subsystem first; a write-once CD-R has no blank pass. When
			// we are NOT coming off a blank, drop and re-Open the drive handle so
			// the burn runs on a clean handle, free of the per-handle driver state
			// the prior read session left behind. Non-destructive: no eject, no
			// erase, no marks. The media stays loaded across the re-Open.
			if (!blankedForThisWrite) {
				Console::Info("Resetting drive handle to clear read-session state before write...\n");
				if (!m_drive.Reopen()) {
					Console::Error("Failed to reopen drive after reset - aborting write\n");
					return Recording::Failed;
				}
				if (!ensureBlankWritableMedia(false, false) ||
					!verifyCapacity()) {
					Console::Error("Media validation failed after reopening the drive\n");
					return Recording::Failed;
				}
			}
		}
	}

	// Retain media-change notifications consumed by speed selection or OPC.
	BalanceProbeEvidence media;
	ScopedBalanceReads monitor(m_drive, &media);
	// Set drive write speed BEFORE power calibration (OPC is speed-dependent).
	// SET CD SPEED is only a request: modern media/firmware commonly clamp a
	// 1x request to 4x, 8x, or another supported write strategy. Read back the
	// selected value instead of unconditionally reporting the request as fact.
	WORD actualReadKB = 0;
	WORD actualWriteKB = 0;
	bool exactSpeed = m_drive.TrySetSpeedAndVerify(
		speed, speed, &actualReadKB, &actualWriteKB);
	if (actualWriteKB > 0) {
		int actualWriteX =
			(static_cast<int>(actualWriteKB) + CD_SPEED_1X / 2) / CD_SPEED_1X;
		if (actualWriteX < 1) actualWriteX = 1;

		if (exactSpeed || actualWriteX == speed) {
			Console::Success("Drive write speed confirmed at ");
		}
		else {
			Console::Info("Drive selected write speed ");
		}
		std::cout << actualWriteX << "x (" << actualWriteKB << " KB/s";
		if (actualWriteX != speed)
			std::cout << "; requested " << speed << "x";
		std::cout << ")\n";
	}
	else {
		Console::Warning("Could not verify the drive's selected write speed; ");
		std::cout << speed << "x was requested.\n";
	}

	// Plextor PoweRec: surface the drive's current state so the user knows
	// whether the smarter Plextor-only calibration path is in effect.
	// Toggling is a separate menu action; here we only report. Gate on a genuine
	// PLEXTOR vendor string -- IsPlextor() also matches LiteOn (shared chipset),
	// but PoweRec (0xED) is Plextor-only, so labeling a LiteOn "Plextor PoweRec"
	// would be misleading.
	{
		std::string poweRecVendor, poweRecModel;
		if (m_drive.GetDriveInfo(poweRecVendor, poweRecModel) &&
			poweRecVendor.find("PLEXTOR") != std::string::npos) {
			bool poweRecOn = false;
			if (m_drive.GetPoweRec(poweRecOn)) {
				Console::Info("Plextor PoweRec: ");
				std::cout << (poweRecOn ? "ENABLED" : "disabled") << "\n";
			}
		}
	}

	if (m_drive.MonitoredReadStopped()) return Recording::Failed;
	// Power calibration
	if (usePowerCalibration && !simulate) {
		if (!PerformPowerCalibration()) {
			return Recording::Failed;
		}
	}

    if (m_drive.MonitoredReadStopped()) return Recording::Failed;
    if (captured && !simulate) {
        const auto changes = image->Changes();
        std::string fallbackTracks;
        for (const auto& t : image->tracks) {
            if (!t.unconfirmedClock) continue;
            if (!fallbackTracks.empty()) fallbackTracks += ",";
            fallbackTracks += std::to_string(t.number);
        }
        if (!fallbackTracks.empty()) {
            Console::Warning("Unconfirmed Q timing. Using CUE pregaps on tracks ");
            std::cout << fallbackTracks << ".\n";
        }
        if (image->CanWriteRaw()) {
            if (mode == BurnMode::Playback && !changes.empty() && fallbackTracks.empty())
                Console::Info("Playback | Aligning validated pregaps to TOC starts.\n");
            if (WriteDiscInternal::HasCDTextContent(discTitle, discPerformer, tracks)) {
                image->cdText = WriteDiscInternal::CDTextForRaw(
                    WriteDiscInternal::BuildCDTextPacks(discTitle, discPerformer, tracks));
            }
            const auto raw = WriteDiscInternal::TryRawPW(m_drive, binFile, image, speed, simulate);
            if (raw == BurnFidelity::Result::Written) return completed(WriteMethod::RawPW);
            if (raw == BurnFidelity::Result::FinalizationUnconfirmed) return Recording::FinalizationUnconfirmed;
            if (raw == BurnFidelity::Result::Failed || g_interrupt.IsInterrupted()) return Recording::Failed;
            if (!BurnFidelity::AllowSAO(*image, true, [&](const std::string& message) {
                return ConfirmSAO(SaoLoss(tracks, discMCN) + message);
            })) return Recording::Failed;
            // Recorder ownership changed. Re-check without allowing a second erase.
            if (!ensureBlankWritableMedia(false, false) || !verifyCapacity()) return Recording::Failed;
            m_drive.SetSpeed(speed, speed);
        }
        if (!image->CanWriteRaw() || mode != BurnMode::Playback) {
            Console::Warning("SAO fallback | ");
            std::cout << (image->CanWriteRaw() ? "raw P-W unavailable" : image->reason);
            if (image->playbackPlanned) std::cout << " | Using playback pregaps";
            else if (!changes.empty()) std::cout << " | Pregaps (source->SAO frames): " << changes;
            else if (!image->partial) std::cout << " | CUE timing only";
            if (mode != BurnMode::Playback)
                std::cout << " | Captured P-W cannot be preserved";
            std::cout << '\n';
        } else {
            Console::Info("Raw P-W unavailable. SAO will use the playback pregaps.\n");
        }
    }
    if (captured && !canWriteCDText &&
        WriteDiscInternal::HasCDTextContent(discTitle, discPerformer, tracks))
        Console::Warning("Drive does not advertise SAO CD-Text support. Skipping CD-Text.\n");
    constexpr int subchannelMode = 0;

	if (m_drive.MonitoredReadStopped()) return Recording::Failed;
	// ── CD-Text: choose a delivery method BEFORE sending the cue sheet ───
	// Two mechanisms:
	//   1. WRITE BUFFER (0x3B): the classic Plextor vendor path. The drive
	//      buffers the packs (independent of the cue sheet) and embeds them in
	//      the lead-in it generates during the SAO burn. The cue sheet stays plain.
	//   2. SAO host lead-in method (the portable path, per the libburn SAO
	//      cookbook): the cue sheet's lead-in DATA FORM is flagged for CD-Text
	//      (| 0x40) and the host writes the lead-in itself as 96-byte CD-Text
	//      blocks (ATIP lead-in start down to LBA -150) as the first phase of one
	//      continuous SAO write; WriteAudioSectors then continues from -150.
	// Deciding the method here -- before the cue sheet -- lets us send the cue
	// sheet exactly once with the correct flag (no reopen, no wasted send), so the
	// drive speed and power calibration set above stay in effect.
	std::vector<BYTE> cdTextPacks;
	bool cdTextViaWriteBuffer = false;
	bool cdTextViaLeadIn = false;
	if (canWriteCDText) {
		cdTextPacks = WriteDiscInternal::BuildCDTextPacks(discTitle, discPerformer, tracks);
		if (!cdTextPacks.empty()) {
			Console::Info("CD-Text: ");
			std::cout << (cdTextPacks.size() / 18) << " packs (";
			if (!discPerformer.empty()) std::cout << discPerformer;
			if (!discPerformer.empty() && !discTitle.empty()) std::cout << " - ";
			if (!discTitle.empty()) std::cout << discTitle;
			std::cout << ")\n";

			cdTextViaWriteBuffer = WriteDiscInternal::SendCDTextToDevice(m_drive, cdTextPacks);
			cdTextViaLeadIn = !cdTextViaWriteBuffer;
			if (cdTextViaWriteBuffer)
				Console::Success("CD-Text queued via WRITE BUFFER (drive embeds it in the lead-in)\n");
			else
				Console::Info("WRITE BUFFER unavailable -- writing CD-Text into the lead-in (SAO)\n");
		}
	}

	// ── Send the disc layout (cue sheet) once, flagged for a CD-Text lead-in
	// only when we will write that lead-in ourselves ───────────────────
	bool layoutAccepted = false;
	const auto setup = WriteDiscInternal::PrepareDriveForWrite(m_drive, subchannelMode, false, simulate);
	if (setup == WriteDiscInternal::WriteSetup::Failed || m_drive.MonitoredReadStopped()) return Recording::Failed;
	if (setup == WriteDiscInternal::WriteSetup::Ready) {
		Console::Info("\nSending disc layout to drive...\n");
		if (WriteDiscInternal::BuildAndSendCueSheet(
				m_drive, tracks, totalSectors, subchannelMode, true, false, cdTextViaLeadIn)) {
			layoutAccepted = true;
		}
		else if (cdTextViaLeadIn) {
			// The CD-Text lead-in flag may be what the drive rejected; retry the
			// cue sheet plain and burn audio without CD-Text.
			Console::Warning("Cue sheet with CD-Text lead-in flag rejected - retrying without CD-Text\n");
			cdTextViaLeadIn = false;
			if (WriteDiscInternal::BuildAndSendCueSheet(m_drive, tracks, totalSectors, subchannelMode)) {
				layoutAccepted = true;
			}
		}
	}

	// Modern Pioneer BD writers (e.g. BDR-S13U) reject the legacy raw-SCSI
	// SEND CUE SHEET (0x5D) path for CD-DA in *every* mode -- a firmware
	// limitation, not a malformed cue sheet. When no raw layout is accepted,
	// fall back to the Windows IMAPI2 Disc-At-Once writer.
    if (m_drive.MonitoredReadStopped()) return Recording::Failed;
    if (!layoutAccepted && simulate) {
        Console::Error("Simulation is unavailable for this layout. No real-write fallback will be used.\n");
        return Recording::Failed;
    }
	if (!layoutAccepted) {
		Console::Warning("Drive rejected every raw-SCSI disc layout\n");
        const auto streams = WriteDiscInternal::ImapiAudioRanges(cueTracks, totalSectors);
        if (streams.empty()) {
            Console::Error("Cannot safely divide the audio image into contiguous IMAPI tracks.\n");
            return Recording::Failed;
        }
        if (totalSectors + 150ull * (streams.size() - 1) > programCapacity) {
            Console::Error("Insufficient capacity for all audio and the Windows inter-track pauses.\n");
            return Recording::Failed;
        }
		std::string fallbackWarning =
			"The drive rejected exact raw-SCSI writing.\n\n"
			"Windows IMAPI keeps the first prefix in track 1 and appends each "
            "pregap to the preceding track. It can add two seconds of silence between "
            "tracks, change track starts and use Track-At-Once.";
		const bool hasMetadata =
			WriteDiscInternal::HasCDTextContent(discTitle, discPerformer, tracks) ||
			hasIdentifiers;
		if (hasMetadata) {
			fallbackWarning +=
				"\nCD-Text, catalog number, and ISRC metadata will not be preserved.";
		}
		fallbackWarning += "\n\nWrite a non-exact fallback disc anyway?";
		if (!GuiInput::PromptYesNo("Non-exact IMAPI fallback",
			fallbackWarning.c_str())) {
			g_interrupt.SetInterrupted(true);
			Console::Info("Write cancelled. The destination disc was not written\n");
			return Recording::Failed;
		}
		Console::Warning("User accepted a non-exact IMAPI2 fallback write\n");
		const auto result = WriteDiscIMAPI(binFile, streams, totalSectors, speed);
		if (result == BurnFidelity::Result::FinalizationUnconfirmed) return Recording::FinalizationUnconfirmed;
		return result == BurnFidelity::Result::Written ? completed(WriteMethod::ImapiFallback) : Recording::Failed;
	}

	// ── Write CD-Text into the lead-in (host method), the first phase of the
	// continuous SAO write; WriteAudioSectors then continues from LBA -150 ──
	if (cdTextViaLeadIn) {
		bool safeToRetry = false;
		if (WriteDiscInternal::SendCDTextLeadInToDevice(m_drive, cdTextPacks, safeToRetry)) {
			Console::Success("CD-Text written into the lead-in\n");
		}
		else if (!safeToRetry || m_drive.MonitoredReadStopped()) {
			Console::Error("CD-Text lead-in stopped. The disc may be partially written. No retry.\n");
			return Recording::Failed;
		}
		else {
			// Rejected before committing anything -- recover a clean audio-only
			// session (reopen for a fresh cue sheet) so the burn still succeeds.
			Console::Warning("CD-Text lead-in path failed - burning audio without CD-Text\n");
			if (!m_drive.Reopen()) {
				Console::Error("Failed to reopen drive after CD-Text fallback\n");
				return Recording::Failed;
			}
			if (!ensureBlankWritableMedia(false, false) ||
				!verifyCapacity()) {
				Console::Error("Media validation failed after CD-Text recovery\n");
				return Recording::Failed;
			}
			m_drive.SetSpeed(speed, speed);  // re-apply speed dropped with the handle
			if (WriteDiscInternal::PrepareDriveForWrite(m_drive, subchannelMode, false, simulate) !=
				WriteDiscInternal::WriteSetup::Ready ||
				!WriteDiscInternal::BuildAndSendCueSheet(m_drive, tracks, totalSectors, subchannelMode)) {
				Console::Error("Failed to restore normal write layout\n");
				return Recording::Failed;
			}
		}
	}

	Console::Info("\nWriting sectors...\n");
	if (!WriteAudioSectors(binFile, subFile, tracks, totalSectors,
		hasSubchannel, needsDeinterleave, subchannelMode, discMCN)) {
		Console::Error("Failed to write sectors\n");
		return Recording::Failed;
	}

	// In simulate (Test Write) mode nothing is committed, so readback
	// verification would always fail against the still-blank disc. Skip it and
	// report the dry-run as a success instead of a spurious write failure.
    if (simulate) return Recording::Simulated;

	return VerifyWriteCompletion(binFile) && !media.mediumChanged
        ? completed(WriteMethod::SAO) : Recording::FinalizationUnconfirmed;
}
