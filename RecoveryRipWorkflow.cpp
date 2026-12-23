#include "RecoveryRipWorkflow.h"
#include "CopyWorkflow.h"
#include "FileUtils.h"
#include "ConsoleColors.h"
#include "GuiInput.h"
#include "Progress.h"
#include "MenuHelpers.h"
#include "Preservation.h"
#include "ArtifactTransaction.h"
#include "CopyQRecovery.h"
#include "RecoveryCheckpoint.h"
#include <windows.h>
#include <iostream>

bool RunRecoveryRipWorkflow(OpticalDrive& copier, DiscInfo& disc,
	const std::wstring& /*workDir*/) {
	RecoverySource source(copier.GetDriveRef(), disc);
	if (!source.Current()) {
		Console::Error("Cannot confirm the scanned disc. Rescan before recovery.\n");
		return false;
	}
	struct RawSectorRelease {
		DiscInfo& value;
		~RawSectorRelease() { value.rawSectors.clear(); value.rawSectors.shrink_to_fit(); }
	} rawSectorRelease{ disc };

	Console::Heading("\n=== Recovery Rip (drive-independent) ===\n");
	Console::Info("Rebuilds hard sectors from cross-read consensus rather than\n");
	Console::Info("trusting the drive's C2. Slow but resilient on damaged discs.\n");
	Console::Info("(Enter 0 / Cancel at any prompt to go back to the menu.)\n");

	{
		std::vector<std::string> warnings;
		if (!copier.RunPreflightChecks(disc, warnings)) {
			std::string msg = "Disc preflight reported issues:\n";
			for (const auto& w : warnings) msg += "  - " + w + "\n";
			msg += "\nContinue anyway?";
			if (!GuiInput::PromptYesNo("Disc preflight", msg.c_str())) {
				Console::Info("Recovery rip cancelled.\n");
				return false;
			}
		}
	}

	if (disc.sessionCount > 1) {
		disc.selectedSession = 1;
		Console::Info("Multi-session disc — using session 1 (audio).\n");
	}

	// Speed: low speeds read marginal media more reliably. This doubles as the
	// engine's per-pass speed cap.
	int speed = copier.SelectScanSpeed();

	int subch = copier.SelectSubchannel();
	if (subch == -1) return false;
	disc.includeSubchannel = (subch == 1);

	int pregapMode = copier.SelectPregapMode();
	if (pregapMode == -1) return false;
	disc.pregapMode = static_cast<PregapMode>(pregapMode);

	bool offsetOk = false;
	int offset = copier.SelectOffset(&offsetOk);
	if (!offsetOk) return false;
	disc.driveOffset = offset;

	// The hybrid C2 tie-break can only engage if the drive reports C2 at all.
	DriveCapabilities driveCaps;
	bool haveDriveCaps = false;
	{
		std::cout << "\nDetecting drive capabilities..." << std::flush;
		if (copier.DetectDriveCapabilities(driveCaps)) {
			haveDriveCaps = true;
			disc.enableC2Detection = driveCaps.supportsC2ErrorReporting;
			std::cout << " done.\n";
		}
		else {
			disc.enableC2Detection = false;
			std::cout << " skipped (detection failed).\n";
		}
	}

	RecoveryRipConfig config;
	config.maxSpeed = speed;        // SelectScanSpeed returns 0 for "max"
	config.cacheDefeat = true;

	// Output directory via native folder picker.
	Console::Info("\nChoose the output directory for the recovered image...\n");
	std::wstring outputDir = GuiInput::PromptForFolder(L"Choose output directory for recovery rip");
	if (outputDir.empty()) {
		Console::Info("Recovery rip cancelled (no output directory selected).\n");
		return false;
	}
	outputDir = NormalizePath(outputDir);
	if (!outputDir.empty() && outputDir.back() != L'\\' && outputDir.back() != L'/')
		outputDir += L"\\";
	if (!CreateDirectoryRecursive(outputDir)) {
		Console::Error("Failed to create directory: ");
		std::wcerr << outputDir << L"\n";
		return false;
	}

	// Synthesize a basename from CD-TEXT when available.
	std::wstring defaultName = L"AudioCD_recovered";
	if (!disc.cdText.albumTitle.empty()) {
		std::string title = disc.cdText.albumTitle;
		if (!disc.cdText.albumArtist.empty())
			title = disc.cdText.albumArtist + " - " + title;
		int len = MultiByteToWideChar(CP_UTF8, 0, title.c_str(), -1, nullptr, 0);
		if (len > 1) {
			std::wstring wideTitle(static_cast<size_t>(len - 1), L'\0');
			MultiByteToWideChar(CP_UTF8, 0, title.c_str(), -1, &wideTitle[0], len);
			std::wstring sanitized = SanitizeFilename(wideTitle);
			if (!sanitized.empty()) defaultName = sanitized;
		}
	}
	std::wstring path = outputDir + defaultName;
	Console::Success("Output directory: ");
	std::wcout << outputDir << L"\n";
	std::wcout << L"Using filename: " << path << L"\n";

	{
		DWORD estSectors = 0;
		for (const auto& t : disc.tracks) {
			if (disc.selectedSession > 0 && t.session != disc.selectedSession) continue;
			DWORD start = (disc.pregapMode == PregapMode::Skip) ? t.startLBA : t.pregapLBA;
			if (t.endLBA >= start) estSectors += (t.endLBA - start + 1);
		}
		const auto required = RecoverySpaceRequired(estSectors, disc.includeSubchannel);
		ULARGE_INTEGER available{};
		if (estSectors && GetDiskFreeSpaceExW(outputDir.c_str(), &available, nullptr, nullptr) &&
			available.QuadPart < required) {
			char buf[160];
			std::snprintf(buf, sizeof(buf),
				"Insufficient free space at output path (image, checkpoint and reports need ~%llu MiB). Continue anyway?",
				(required + 1048575) / 1048576);
			if (!GuiInput::PromptYesNo("Low disk space", buf)) {
				Console::Info("Recovery rip cancelled.\n");
				return false;
			}
		}
	}

	std::optional<DriveDoorLockGuard> captureLock(std::in_place, copier.GetDriveRef());
	if (!source.Current()) {
		Console::Error("Source disc changed or became unavailable. Rescan before recovery.\n");
		return false;
	}

	Console::Info("\nReading disc (recovery engine)...\n");
	ProgressIndicator prog;
	prog.SetLabel("Recover");
	prog.Start();
	RecoveryCheckpoint checkpoint;
	RecoveryRipResult result;
	bool ok = copier.ReadDiscRecovery(disc, config, result,
		MakeProgressCallback(&prog), path, &checkpoint);
	prog.Finish(ok);
	if (!ok) {
		Console::Warning("Recovery stopped. Resume sidecars were kept beside the planned output.\n");
		return false;
	}

	CopyQRecovery::Report qReport;
	if (!CopyQRecovery::Run(copier.GetDriveRef(), disc, qReport, config.maxSpeed,
		&checkpoint, [&] { return !source.Current(); })) {
		Console::Warning("Q verification stopped. Recovery sidecars retained.\n");
		return false;
	}
	checkpoint.Close();
	captureLock.reset();
	if (!source.Current()) {
		Console::Warning("Source changed or recovery cancelled. Checkpoints retained.\n");
		return false;
	}
	if (!qReport.unresolved.empty())
		result.assessment += ". Unresolved Q CRC errors remain in the SUB.";

	if (disc.driveOffset != 0) {
		const bool skip = disc.pregapMode == PregapMode::Skip;
		copier.ApplyOffsetCorrection(disc, skip);
		if (skip) result.assessment += ". Offset samples unavailable at skipped gaps are zero-padded.";
	}

	DataValidationSummary dataValidation;
	const bool hasDataTracks = ValidateDataTracks(disc, dataValidation);
	if (hasDataTracks && !dataValidation.AllValid())
		result.assessment += ". Some raw data sectors failed integrity checks.";
	PreservationOffsetResult preservationOffset =
		AnalyzePreservationWriteOffset(disc);

	Console::Info("Saving files...\n");
    ArtifactTransaction publication{std::filesystem::path(path)};
    if (!copier.StageImage(disc, path, publication)) {
		Console::Error("Failed to save!\n");
		return false;
	}

	std::vector<DWORD> mismatched;
    const auto stagedBase = publication.NamedPath(path).wstring();
    if (!copier.VerifyWrittenArtifacts(stagedBase, disc, mismatched)) {
		Console::Error("Written recovery artifacts did not match in-memory data.\n");
		return false;
	}

    const auto reportPath = publication.StageNamed(path + L"_recovery.txt").wstring();
    if (!copier.SaveRecoveryReport(result, reportPath, &qReport)) {
		Console::Error("Failed to save the recovery report.\n");
		return false;
	}

	std::vector<std::wstring> artifacts =
		CollectPreservationArtifacts(stagedBase, disc);
	artifacts.push_back(reportPath);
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
	manifest.workflow = "Recovery rip";
	manifest.artifacts = artifacts;
	manifest.drive = haveDriveCaps ? &driveCaps : nullptr;
	manifest.recovery = &result;
	manifest.dataValidation = hasDataTracks ? &dataValidation : nullptr;
	manifest.writeOffset = &preservationOffset;
	std::wstring manifestPath = path + L".manifest.json";
	if (!PublishPreservationSet(publication, disc, manifest, manifestPath)) {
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

	const bool recoveryComplete = RecoveryComplete(result, dataValidation, !qReport.unresolved.empty());
	if (hasDataTracks && !dataValidation.AllValid())
		Console::Warning("Data sectors failed validation. See the data validation report.\n");
	if (recoveryComplete) {
		if (!RemoveRecoveryCheckpointFiles(path))
			Console::Warning("Output is complete, but recovery sidecars could not be removed.\n");
	}
	else {
		Console::Warning("Recovery sidecars were retained so another pass or drive "
			"can improve the incomplete sectors.\n");
	}

	if (result.unrecovered > 0) {
		Console::Warning("Some sectors were never readable — see the recovery report.\n");
	}
	if (result.partial > 0) {
		Console::Warning("Some sectors remain incomplete — see the recovery report.\n");
	}
	if (result.subchannelFailures > 0) {
		Console::Warning("Some requested subchannel sectors were unreadable — "
			"see the recovery report.\n");
	}
	if (recoveryComplete) {
		Console::Success("Audio confirmed and requested data sectors validated.\n");
	}

	if (result.c2DisputedBytes > 0) {
		char buf[200];
		std::snprintf(buf, sizeof(buf),
			"%lld byte(s) in %d sector(s) were accepted by consensus but flagged "
			"by the drive's C2 — see C2FlaggedBytes in the recovery report.\n",
			result.c2DisputedBytes, result.c2DisputedSectors);
		Console::Warning(buf);
	}

	copier.Eject();

	if (recoveryComplete) Console::Success("\nRecovery rip complete. Files written to: ");
    else Console::Warning("\nPartial recovery. Files written to: ");
	std::wcout << outputDir << L"\n";
    PrintCopyResults(std::cout, copier, disc, path, CopyVerificationStatus::NotPerformed, qReport, &result);
	return true;
}
