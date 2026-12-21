#include "CopyWorkflow.h"
#include "FileUtils.h"
#include "ConsoleColors.h"
#include "AccurateRip.h"
#include "Drive.h"
#include "DriveSelection.h"
#include "GuiInput.h"
#include "Progress.h"
#include "MenuHelpers.h"
#include "PioneerVendor.h"
#include "Preservation.h"
#include "ArtifactTransaction.h"
#include "CopyQRecovery.h"
#include "ImageSource.h"
#include "BurnSource.h"
#include "WriteDiscInternal.h"
#include "WorkflowChecks.h"
#include "WriteFeatureGuard.h"
#include <windows.h>
#include <iostream>
#include <algorithm>

namespace {
// Best-effort: on Pioneer drives, enable PureRead + Quiet speed mode +
// Fragile/Rental CD slow-rotation mode before extracting audio. The user
// chooses the PureRead mode (Master interpolates unreadable samples for a
// gap-free rip; Perfect reports an error instead of fabricating data). These
// settings are session-only (eepSave=false) so the drive returns to its prior
// state on next power-cycle. Silent no-op for non-Pioneer drives.
void TryApplyPioneerAudioPreset(OpticalDrive& copier) {
    PioneerVendor pioneer(copier.GetDriveRef());
    if (!pioneer.IsPioneerDrive()) return;
    PioneerCapabilities pc;
    if (!pioneer.ReadCapabilities(pc) || !pc.valid) return;

    // Let the user pick how the drive should treat audio it cannot read
    // cleanly after exhausting retries. Only meaningful when PureRead is
    // supported; otherwise we skip straight to applying the rest of the preset.
    PureReadMode chosenMode = PureReadMode::Master;
    if (pc.pureReadSupport) {
        std::cout << "\n=== Pioneer PureRead Mode ===\n";
        std::cout << "Controls how the drive handles audio it cannot read cleanly\n";
        std::cout << "after exhausting retries.\n\n";
        std::cout << "1. Master (recommended) - interpolate unreadable samples so the\n";
        std::cout << "   rip stays gap-free; a near-perfect estimate fills the gap.\n";
        std::cout << "2. Perfect (strictest)   - report a read error instead of\n";
        std::cout << "   interpolating; unrecoverable samples are never faked.\n";
        std::cout << "Choice: ";
        int c = GetMenuChoice("Pioneer PureRead Mode",
            "Controls how the drive handles audio it cannot read cleanly\n"
            "after exhausting retries.\n\n"
            "1. Master (recommended) - interpolate unreadable samples so the\n"
            "   rip stays gap-free; a near-perfect estimate fills the gap.\n"
            "2. Perfect (strictest)   - report a read error instead of\n"
            "   interpolating; unrecoverable samples are never faked.",
            1, 2, 1);
        chosenMode = (c == 2) ? PureReadMode::Perfect : PureReadMode::Master;
    }

    if (g_interrupt.IsInterrupted()) return;
    const char* modeName = (chosenMode == PureReadMode::Perfect) ? "Perfect" : "Master";

    bool changed = pioneer.ApplyAudioExtractionPreset(/*persist=*/false, chosenMode);
    if (changed) {
        char info[176];
        std::snprintf(info, sizeof(info),
            "Pioneer drive detected - enabling PureRead %s + Quiet + Fragile CD mode for this session.\n",
            modeName);
        Console::Info(info);
    }

    // Confirm PureRead actually engaged by reading the mode back from the drive.
    // ApplyAudioExtractionPreset returns true if ANY preset setting took (Quiet or
    // Fragile can succeed while the PureRead write silently fails), so the "enabled"
    // message above is not proof. Verify PureRead specifically against the drive.
    if (!pc.pureReadSupport) {
        Console::Warning("This Pioneer drive does not support PureRead - extracting without it.\n");
        return;
    }

    PureReadMode mode = PureReadMode::Off;
    bool realTime = false;
    if (pioneer.GetPureReadMode(mode, realTime) && mode != PureReadMode::Off) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "PureRead confirmed engaged (mode=%s%s).\n",
            mode == PureReadMode::Perfect ? "Perfect" : "Master",
            realTime ? ", Real-Time" : "");
        Console::Success(msg);
    }
    else {
        Console::Warning("PureRead did NOT engage - the drive reports it is Off. "
            "Proceeding without PureRead error recovery.\n");
    }
}
}

bool RunCopyWorkflow(OpticalDrive& copier, DiscInfo& disc,
	const std::wstring& /*workDir*/,
	CopyVerificationStatus* outVerificationStatus) {
	CopyVerificationStatus copyVerificationStatus =
		CopyVerificationStatus::NotPerformed;
	struct RawSectorRelease {
		DiscInfo& value;
		~RawSectorRelease() { value.rawSectors.clear(); value.rawSectors.shrink_to_fit(); }
	} rawSectorRelease{ disc };
	if (outVerificationStatus)
		*outVerificationStatus = copyVerificationStatus;
	Console::Info("\n(Enter 0 at any prompt to go back to menu)\n");

	{
		std::vector<std::string> preflightWarnings;
		if (!copier.RunPreflightChecks(disc, preflightWarnings)) {
			std::string msg = "Disc preflight reported issues:\n";
			for (const auto& w : preflightWarnings) {
				msg += "  - " + w + "\n";
			}
			msg += "\nContinue anyway?";
			if (!GuiInput::PromptYesNo("Disc preflight", msg.c_str())) {
				Console::Info("Copy cancelled.\n");
				return false;
			}
		}
	}

	if (disc.sessionCount > 1) {
		// Enhanced/multi-session CDs: auto-select session 1 (audio session)
		// since the data session cannot be ripped properly.
		disc.selectedSession = 1;
		Console::Info("Multi-session disc detected - automatically using session 1 (audio).\n");
	}

	// A full close/reopen refresh replaces DiscInfo and may leave it without the
	// pressing records fetched at initial drive open. Query once for this disc
	// so the offset-corrected extraction can be verified after the read.
	if (!disc.accurateRipLookupAttempted) {
		AccurateRip::Lookup(disc, disc.accurateRipPressings);
	}

	int speed = copier.SelectSpeed();

	int subch = copier.SelectSubchannel();
	if (subch == -1) return false;
	disc.includeSubchannel = (subch == 1);

	const bool audioOnly = std::all_of(disc.tracks.begin(), disc.tracks.end(), [&](const auto& t) {
		return t.isAudio || (disc.selectedSession > 0 && t.session != disc.selectedSession);
	});
	bool prepareForWrite = false;
	bool generateSub = false;
	for (;;) {
		const int pregapMode = copier.SelectPregapMode(audioOnly ? &prepareForWrite : nullptr, disc.includeSubchannel);
		if (pregapMode == -1) return false;
		disc.pregapMode = static_cast<PregapMode>(pregapMode);
		if (!prepareForWrite) break;

		const auto warnings = ReviewPlaybackCopy(disc, disc.includeSubchannel);
		if (!warnings.unresolved.empty()) {
			Console::Warning(warnings.unresolved.c_str());
			std::cout << '\n';
			GuiInput::WaitForKey(warnings.unresolved.c_str());
			if (g_interrupt.IsInterrupted()) return false;
			continue;
		}
		generateSub = disc.includeSubchannel;
		if (!warnings.preEmphasis.empty()) {
			const auto prompt = warnings.preEmphasis +
				"\n\nPrepare a Raw P-W image instead? (Recommended)\n"
				"Yes = BIN/CUE/SUB with PRE flags\nNo = SAO BIN/CUE without PRE on the disc\nCancel = stop copying";
			const int choice = GuiInput::PromptYesNoCancel("Preserve pre-emphasis", prompt.c_str());
			if (choice < 0 || g_interrupt.IsInterrupted()) return false;
			generateSub = choice == 1;
		}
		// The prescan already measured the gaps. This mode needs only the audio read.
		disc.includeSubchannel = false;
		break;
	}

	int errorMode = copier.SelectErrorHandling(disc.includeSubchannel);
	if (errorMode == -1) return false;

	int secureMode = copier.SelectSecureRipMode(speed);
	if (secureMode == -1) return false;

	bool isBurstMode = (secureMode == -2);
	SecureRipConfig secureConfig{};
	if (!isBurstMode) {
		secureConfig = copier.GetSecureRipConfig(static_cast<SecureRipMode>(secureMode));
	}

	disc.loggingOutput = LogOutput::File;

	bool hasAccurateStream = false;
	DriveCapabilities driveCaps;
	bool haveDriveCaps = false;

	// Detect capabilities for ALL modes (including burst)
	{
		std::cout << "\nDetecting drive capabilities..." << std::flush;
		if (copier.DetectDriveCapabilities(driveCaps)) {
			haveDriveCaps = true;
			disc.enableC2Detection = isBurstMode ? false : driveCaps.supportsC2ErrorReporting;
			hasAccurateStream = driveCaps.supportsAccurateStream;
			std::cout << " done.\n";

			TryApplyPioneerAudioPreset(copier);

			// Pioneer C2-enabled READ CD returns audio shifted from the bare 0xF8
			// read path that the AccurateRip-published drive offset was calibrated
			// against. Force C2 off on Pioneer for non-burst rips so the audio
			// matches AccurateRip; multi-pass hashing still provides verification.
			if (!isBurstMode && disc.enableC2Detection) {
				PioneerVendor pioneer(copier.GetDriveRef());
				if (pioneer.IsPioneerDrive()) {
					disc.enableC2Detection = false;
					Console::Info("Pioneer drive - disabling C2 for AccurateRip-compatible reads.\n");
				}
			}

			if (hasAccurateStream && !isBurstMode) {
				Console::Info("Drive supports Accurate Stream (jitter-free reads).\n");

				if (secureConfig.mode == SecureRipMode::Fast) {
					secureConfig.minPasses = 1;
					secureConfig.cacheDefeat = false;
				}
				else if (secureConfig.mode == SecureRipMode::Standard) {
					secureConfig.minPasses = 2;
					secureConfig.cacheDefeat = false;
				}
				else if (secureConfig.mode == SecureRipMode::Paranoid) {
					secureConfig.cacheDefeat = false;
				}
			}
			// No separate message for burst — the later auto-disable block handles it
			else if (hasAccurateStream && isBurstMode) {
				Console::Info("Drive supports Accurate Stream - cache defeat unnecessary in burst mode.\n");
			}
		}
		else {
			disc.enableC2Detection = false;
			std::cout << " skipped (detection failed).\n";
		}
	}

	bool offsetOk = false;
	int offset = copier.SelectOffset(&offsetOk);
	if (!offsetOk) return false;
	disc.driveOffset = offset;

	if (hasAccurateStream) {
		// Both read paths (standard + secure + burst) have cache defeat disabled
		// so skip the prompt entirely
		disc.enableCacheDefeat = false;
		Console::Info("Cache defeat auto-disabled (Accurate Stream drive).\n");
	}
	else {
		int cacheDefeat = copier.SelectCacheDefeat();
		if (cacheDefeat == -1) return false;
		disc.enableCacheDefeat = (cacheDefeat == 1);

		// Sync user's choice into secureConfig so both paths are consistent
		if (secureConfig.mode != SecureRipMode::Disabled) {
			secureConfig.cacheDefeat = disc.enableCacheDefeat;
		}
	}

	// Hide CDR Media (Plextor only) — applied just before the read,
	// restored unconditionally after the read.
	bool hideCDR = false;
	{
		int hideChoice = copier.SelectHideCDRMedia();
		if (hideChoice == -1) return false;
		hideCDR = (hideChoice == 1);
	}

	// Silent Mode (Plextor only) — same lifetime as HideCDR.
	bool silentMode = false;
	{
		int silentChoice = copier.SelectSilentMode();
		if (silentChoice == -1) return false;
		silentMode = (silentChoice == 1);
	}

	// Output directory via native folder picker.
	Console::Info("\nChoose the output directory for the disc copy...\n");
	std::wstring outputDir = GuiInput::PromptForFolder(L"Choose output directory for disc copy");
	if (outputDir.empty()) {
		Console::Info("Copy cancelled (no output directory selected).\n");
		return false;
	}
	outputDir = NormalizePath(outputDir);
	if (!outputDir.empty() && outputDir.back() != L'\\' && outputDir.back() != L'/') {
		outputDir += L"\\";
	}
	if (!CreateDirectoryRecursive(outputDir)) {
		Console::Error("Failed to create directory: ");
		std::wcerr << outputDir << L"\n";
		return false;
	}

	// Writability probe — surface permission issues before the long read.
	{
		std::wstring testFile = outputDir + L".audiocopy_test_" +
			std::to_wstring(GetTickCount64()) + L".tmp";
		HANDLE hTest = CreateFileW(testFile.c_str(), GENERIC_WRITE, 0, nullptr,
			CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
		if (hTest == INVALID_HANDLE_VALUE) {
			Console::Error("Cannot write to directory: ");
			std::wcerr << outputDir << L"\n";
			if (GetLastError() == ERROR_ACCESS_DENIED) {
				Console::Warning("Access denied. Check folder permissions.\n");
			}
			return false;
		}
		CloseHandle(hTest);
	}

	// Synthesize a basename for the .bin/.cue/.log set from CD-TEXT when available.
	std::wstring defaultName = L"AudioCD";
	if (!disc.cdText.albumTitle.empty()) {
		std::string title = disc.cdText.albumTitle;
		if (!disc.cdText.albumArtist.empty()) {
			title = disc.cdText.albumArtist + " - " + title;
		}
		int len = MultiByteToWideChar(CP_UTF8, 0, title.c_str(), -1, nullptr, 0);
		if (len > 1) {
			std::wstring wideTitle(static_cast<size_t>(len), L'\0');
			if (MultiByteToWideChar(CP_UTF8, 0, title.c_str(), -1,
				wideTitle.data(), len) != len)
				wideTitle.clear();
			else
				wideTitle.pop_back();
			std::wstring sanitized = SanitizeFilename(wideTitle);
			if (!sanitized.empty()) defaultName = sanitized;
		}
	}

	if (prepareForWrite) defaultName += generateSub ? L"_Playback" : L"_SAO";
	std::wstring path = outputDir + defaultName;
	Console::Success("Output directory: ");
	std::wcout << outputDir << L"\n";
	std::wcout << L"Using filename: " << path << L"\n";

	struct FeatureRestore {
		ScsiDrive& drive;
		bool& hide;
		bool& silent;
		~FeatureRestore() {
			if (hide) drive.SetHideCDRMedia(false);
			if (silent) drive.SetSilentMode(false);
		}
	} featureRestore{ copier.GetDriveRef(), hideCDR, silentMode };

	if (hideCDR) {
		if (copier.GetDriveRef().SetHideCDRMedia(true)) {
			Console::Info("Hide CDR Media: applied to drive.\n");
		}
		else {
			Console::Warning("Hide CDR Media: drive rejected the request - continuing without it.\n");
			hideCDR = false;
		}
	}

	if (silentMode) {
		if (copier.GetDriveRef().SetSilentMode(true)) {
			Console::Info("Silent Mode: applied to drive.\n");
		}
		else {
			Console::Warning("Silent Mode: drive rejected the request - continuing without it.\n");
			silentMode = false;
		}
	}

	{
		DWORD estSectors = 0;
		for (const auto& t : disc.tracks) {
			if (disc.selectedSession > 0 && t.session != disc.selectedSession) continue;
			DWORD start = (disc.pregapMode == PregapMode::Skip) ? t.startLBA : t.pregapLBA;
			if (t.endLBA >= start) estSectors += (t.endLBA - start + 1);
		}
		if (estSectors > 0 && !copier.CheckDiskSpace(outputDir, estSectors)) {
			char buf[160];
			std::snprintf(buf, sizeof(buf),
				"Insufficient free space at output path (need ~%llu MB). Continue anyway?",
				static_cast<unsigned long long>(estSectors) * AUDIO_SECTOR_SIZE / (1024 * 1024));
			if (!GuiInput::PromptYesNo("Low disk space", buf)) {
				Console::Info("Copy cancelled.\n");
				return false;
			}
		}
	}

	PioneerPureReadSession pureReadSession(copier.GetDriveRef());
	const bool pureReadMonitoring = pureReadSession.Begin();
	bool pureReadFinalized = false;
	auto finishPureReadMonitoring = [&](const char* readOutcome) {
		if (!pureReadMonitoring || pureReadFinalized) return;
		pureReadFinalized = true;

		PioneerPureReadSummary summary;
		if (!pureReadSession.Finish(summary)) {
			Console::Warning("Pioneer Real-Time PureRead counters could not be read after extraction.\n");
			return;
		}

		PrintPioneerPureReadSummary(summary);
		std::wstring reportPath = path + L"_pureread.log";
		if (SavePioneerPureReadSummary(reportPath, summary, "Full-disc copy", readOutcome)) {
			Console::Success("PureRead diagnostic log saved to: ");
			std::wcout << reportPath << L"\n";
		}
		else {
			Console::Warning("Could not save the PureRead diagnostic log.\n");
		}
	};
	if (pureReadMonitoring) {
		Console::Info("Pioneer Real-Time PureRead monitoring started for this read session.\n");
	}

	Console::Info("\nReading disc...\n");
	ProgressIndicator prog;
	prog.SetLabel("Reading");
	prog.Start();

    // Keep the same medium loaded through extraction and the Q rereads.
    std::optional<DriveDoorLockGuard> captureLock;
    if (disc.includeSubchannel) captureLock.emplace(copier.GetDriveRef());
	bool readSuccess = false;
	SecureRipResult secureResult;

	if (isBurstMode) {
		readSuccess = copier.ReadDiscBurst(disc, MakeProgressCallback(&prog), speed, errorMode);
	}
	else {
		// Use secure path even for Standard (single-pass) to avoid abort-on-first-error
		readSuccess = copier.ReadDiscSecure(disc, secureConfig, secureResult,
			MakeProgressCallback(&prog));
	}

	if (!readSuccess) {
		prog.Finish(false);
		finishPureReadMonitoring("Failed before completion");
		return false;
	}
	prog.Finish(true);

	auto extractedAnyAudio = [](const DiscInfo& d) {
		for (size_t i = 0; i < d.rawSectors.size(); i++) {
			const auto& s = d.rawSectors[i];
			size_t n = (s.size() < static_cast<size_t>(AUDIO_SECTOR_SIZE))
				? s.size() : static_cast<size_t>(AUDIO_SECTOR_SIZE);
			for (size_t j = 0; j < n; j++) {
				if (s[j] != 0) return true;
			}
		}
		return false;
	};

	// ── Sanity guard: did we actually extract any audio? ─────────────
	// The per-sector read paths substitute a zero-filled sector whenever a
	// read fails, and both ReadDiscBurst/ReadDiscSecure return success even if
	// every sector failed. Two failure shapes both end up as an all-zero rip:
	//   (a) the drive rejects our CD-DA READ CD form outright (e.g. some
	//       Hitachi-LG HL-DT-ST units) — every read fails and is zero-filled;
	//   (b) the drive returns digital silence with GOOD status.
	// Without this check the workflow would save a large all-zero .bin and
	// report "Copy complete", and VerifyWrittenFile (memory-vs-file) would
	// "pass" because both sides are identical zeros. A real audio CD is never
	// entirely silent, so an all-zero buffer means extraction failed — this is
	// the authoritative signal (a failed read always leaves a zeroed sector).
	{
		bool anyAudio = extractedAnyAudio(disc);

		if (!disc.rawSectors.empty() && !anyAudio && disc.enableC2Detection && !isBurstMode) {
			Console::Warning("\nInitial read produced only silence while C2 reads were enabled.\n");
			Console::Info("Retrying extraction once with C2 disabled for this drive...\n");

			disc.rawSectors.clear();
			disc.badSectors.clear();
			disc.errorCount = 0;
			disc.enableC2Detection = false;
			secureConfig.useC2 = false;
			secureConfig.c2Guided = false;

			if (hideCDR) {
				copier.GetDriveRef().SetHideCDRMedia(true);
			}
			if (silentMode) {
				copier.GetDriveRef().SetSilentMode(true);
			}

			ProgressIndicator retryProg;
			retryProg.SetLabel("Reading");
			retryProg.Start();
			secureResult = SecureRipResult{};
			readSuccess = copier.ReadDiscSecure(disc, secureConfig, secureResult,
				MakeProgressCallback(&retryProg));
			retryProg.Finish(readSuccess);

			if (hideCDR) {
				copier.GetDriveRef().SetHideCDRMedia(false);
			}
			if (silentMode) {
				copier.GetDriveRef().SetSilentMode(false);
			}

			if (!readSuccess) {
				finishPureReadMonitoring("C2-disabled retry failed");
				return false;
			}

			anyAudio = extractedAnyAudio(disc);
			if (anyAudio) {
				Console::Success("Retry succeeded with C2 disabled.\n");
			}
		}

		finishPureReadMonitoring(anyAudio
			? "Completed"
			: "Completed with no extracted audio data");

		if (!disc.rawSectors.empty() && !anyAudio) {
			// badSectors only flavors the message — the trigger is the all-zero
			// buffer above, which is robust regardless of how the drive reported
			// the failures.
			bool mostlyRejected = (!disc.rawSectors.empty() &&
				disc.badSectors.size() * 2 >= disc.rawSectors.size());

			Console::Error("\nNo audio was extracted - the copy contains only digital silence.\n");
			if (mostlyRejected) {
				Console::Warning("The drive rejected the CD-DA read command for the whole disc. This\n"
					"drive may not support the read form OptiScan uses for extraction.\n");

				// Report the actual SCSI sense from the last failed read so the
				// cause is diagnosable (e.g. 05/64/00 = illegal mode for this
				// track; 05/20/00 = invalid command; 05/24/00 = invalid CDB field).
				BYTE sk = 0, asc = 0, ascq = 0;
				if (copier.GetDriveRef().GetLastReadSense(sk, asc, ascq)) {
					std::string desc = copier.GetDriveRef().GetSenseDescription(sk, asc, ascq);
					char senseMsg[256];
					std::snprintf(senseMsg, sizeof(senseMsg),
						"Drive reported: %s (sense KEY/ASC/ASCQ = %02X/%02X/%02X).\n",
						desc.c_str(), sk, asc, ascq);
					Console::Warning(senseMsg);
				}
			}
			else {
				Console::Warning("The drive returned silence for the entire disc. It may be refusing\n"
					"digital audio extraction, or the disc could not be read.\n");
			}
			if (errorMode == 1) {
				Console::Error("Aborting - error handling is set to \"Abort on error\" and no audio was extracted.\n");
				Console::Info("No file written. Re-run with a skip mode to save a best-effort copy.\n");
				return false;
			}
			if (!GuiInput::PromptYesNo("No audio extracted",
				"No audio data was extracted - the result is completely silent.\n\n"
				"Save the empty (all-zero) file anyway?")) {
				Console::Info("Copy cancelled - no file written.\n");
				return false;
			}
			Console::Warning("Saving silent copy at user request.\n");
		}
	}

	// Error-handling policy: "Abort on error" refuses to save a rip that still
	// contains unrecoverable sectors. Burst aborts mid-read (handled in the burst
	// engine); the secure path runs its full multi-pass recovery first, so the
	// abort decision is made here on whatever stayed unrecoverable. Skip modes
	// (2/3) fall through and save with the bad sectors zero-filled. errorCount
	// counts only hard-unrecoverable sectors; sectors that got best-effort data
	// but fell short of secure verification are reported in the secure log.
	if (errorMode == 1 && disc.errorCount > 0) {
		char abortMsg[176];
		std::snprintf(abortMsg, sizeof(abortMsg),
			"\nAborting: %d sector(s) could not be read and error handling is set to \"Abort on error\".\n",
			disc.errorCount);
		Console::Error(abortMsg);
		Console::Info("No file was written. Re-run with a skip mode to save a best-effort (zero-filled) copy.\n");
		return false;
	}

    CopyQRecovery::Report qReport;
    if (!CopyQRecovery::Run(copier.GetDriveRef(), disc, qReport, speed)) return false;
    captureLock.reset();

	// Ensure offset correction is applied before saving.
	if (disc.driveOffset != 0) {
		copier.ApplyOffsetCorrection(disc);
	}

	DataValidationSummary dataValidation;
	const bool hasDataTracks = ValidateDataTracks(disc, dataValidation);
	PreservationOffsetResult preservationOffset =
		AnalyzePreservationWriteOffset(disc);

	bool accurateRipVerificationPerformed = false;
	AccurateRipVerificationResult accurateRipResult =
		AccurateRipVerificationResult::Inconclusive;
	if (!disc.accurateRipPressings.empty()) {
		if (disc.pregapMode == PregapMode::Skip) {
			Console::Warning("\nAccurateRip verification unavailable: Skip mode omitted "
				"pregap sectors required by AccurateRip track boundaries.\n");
		}
		else {
			accurateRipVerificationPerformed = true;
			accurateRipResult =
				AccurateRip::VerifyCRCs(disc, disc.accurateRipPressings);
			if (accurateRipResult == AccurateRipVerificationResult::Verified)
				copyVerificationStatus = CopyVerificationStatus::Verified;
			else if (accurateRipResult == AccurateRipVerificationResult::Mismatch)
				copyVerificationStatus = CopyVerificationStatus::Mismatch;
			else
				copyVerificationStatus = CopyVerificationStatus::Inconclusive;
			if (outVerificationStatus)
				*outVerificationStatus = copyVerificationStatus;
			if (accurateRipResult == AccurateRipVerificationResult::Mismatch) {
				Console::Error("Audio integrity: one or more AccurateRip track "
					"checksums did not match.\n");
				Console::Info("The image will be saved for inspection. Re-rip the affected "
					"track(s) in Safe mode or with verification/auto-retry.\n");
			}
			else if (accurateRipResult ==
				AccurateRipVerificationResult::Inconclusive) {
				Console::Warning("Audio integrity: AccurateRip verification was "
					"inconclusive. The image will be saved for inspection.\n");
			}
		}
	}

	// Keep the drive's original scan intact for the next operation. Move the
	// audio buffer, which would otherwise be released on return.
	DiscInfo prepared;
	if (prepareForWrite) {
		auto audio = std::move(disc.rawSectors);
		prepared = disc;
		prepared.rawSectors = std::move(audio);
		if (!PreparePlaybackCopy(prepared, generateSub)) {
			if (!g_interrupt.IsInterrupted())
				Console::Error("Cannot prepare the scanned pre-gaps for this audio layout. No image saved.\n");
			return false;
		}
	}
	const auto& image = prepareForWrite ? prepared : disc;
	Console::Info("Saving files...\n");
    ArtifactTransaction publication{std::filesystem::path(path)};
    if (!copier.StageImage(image, path, publication)) {
		Console::Error("Failed to save!\n");
		return false;
	}

	std::vector<DWORD> mismatched;
    const auto stagedBase = publication.NamedPath(path).wstring();
    if (!copier.VerifyWrittenArtifacts(stagedBase, image, mismatched)) {
		Console::Error("Written image artifacts did not match in-memory disc data.\n");
		return false;
	}

	std::vector<std::wstring> artifacts =
		CollectPreservationArtifacts(stagedBase, image);
    const auto logPath = path + L".log";
    if (copier.SaveReadLog(disc, publication.NamedPath(logPath).wstring(), &qReport)) {
        const auto staged = publication.StageNamed(logPath);
        if (staged.empty()) return false;
        artifacts.push_back(staged.wstring());
    }

    if (secureConfig.mode != SecureRipMode::Disabled && secureConfig.mode != SecureRipMode::Burst) {
        const auto secureLogPath = path + L"_secure.log";
        if (copier.SaveSecureRipLog(secureResult, publication.NamedPath(secureLogPath).wstring(), disc.pregapDiagnostics)) {
            const auto staged = publication.StageNamed(secureLogPath);
            if (staged.empty()) return false;
            artifacts.push_back(staged.wstring());
        }
    }

	if (hasDataTracks) {
		const auto validationPath = publication.StageNamed(path + L"_data_validation.txt").wstring();
		if (!WriteDataValidationReport(dataValidation, validationPath)) {
			Console::Error("Failed to save raw data-track validation report.\n");
			return false;
		}
		artifacts.push_back(validationPath);
	}

	PreservationManifestContext manifest;
    manifest.qRecovery = &qReport;
	manifest.workflow = !prepareForWrite ? "Full-disc copy" :
		(generateSub ? GeneratedSubchannelWorkflow : "SAO copy with scanned pregaps");
	manifest.artifacts = artifacts;
	manifest.drive = haveDriveCaps ? &driveCaps : nullptr;
	manifest.dataValidation = hasDataTracks ? &dataValidation : nullptr;
	manifest.writeOffset = &preservationOffset;
	manifest.verificationMethod = accurateRipVerificationPerformed
		? "AccurateRip" : "Not performed";
	switch (copyVerificationStatus) {
	case CopyVerificationStatus::Verified:
		manifest.verificationStatus = "VERIFIED";
		manifest.verificationNote = "All eligible audio tracks matched an AccurateRip pressing.";
		break;
	case CopyVerificationStatus::Mismatch:
		manifest.verificationStatus = "NOT VERIFIED";
		manifest.verificationNote = "One or more AccurateRip track checksums did not match.";
		break;
	case CopyVerificationStatus::Inconclusive:
		manifest.verificationStatus = "UNVERIFIED";
		manifest.verificationNote = "AccurateRip did not produce a conclusive decision.";
		break;
	case CopyVerificationStatus::NotPerformed:
	default:
		manifest.verificationStatus = "UNVERIFIED";
		manifest.verificationNote = "AccurateRip verification was not performed.";
		break;
	}
	std::wstring manifestPath = path + L".manifest.json";
	if (!PublishPreservationSet(publication, image, manifest, manifestPath)) {
		Console::Error("Failed to publish the image and preservation manifest.\n");
		return false;
	}
	Console::Success("Preservation manifest saved to: ");
	std::wcout << manifestPath << L"\n";
	if (preservationOffset.detected) {
		std::cout << "Preservation write-offset estimate: "
			<< preservationOffset.sampleOffset << " sample(s), "
			<< preservationOffset.confidencePercent << "% confidence (not applied).\n";
	}

	copier.Eject();

	Console::Info("\nCopy saved. Files written to: ");
	std::wcout << outputDir << L"\n";
	Console::Info("Output basename: ");
	std::wcout << path << L"\n";
    PrintCopyResults(std::cout, copier, image, path, copyVerificationStatus, qReport, nullptr, prepareForWrite);
	// Reaching this point means extraction, artifact write-back verification,
	// and manifest creation all succeeded. The independent AccurateRip verdict
	// is returned separately so an unverified saved copy is not misreported as
	// a failed workflow.
	return true;
}

void RunWriteDiscWorkflow(OpticalDrive& copier, const std::wstring& workDir,
	wchar_t& audioDrive, int* outStatus) {
	if (outStatus) *outStatus = 1;
    const std::wstring cueFile = GuiInput::PromptForFile(
        L"Choose the image CUE sheet to write", L"CUE sheets", L"*.cue", workDir);
    if (cueFile.empty()) return;
    std::wstring binFile, subFile;
    std::string sourceError;
    bool legacySubchannel = false;
    if (!ResolveCueImage(cueFile, binFile, sourceError, &legacySubchannel)) {
        Console::Error(sourceError.c_str());
        return;
    }
    if (legacySubchannel) {
        Console::Warning("This older subchannel CUE changes track starts and AccurateRip IDs. "
            "Use the original .cue for a TOC-preserving copy.\n");
    }
    auto companion = std::filesystem::path(binFile).replace_extension(L".sub");
    std::error_code companionError;
    if (std::filesystem::is_regular_file(companion, companionError) &&
        BurnSource::DeclaresSub(cueFile, companion.wstring())) subFile = companion.wstring();
    std::vector<OpticalDrive::TrackWriteInfo> validatedTracks;
    DWORD validatedSectors = 0;
    std::string title, performer, mcn;
    if (!copier.LoadWriteSource(binFile, cueFile, subFile, validatedTracks,
        validatedSectors, title, performer, mcn)) return;
    std::wcout << L"Source image: " << binFile << L"\n";

    BurnMode mode = BurnMode::Playback;
    const bool audioOnly = std::all_of(validatedTracks.begin(), validatedTracks.end(),
        [](const auto& t) { return t.isAudio; });
    if (!subFile.empty() && audioOnly) {
        bool ok = false;
        const int choice = GetMenuChoice("Audio CD write mode",
            "1. Playback compatibility (recommended)\n"
            "    Keep validated pregap lengths at the CUE track starts.\n\n"
            "2. Archival preservation\n"
            "    Keep captured timing, including any TOC/Q differences.\n\n"
            "3. Raw P-W as saved (even with errors)\n"
            "    Write the SUB unchanged. No archival certification.",
            1, 3, 1, &ok);
        if (!ok) return;
        if (choice == 2) mode = BurnMode::Archival;
        if (choice == 3) mode = BurnMode::RawAsSaved;
    }

    // Give the user a chance to stop before requesting or erasing any media.
    WriteDiscInternal::SourceReview review;
    if (audioOnly && !WorkflowChecks::SimulationRequested() &&
        !review.Check(binFile, cueFile, subFile, mode, validatedSectors, validatedTracks)) {
        if (outStatus) *outStatus = 2;
        return;
    }

	if (!PrepareFileWriter(copier, audioDrive) || g_interrupt.IsInterrupted()) return;

	// ── FIX #4: Early check — verify drive supports writing ─────────
	DriveCapabilities caps;
	if (copier.DetectDriveCapabilities(caps)) {
		if (!(caps.writesCDR || caps.writesCDRW)) {
			Console::Error("Drive does not support CD-R/CD-RW writing\n");
			return;
		}
	}

	// Plextor-only: optional test-write + VariRec tuning
	bool plxTestWrite = false;
	bool plxVariRecOn = false;
	int  plxVariRecOff = 0;
	if (copier.SelectPlextorWriteOptions(plxTestWrite, plxVariRecOn, plxVariRecOff) == -1) {
		return;
	}

    bool restoreTest = false, restoreVariRec = false;
    WriteFeatureGuard featureGuard{copier.GetDriveRef(), restoreTest, restoreVariRec};
    if (mode == BurnMode::RawAsSaved && (plxTestWrite || WorkflowChecks::SimulationRequested())) {
        Console::Error("Raw P-W as saved does not support test writing. No disc was written.\n");
        return;
    }
    if (plxTestWrite || WorkflowChecks::SimulationRequested()) {
        bool full = false, rewritable = false, blank = false;
        if (!copier.CheckRewritableDisk(full, rewritable, true, &blank) || !blank) {
            Console::Error("Simulation requires a blank disc; existing media will not be erased.\n");
            return;
        }
    }
	// Detect disc type and status. Quiet: WriteDisc re-reports the media type
	// just before the burn, so suppress the duplicate readout here.
	bool isFull, isRewritable;
	if (!copier.CheckRewritableDisk(isFull, isRewritable, /*quiet=*/true)) {
		Console::Error("Cannot determine disc type\n");
		return;
	}

	if (isFull && !isRewritable) {
		Console::Error("Disc is full and not rewritable - cannot write\n");
		return;
	}

	bool wasBlanked = false;

	// Offer to erase only if the disc is actually CD-RW
	if (isRewritable && isFull) {
		Console::Warning("CD-RW disc is full. Erase it first?\n");
		std::cout << "1. Quick erase (fast, recommended)\n";
		std::cout << "2. Full erase (thorough, slower)\n";
		std::cout << "3. Cancel\n";
		std::cout << "Choice: ";
		bool ok = false;
		int choice = GetMenuChoice("Erase full CD-RW before writing?",
			"1. Quick erase (fast, recommended)\n"
			"2. Full erase (thorough, slower)\n"
			"3. Cancel",
			1, 3, 1, &ok);

		if (!ok || choice == 3) {
			Console::Info("Write cancelled\n");
			return;
		}

		bool quickBlank = (choice == 1);
		if (!ContinueAfterErase(copier.BlankRewritableDisk(quickBlank), outStatus) || g_interrupt.IsInterrupted()) {
			return;
		}
		wasBlanked = true;

		if (!GuiInput::PromptYesNo("Continue?", "Continue with writing now?")) return;
	}
	else if (isRewritable && !isFull && !plxTestWrite && !WorkflowChecks::SimulationRequested()) {
		// CD-RW with space — optionally erase before writing
		Console::Info("CD-RW disc detected with available space.\n");
		std::cout << "1. Write directly\n";
		std::cout << "2. Quick erase first\n";
		std::cout << "3. Full erase first\n";
		std::cout << "4. Erase only (no write)\n";
		std::cout << "Choice: ";
		bool ok = false;
		int choice = GetMenuChoice("CD-RW with free space - what now?",
			"1. Write directly\n"
			"2. Quick erase first\n"
			"3. Full erase first\n"
			"4. Erase only (no write)",
			1, 4, 1, &ok);
		if (!ok) { Console::Info("Write cancelled\n"); return; }

		// ── FIX #1: Erase-only now offers quick vs full blank ───────
		if (choice == 4) {
			std::cout << "\nErase type:\n";
			std::cout << "1. Quick erase (fast)\n";
			std::cout << "2. Full erase (thorough)\n";
			std::cout << "Choice: ";
			bool eraseOk = false;
			int eraseType = GetMenuChoice("Erase type",
				"1. Quick erase (fast)\n"
				"2. Full erase (thorough)",
				1, 2, 1, &eraseOk);
			if (!eraseOk) { Console::Info("Cancelled\n"); return; }
			const auto erased = copier.BlankRewritableDisk(eraseType == 1);
			if (outStatus) *outStatus = erased == EraseResult::Verified ? EraseOnlyVerified : EraseOutcome(erased);
			return;
		}

		if (choice == 2 || choice == 3) {
			bool quickBlank = (choice == 2);
			if (!ContinueAfterErase(copier.BlankRewritableDisk(quickBlank), outStatus) || g_interrupt.IsInterrupted()) {
				return;
			}
			wasBlanked = true;

			if (!GuiInput::PromptYesNo("Continue?", "Continue with writing now?")) return;
		}
	}

	int speed = copier.SelectWriteSpeed();

	// Ask about power calibration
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

    // Apply write features after media preparation, immediately before burning.
	if (plxTestWrite) {
        restoreTest = true;
		if (copier.GetDriveRef().SetPlextorTestWrite(true)) {
			Console::Warning("TEST WRITE MODE - laser will stay at read power; nothing will be burned.\n");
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
			Console::Warning("VariRec: drive rejected the request - using factory strategy.\n");
			plxVariRecOn = false;
		}
	}

	ReportRecording(copier.WriteDisc(binFile, cueFile, subFile, speed, useCal,
		wasBlanked, mode, plxTestWrite, &review), outStatus);
}
