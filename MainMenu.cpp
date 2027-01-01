#include "MainMenu.h"
#include "BoundaryRescan.h"
#include "BuildInfo.h"
#include "CdRwErase.h"
#include "Recording.h"
#include "AccurateRip.h"
#include "CopyWorkflow.h"
#include "Drive.h"
#include "DriveOffsetDatabase.h"
#include "DriveSelection.h"
#include "GuiInput.h"
#include "InterruptHandler.h"
#include "MenuHelpers.h"
#include "MenuUI.h"
#include "PioneerVendor.h"
#include "Progress.h"
#include "ProtectionCheck.h"
#include "RecoveryRipWorkflow.h"
#include "TrackRipWorkflow.h"
#include "UpdateChecker.h"
#include "WriteFromCueWorkflow.h"
#include "WriteTracksWorkflow.h"
#include <algorithm>
#include <fstream>
#include <filesystem>
#include <iostream>
#include <thread>
#include <vector>

namespace {

enum class PioneerMenuReadPolicy {
    Unchanged,
    StrictContent,
    RawMeasurement
};

PioneerMenuReadPolicy GetPioneerMenuReadPolicy(int operation) {
    switch (operation) {
    // Content reads where retry assistance is useful but interpolation would
    // invalidate an exact comparison or analysis result.
    case 11: // Compare original vs. copy
    case 12: // Audio content analysis
    case 19: // Live AccurateRip offset calibration (when DB lookup misses)
        return PioneerMenuReadPolicy::StrictContent;

    // Measurement/diagnostic reads must observe the medium as-is. PureRead can
    // hide unstable sectors, intentional errors, latency, or error counters.
    case 5:  case 6:  case 7:  case 8:  case 9:  case 10:
    // Menu 19 (operation 17) owns its guard so it can check the disc
    // before configuration and after restoration, before saving its report.
    case 14: case 15: case 16:
    case 20: case 21: case 22: case 24:
    case 28: case 30:
        return PioneerMenuReadPolicy::RawMeasurement;

    default:
        return PioneerMenuReadPolicy::Unchanged;
    }
}

// Pioneer CD Check standalone UI. Measurement mechanics live in the shared
// OpticalDrive engine so every workflow uses identical inspection-state,
// PureRead, retry, cancellation, cleanup, and validity semantics.
bool RunPioneerCdCheck(OpticalDrive& copier, DiscInfo& disc) {
    PioneerVendor pioneer(copier.GetDriveRef());
    if (!pioneer.IsPioneerDrive()) {
        Console::Warning("Pioneer CD Check requires a Pioneer drive. Try menu item 7 (Quality Scan) for supported hardware scans.\n");
        return false;
    }

    PioneerCapabilities capabilities;
    if (pioneer.ReadCapabilities(capabilities) && capabilities.valid &&
        !capabilities.cdCheckSupport) {
        char message[160];
        std::snprintf(message, sizeof(message),
            "Pioneer CD Check support flag (0xF4 byte 44) reads 0x%02X. "
            "The drive does not advertise CD Check. OptiScan will try the native command.\n",
            capabilities.raw[44]);
        Console::Warning(message);
    }

    bool choiceAccepted = false;
    const int choice = GetMenuChoice("Pioneer CD Check",
        "1. Quick radial scan (recommended)\n"
        "   Samples every 0.05 mm, matching Pioneer BD Drive Utility.\n\n"
        "2. Full scan\n"
        "   Measures the complete audio range; can take up to disc duration.",
        1, 2, 1, &choiceAccepted);
    if (!choiceAccepted) return false;

    const PioneerCdCheckScanMode mode = choice == 1
        ? PioneerCdCheckScanMode::Quick : PioneerCdCheckScanMode::Full;

    Console::Heading("\n=== Pioneer CD Check (audio quality) ===\n");
    Console::Info("PureRead is temporarily disabled so errors remain visible.\n");

    PioneerCdCheckSummary summary;
    if (!copier.RunStandalonePioneerCdCheck(disc, mode, summary))
        return false;

    const PioneerCdCheckGrade grade = summary.sawInvalidMeasurement
        ? PioneerCdCheckGrade::D : summary.worstGrade;
    const PioneerCdCheckResult& report = summary.worstSample.valid
        ? summary.worstSample : summary.lastValid;

    std::cout << "\n  Mode:                     "
        << (mode == PioneerCdCheckScanMode::Quick
            ? "Quick (0.05 mm radial samples)" : "Full range") << "\n";
    std::cout << "  Valid measurements:       " << summary.validSamples;
    if (mode == PioneerCdCheckScanMode::Quick)
        std::cout << " / " << summary.plannedSamples;
    std::cout << "\n";
    std::cout << "  Worst C1 uncorr. frames:  " << summary.worstC1Frames << "\n";
    std::cout << "  Worst C2 uncorr. bytes:   " << summary.worstC2Bytes << "\n";
    if (report.teDataValid) {
        std::cout << "  Tracking-Error peak:      " << report.tePeak << "\n";
        std::cout << "  Tracking-Error integ.:    " << report.teIntegrationMax << "\n";
    }
    else {
        std::cout << "  Tracking-Error:           unavailable\n";
    }
    if (summary.sawInvalidMeasurement)
        Console::Warning("  One or more measurement windows were invalid.\n");

    std::cout << "  Pioneer grade:            Level "
        << PioneerCdCheckGradeName(grade) << "\n";

    switch (grade) {
    case PioneerCdCheckGrade::A:
        Console::Success("\nCondition: GOOD\n");
        Console::Info("  Good condition; no CD Check uncorrectable bytes were reported.\n");
        break;
    case PioneerCdCheckGrade::B:
        Console::Success("\nCondition: NORMAL\n");
        Console::Info("  Some areas may not read smoothly, but remain correctable.\n");
        break;
    case PioneerCdCheckGrade::C:
        Console::Warning("\nCondition: LOW\n");
        Console::Info("  Uncorrectable bytes were detected. Use secure extraction and verify\n");
        Console::Info("  the copy independently; PureRead may assist recovery during ripping.\n");
        break;
    case PioneerCdCheckGrade::D:
        Console::Error("\nCondition: BAD\n");
        Console::Info("  Severe uncorrectable or tracking errors were detected.\n");
        break;
    }
    auto advice = summary.worstC2Bytes > 0 ? DiscAdvice::Uncorrectable :
        grade == PioneerCdCheckGrade::D ? DiscAdvice::Test("Pioneer CD Check reported severe tracking errors.") :
        DiscAdvice::Clean;
    if (mode==PioneerCdCheckScanMode::Quick)
        advice.detail="Quick CD Check covers sampled windows only. Other sectors remain untested.";
    advice.Print(std::cout, "  ");
    return !summary.sawInvalidMeasurement;
}

}  // namespace

int DispatchMenuChoice(OpticalDrive& copier, DiscInfo& disc,
                       const std::wstring& workDir, wchar_t& audioDrive,
                       bool& hasTOC, int choice, std::shared_ptr<const SurfaceMapPlot>* finalMap) {
    if (g_interrupt.IsInterrupted()) return 2;
	int dispatchStatus = 0;
	auto requiresTOC = [](int operation) {
		switch (operation) {
		case 3: case 18: case 23: case 25: case 26: case 27: case 31:
		case 33: case FeTeMenuOperation:
			return false;
		default:
			return true;
		}
	};
	if (requiresTOC(choice) && !hasTOC) {
		Console::Error("This operation requires a disc with a valid TOC.\n");
		return 1;
	}

    // The standalone check owns its media lock, drive settings and final status.
    if (choice == 34) return DispatchDiscCheck(copier, disc, hasTOC);

	const PioneerMenuReadPolicy pioneerPolicy = GetPioneerMenuReadPolicy(choice);
	PioneerVendor pioneerProbe(copier.GetDriveRef());
	const bool isPioneer = pioneerPolicy != PioneerMenuReadPolicy::Unchanged &&
		pioneerProbe.IsPioneerDrive();
	PioneerPureReadModeGuard strictPureRead(copier.GetDriveRef(),
		isPioneer && pioneerPolicy == PioneerMenuReadPolicy::StrictContent,
		PureReadMode::Perfect, /*requestRealTime=*/true);
	PioneerPureReadOffGuard rawMeasurementPureRead(copier.GetDriveRef(),
		isPioneer && pioneerPolicy == PioneerMenuReadPolicy::RawMeasurement);
	if (isPioneer && pioneerPolicy == PioneerMenuReadPolicy::RawMeasurement &&
		!rawMeasurementPureRead.engaged()) {
		Console::Error("Pioneer PureRead could not be confirmed Off. "
			"The diagnostic was not started because its measurements would be unreliable.\n");
		rawMeasurementPureRead.Restore();
		return 1;
	}

	if (isPioneer && pioneerPolicy == PioneerMenuReadPolicy::StrictContent) {
		if (strictPureRead.engaged()) {
			Console::Success("Pioneer PureRead Perfect confirmed for strict content reads "
				"(temporary; interpolation disabled).\n");
		}
		else {
			Console::Warning("Pioneer PureRead Perfect could not be enabled; "
				"read failures will still be reported normally.\n");
		}
	}
	{
		switch (choice) {

			// ════════════════════════════════════════════════════════════
			//  Ripping
			// ════════════════════════════════════════════════════════════

			// ── 1. Copy disc ────────────────────────────────────────────
		case 1:
			if (!RunCopyWorkflow(copier, disc, workDir)) dispatchStatus = 1;
            else { disc = DiscInfo{}; hasTOC = false; }
			break;

			// ── 2. Rip tracks (WAV/FLAC) ────────────────────────────────
		case 2:
			if (!RunTrackRipWorkflow(copier, disc, workDir)) dispatchStatus = 1;
			break;

			// ── 3. Write disc ───────────────────────────────────────────
		case 3:
		{
			RunWriteDiscWorkflow(copier, workDir, audioDrive, &dispatchStatus);
			// The workflow may switch drives or replace/erase the mounted medium.
			// Never leave a source TOC associated with the resulting burner handle.
			disc = DiscInfo{};
			hasTOC = false;
			break;
		}

			// ── 4. Write tracks to disc using current disc's pregaps ────
		case 4:
		{
			bool driveOrMediaChanged = false;
			RunWriteTracksWorkflow(copier, disc, workDir, audioDrive, &dispatchStatus,
				&driveOrMediaChanged);
			if (driveOrMediaChanged) {
				disc = DiscInfo{};
				hasTOC = false;
			}
			break;
		}

			// ── 33. Write disc from CUE sheet + audio files ─────────────
			// Stable op id 33, surfaced as GUI button index 4 / display 5 via
			// ButtonToMenuChoice. Numbered past the existing cases so the
			// batch op ids 1..32 kept their meanings when this was inserted
			// ahead of them in the menu.
		case 33:
		{
			RunWriteFromCueWorkflow(copier, workDir, audioDrive, &dispatchStatus);
			// The workflow may switch drives or replace/erase the mounted
			// medium. Never leave a source TOC associated with the resulting
			// burner handle.
			disc = DiscInfo{};
			hasTOC = false;
			break;
		}

			// ════════════════════════════════════════════════════════════
			//  Disc Quality
			// ════════════════════════════════════════════════════════════

			// ── 5. Hardware quality scan ─────────────────────────────────
		case 5: {
			int speed = copier.SelectScanSpeed();
			QCheckResult qcheckResult;
			const bool scanOk = copier.RunQCheckScan(disc, qcheckResult, speed);
            if (scanOk || (qcheckResult.primaryResetFailed && qcheckResult.partialReportReady)) {
                if (!scanOk) dispatchStatus = 1;
				std::wstring logPath = workDir + L"\\qcheck_scan.csv";
				if (copier.SaveQCheckLog(qcheckResult, logPath)) {
					Console::Success("Q-Check scan log saved to: ");
					std::wcout << logPath << L"\n";
				}
				else {
					MenuOutcome::ReportSaveFailed(dispatchStatus, "The Q-Check scan log could not be saved.\n");
					Console::Info("Requested path: ");
					std::wcout << logPath << L"\n";
				}
			}
			else {
				if (qcheckResult.backendUnavailable) {
					Console::Warning("A hardware quality scan is not available on this drive.\n");
					Console::Info("Supported backends are Plextor Q-Check, Pioneer 0x3B/0x3C,\n");
					Console::Info("and LiteOn/MediaTek vendor quality scans.\n");
					Console::Info("\nOptions 8 (C2) and 9 (BLER) can use READ CD C2 when the drive reports a\n");
					Console::Info("functional C2 error-pointer bitmap; a zero-only unsupported\n");
					Console::Info("bitmap must not be interpreted as a clean disc.\n");
				}
				else {
					Console::Error("Q-Check scan failed.\n");
				}
				dispatchStatus = 1;
			}
			break;
		}

			  // ── 6. C2 error scan ──────────────────────────────────────
		case 6: {
			int speed = copier.SelectScanSpeed();
			BlerResult c2Result;
			if (copier.RunC2Scan(disc, c2Result, speed) && !g_interrupt.IsInterrupted()) {
				std::wstring logPath = workDir + L"\\c2_scan.csv";
				if (copier.SaveBlerLog(c2Result, logPath)) {
					Console::Success("C2 scan log saved to: ");
					std::wcout << logPath << L"\n";
				}
				else {
					MenuOutcome::ReportSaveFailed(dispatchStatus, "C2 scan completed, but its log could not be saved.\n");
					Console::Info("Requested path: ");
					std::wcout << logPath << L"\n";
				}
			}
			else {
                if (c2Result.mediumChanged) {
                    disc = DiscInfo{};
                    hasTOC = false;
                }
                if (!g_interrupt.IsInterrupted()) Console::Error("C2 scan failed.\n");
				dispatchStatus = 1;
			}
			break;
		}

			  // ── 7. BLER scan (detailed) ─────────────────────────────────
		case 7: {
			int speed = copier.SelectScanSpeed();
			BlerResult result;
			if (copier.RunBlerScan(disc, result, speed) && !g_interrupt.IsInterrupted()) {
				std::wstring logPath = workDir + L"\\bler_scan.csv";
				if (copier.SaveBlerLog(result, logPath)) {
					Console::Success("BLER log saved to: ");
					std::wcout << logPath << L"\n";
				}
				else {
					MenuOutcome::ReportSaveFailed(dispatchStatus, "BLER scan completed, but its log could not be saved.\n");
					Console::Info("Requested path: ");
					std::wcout << logPath << L"\n";
				}
			}
			else {
				if (result.mediumChanged) {
					disc = DiscInfo{};
					hasTOC = false;
				}
				if (!g_interrupt.IsInterrupted()) Console::Error("BLER scan failed.\n");
				dispatchStatus = 1;
			}
			break;
		}

			  // ── 8. Disc rot detection ───────────────────────────────────
		case 8: {
			int speed = copier.SelectScanSpeed();
			DiscRotAnalysis result;
			if (copier.RunDiscRotScan(disc, result, speed, /*deferAdvice=*/true)) {
                std::filesystem::path path;
                std::string comparison;
                if (Diagnostics::SaveDiagnostic(workDir,false,result.history,
                    [&](const auto& file){return copier.SaveDiscRotLog(result,file.wstring());},path,comparison,&result.advice)) {
                    std::cout<<comparison;
                    std::wcout<<L"Disc rot report saved to: "<<path.wstring()<<L"\n";
                } else MenuOutcome::ReportSaveFailed(dispatchStatus, "Disc rot scan completed, but its report could not be saved.\n");
                result.advice.Print(std::cout, "  ");
			}
			else {
				Console::Error("Disc rot scan failed.\n");
				dispatchStatus = 1;
			}
			break;
		}

			  // ── 9. Generate surface map ─────────────────────────────────
		case 9: {
			int speed = copier.SelectScanSpeed();
			auto mapFile = std::filesystem::path(workDir) / L"surface_map.csv";
			if (!copier.GenerateSurfaceMap(disc, mapFile.wstring(), speed, finalMap)) dispatchStatus = 1;
			break;
		}

			  // ── 10. Multi-pass verification ─────────────────────────────
		case 10: {
            bool modeOk=false;
            const int selection=GetMenuChoice("Multi-Pass Verification",
                "1. Quick - sample audio and track boundaries\n"
                "2. Adaptive - expand around problems (recommended)\n"
                "3. Full - every audio sector on every pass, temporary disk space required",
                1,3,2,&modeOk);
            if (!modeOk) {dispatchStatus=2;break;}
            const auto mode=static_cast<MultiPassMode>(selection-1);
			std::cout << "\n=== Multi-Pass Verification ===\n";
			std::cout << "Select number of passes (2-10, recommended: 3): ";
			bool passesOk = false;
			int passes = GetMenuChoice("Multi-Pass Verification",
				"Read passes per selected audio sector. Odd counts reduce ties.\n\n"
				"Enter a value from 2 to 10 (recommended: 3).",
				2, 10, 3, &passesOk);
			if (!passesOk) { Console::Info("Verification cancelled.\n"); dispatchStatus = 2; break; }
			std::vector<MultiPassResult> results;
			MultiPassSummary summary;
			const bool complete = copier.RunMultiPassVerification(disc, results, passes,
				copier.SelectScanSpeed(), mode, &summary, workDir);
			dispatchStatus = MenuOutcome::Diagnostic(complete, summary.saveFailed);
			break;
		}

			  // ── 11. Compare disc CRCs (original vs. copy) ──────────────
		case 11: {
			bool hasAudio = false;
			for (const auto& t : disc.tracks) { if (t.isAudio) { hasAudio = true; break; } }
			if (!hasAudio) {
				Console::Warning("No audio tracks found on this disc.\n");
				dispatchStatus = 1;
				break;
			}

			Console::Heading("\n=== Compare Disc CRCs (Original vs. Copy) ===\n");
			Console::Info("Reads both discs and compares track CRCs.\n");
			Console::Info("Make sure the ORIGINAL disc is currently inserted.\n\n");

			int speed = copier.SelectSpeed();

			// ── Read original disc ─────────────────────────────────────
			Console::Info("Step 1/2: Reading original disc...\n");
			DiscInfo originalDisc = disc;
			originalDisc.rawSectors.clear();
			originalDisc.selectedSession = 0;
			originalDisc.enableCacheDefeat = false;
			originalDisc.pregapMode = PregapMode::Skip;
			originalDisc.enableC2Detection = false;
			originalDisc.includeSubchannel = false;

			// Reset endLBAs to canonical TOC boundaries (nextTrack.startLBA - 1)
			// so CRC windows match the copy disc, which has no pregap trimming.
			for (size_t i = 0; i + 1 < originalDisc.tracks.size(); i++) {
				originalDisc.tracks[i].endLBA = originalDisc.tracks[i + 1].startLBA - 1;
			}

			ProgressIndicator origProgress(40);
			origProgress.SetLabel("  Original");
			origProgress.Start();

			bool origOk = copier.ReadDiscBurst(originalDisc, [&origProgress](int cur, int tot) {
				origProgress.Update(cur, tot);
				}, speed);

			origProgress.Finish(origOk);

			if (!origOk) {
				Console::Error("Failed to read original disc.\n");
				dispatchStatus = 1;
				break;
			}

			// Keep probe sectors for offset detection before freeing
			std::vector<std::vector<BYTE>> origProbe;
			{
				size_t total = originalDisc.rawSectors.size();
				size_t probeSize = std::min<size_t>(100, total);
				size_t midStart = (total > probeSize) ? (total - probeSize) / 2 : 0;
				origProbe.assign(originalDisc.rawSectors.begin() + midStart,
					originalDisc.rawSectors.begin() + midStart + probeSize);
			}

			// Compute original CRCs, then free the bulk data
			std::vector<std::pair<int, uint32_t>> originalCRCs;
			for (int i = 0; i < static_cast<int>(originalDisc.tracks.size()); i++) {
				if (originalDisc.tracks[i].isAudio) {
					originalCRCs.push_back({
						originalDisc.tracks[i].trackNumber,
						copier.CalculateTrackCRC(originalDisc, i)
						});
				}
			}
			originalDisc.rawSectors.clear();
			originalDisc.rawSectors.shrink_to_fit();

			Console::Success("Original disc read complete.\n\n");

			// ── Swap discs ─────────────────────────────────────────────
			copier.Eject();
			GuiInput::WaitForKey("Please insert the COPIED disc, then click OK.");

			// Ejecting invalidates the cached source TOC even when the user cancels
			// at the swap prompt. Do this before any early exit, but avoid a needless
			// close/reopen when cancellation is already pending.
			disc = DiscInfo{};
			hasTOC = false;
			if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
				Console::Warning("\n*** Cancelled by user ***\n");
				dispatchStatus = 1;
				break;
			}

			if (isPioneer && !strictPureRead.Restore()) {
				Console::Error("Failed to restore the previous Pioneer PureRead state "
					"before reopening the drive. Comparison aborted.\n");
				dispatchStatus = 1;
				break;
			}
			copier.Close();
			Sleep(3000);

			if (!copier.Open(audioDrive)) {
				Console::Error("Failed to reopen drive.\n");
				dispatchStatus = 1;
				break;
			}
			if (isPioneer && !strictPureRead.Reapply()) {
				Console::Warning("Pioneer PureRead Perfect did not re-engage after the "
					"disc swap; copied-disc read will continue without it.\n");
			}
			else if (isPioneer) {
				Console::Success("Pioneer PureRead Perfect confirmed for copied-disc read.\n");
			}

			DiscInfo copyDisc;
			bool copyTOC = false;
			for (int attempt = 0; attempt < 10; attempt++) {
				if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
					Console::Warning("\n*** Cancelled by user ***\n");
					break;
				}
				if (copier.ReadTOC(copyDisc, true)) {  // skip pregap scan for CRC compare
					copyTOC = true;
					break;
				}
				Console::Info("Waiting for disc to become ready...\n");
				Sleep(2000);
			}

			if (!copyTOC) {
				Console::Error("Failed to read TOC of copied disc.\n");
				dispatchStatus = 1;
				break;
			}

			// Validate the copy's own TOC against the original
			// (don't overwrite — the copy may have different LBA boundaries)
			bool matchingTrackLayout =
				originalDisc.tracks.size() == copyDisc.tracks.size();
			if (matchingTrackLayout) {
				for (size_t i = 0; i < originalDisc.tracks.size(); ++i) {
					const auto& originalTrack = originalDisc.tracks[i];
					const auto& copyTrack = copyDisc.tracks[i];
					if (originalTrack.trackNumber != copyTrack.trackNumber ||
						originalTrack.isAudio != copyTrack.isAudio) {
						matchingTrackLayout = false;
						break;
					}
				}
			}
			if (!matchingTrackLayout) {
				Console::Error("Original and copied-disc track layouts differ; "
					"an identity result would be invalid. Comparison aborted.\n");
				disc = copyDisc;
				hasTOC = true;
				dispatchStatus = 1;
				break;
			}

			copyDisc.pregapMode = PregapMode::Skip;
			copyDisc.enableC2Detection = false;
			copyDisc.enableCacheDefeat = false;
			copyDisc.includeSubchannel = false;

			ProgressIndicator copyProgress(40);
			copyProgress.SetLabel("  Copy");
			copyProgress.Start();

			bool copyOk = copier.ReadDiscBurst(copyDisc, [&copyProgress](int cur, int tot) {
				copyProgress.Update(cur, tot);
				}, speed);

			copyProgress.Finish(copyOk);

			if (!copyOk) {
				Console::Error("Failed to read copied disc.\n");
				dispatchStatus = 1;
				break;
			}

			Console::Success("Copied disc read complete.\n");

			// ── Detect and compensate for write offset ─────────────────
			int detectedOffset = 0;
			if (!origProbe.empty() && !copyDisc.rawSectors.empty()) {
				// Build a matching mid-disc probe from the copy
				size_t total = copyDisc.rawSectors.size();
				size_t probeSize = std::min<size_t>(100, total);
				size_t midStart = (total > probeSize) ? (total - probeSize) / 2 : 0;
				std::vector<std::vector<BYTE>> copyProbe(
					copyDisc.rawSectors.begin() + midStart,
					copyDisc.rawSectors.begin() + midStart + probeSize);
				detectedOffset = copier.DetectSampleOffset(origProbe, copyProbe);
			}
			origProbe.clear();

			if (detectedOffset != 0) {
				Console::Info("\nWrite offset detected: ");
				std::cout << detectedOffset << " samples ("
					<< (detectedOffset * 4) << " bytes)\n";
				Console::Info("Compensating before CRC comparison...\n\n");
				copier.ApplySampleOffset(copyDisc.rawSectors, detectedOffset);
			}
			else {
				Console::Info("\nNo write offset detected (discs appear sample-aligned).\n\n");
			}

			// ── Compute copy CRCs (from offset-compensated data) ───────
			std::vector<std::pair<int, uint32_t>> copyCRCs;
			for (int i = 0; i < static_cast<int>(copyDisc.tracks.size()); i++) {
				if (copyDisc.tracks[i].isAudio) {
					copyCRCs.push_back({
						copyDisc.tracks[i].trackNumber,
						copier.CalculateTrackCRC(copyDisc, i)
						});
				}
			}
			copyDisc.rawSectors.clear();
			copyDisc.rawSectors.shrink_to_fit();

			// ── Compare ────────────────────────────────────────────────
			if (!copier.CompareDiscCRCs(originalCRCs, copyCRCs)) {
				dispatchStatus = 1;
			}

			disc = copyDisc;
			hasTOC = true;
			break;
		}

			   // ════════════════════════════════════════════════════════════
			   //  Disc Information
			   // ════════════════════════════════════════════════════════════

			   // ── 12. Audio content analysis ─────────────────────────────
		case 12: {
			// The minimum-speed probe itself changes the drive setting. Let the
			// analyzer save it before requesting 1x and reporting the readback.
			AudioAnalysisResult result;
			if (!copier.AnalyzeAudioContent(disc, result)) dispatchStatus = 1;
			if (!g_interrupt.IsInterrupted() && result.sampledSectors && disc.mediaIdentity &&
				copier.GetDriveRef().ReadMediaIdentity()==disc.mediaIdentity) {
				auto advice=result.readFailures ? DiscAdvice::CheckAudio :
					result.recoveredWindows ? DiscAdvice::CheckRetries :
					DiscAdvice::Recommendation{};
				advice.detail="Audio content analysis sampled "+std::to_string(result.analyzedSectors)+
					" sectors. Silence, clipping and DC offset alone cannot establish disc damage.";
				advice.Print(std::cout);
			}
			break;
		}

			   // ── 13. Disc fingerprint ──────────────────────────────────
		case 13: {
			DiscFingerprint fingerprint;
			if (copier.GenerateDiscFingerprint(disc, fingerprint)) {
				// Computing the fingerprint can take time with cached audio. Confirm
				// the source again before printing results or overwriting the file.
				if (g_interrupt.IsInterrupted()) { dispatchStatus = 2; break; }
				const auto current = copier.GetDriveRef().ReadMediaIdentity();
				if (g_interrupt.IsInterrupted()) { dispatchStatus = 2; break; }
				if (disc.mediaIdentity != current) {
					disc = {};
					hasTOC = false;
					Console::Error("Could not confirm the source disc. Fingerprint discarded. Rescan the disc.\n");
					dispatchStatus = 1;
					break;
				}
				copier.PrintDiscFingerprint(fingerprint);
				std::wstring fpPath = workDir + L"\\disc_fingerprint.txt";
				if (copier.SaveDiscFingerprint(fingerprint, fpPath)) {
					Console::Success("Fingerprint saved to: ");
					std::wcout << fpPath << L"\n";
				}
				else {
					MenuOutcome::ReportSaveFailed(dispatchStatus, "Fingerprint generated, but its report could not be saved.\n");
					Console::Info("Requested path: ");
					std::wcout << fpPath << L"\n";
				}
			}
			else {
				Console::Error("Failed to generate disc fingerprint.\n");
				dispatchStatus = 1;
			}
			break;
		}

			   // ── 14. Lead area check ───────────────────────────────────
		case 14: {
			int speed = copier.SelectScanSpeed();
			dispatchStatus = MenuOutcome::LeadArea(copier.CheckLeadAreas(disc, speed));
			break;
		}

			   // ── 15. Subchannel integrity check ────────────────────────
		case 15: {
			int speed = copier.SelectScanSpeed();
			int errorCount = 0;
			Console::Info("\nChecking subchannel integrity...\n");
			bool logSaveFailed = false;
			const bool complete = copier.VerifySubchannelIntegrity(disc, errorCount, speed, &logSaveFailed);
			dispatchStatus = MenuOutcome::Diagnostic(complete, logSaveFailed);
			if (!complete)
				Console::Error("Subchannel integrity scan incomplete or cancelled; see coverage above.\n");
			break;
		}

			   // ── 18. Verify subchannel burn status ─────────────────────
		case 16: {
			int speed = copier.SelectScanSpeed();
			bool accepted = false;
			const int mode = GetMenuChoice("Verify Subchannel Burn Status",
				"1. Quick scan of sample windows across audio tracks\n"
				"2. Full scan of every audio sector and known pregap\n\n"
				"Only a full scan can verify a complete match to an original SUB file.",
				1, 2, 1, &accepted);
			if (!accepted) { dispatchStatus = 2; break; }
			const int compare = GuiInput::PromptYesNoCancel("Compare original subchannels",
				"Compare the original raw readback against a .SUB file?\n\n"
				"Select Yes for a whole-disc raw P-W file starting at LBA 0.\n"
				"Select No to check Q integrity and subchannel content alone.");
			if (compare < 0) { dispatchStatus = 2; break; }
			std::wstring source;
			if (compare) {
				source = GuiInput::PromptForFile(L"Select original raw P-W subchannels", L"Subchannel files", L"*.sub");
				if (source.empty()) { dispatchStatus = 2; break; }
			}
			SubchannelBurnResult burnResult;
			bool logSaveFailed = false;
			copier.VerifySubchannelBurnStatus(disc, burnResult, speed, mode == 2,
				source, &logSaveFailed);
			dispatchStatus = MenuOutcome::SubchannelBurn(burnResult, logSaveFailed);
			break;
		}

			   // ── 17. Copy-protection check ─────────────────────────────
		case 17: {
			bool warnings = false;
			if (!RunProtectionCheck(copier, disc, workDir, -1, &warnings)) dispatchStatus = 1;
			else if (warnings) dispatchStatus = MenuOutcome::CompletedWithWarnings;
			if (disc.tracks.empty()) hasTOC = false;
			break;
		}

			   // ════════════════════════════════════════════════════════════
			   //  Drive Diagnostics
			   // ════════════════════════════════════════════════════════════

		// Button 20 uses a private TOC and restores PureRead before saving.
		case 18:
			disc = {};
			hasTOC = false;
			dispatchStatus = copier.RunDriveCapabilities();
			break;

			   // ── 19. Drive offset detection ────────────────────────────
		case 19: {
			OffsetDetectionResult offsetResult;
			Console::Info("\nDetecting drive read offset...\n");

			if (copier.DetectDriveOffset(offsetResult)) {
				Console::Success("Offset detected: ");
				std::cout << offsetResult.offset << " samples";
				std::cout << " (confidence: " << offsetResult.confidence << "%)\n";
				std::cout << "Method: " << offsetResult.details << "\n";
			}
			else {
				Console::Warning("Could not auto-detect offset.\n");
				Console::Info("Recommendation: Use a test disc or lookup at accuraterip.com/driveoffsets.htm\n");
				dispatchStatus = 1;
			}
			break;
		}

			   // ── 20. C2 validation test ────────────────────────────────
		case 20: {
			if (!copier.ValidateC2Accuracy(disc).Completed()) dispatchStatus = 1;
			break;
		}

			   // ── 21. Speed comparison test ─────────────────────────────
		case 21: {
			std::vector<SpeedComparisonResult> results;
			SpeedComparisonSummary summary;
			if (!copier.RunSpeedComparisonTest(disc, results, &summary)) dispatchStatus = 1;
			if (summary.Complete() || summary.status==SpeedComparisonSummary::Status::Incomplete) {
				const bool pointers=std::any_of(results.begin(),results.end(),[](const auto& row) {
					return row.lowSpeedC2>0 || row.highSpeedC2>0;
				});
				auto advice=!summary.Complete() ? DiscAdvice::CheckMeasurement :
					pointers ? DiscAdvice::CheckC2 : summary.warning ? DiscAdvice::Test(
						"Speed comparison encountered a read or probe warning.",
						"Repeat at a stable speed and verify the audio independently.") : DiscAdvice::Clean;
				advice.detail="Speed comparison uses sampled positions. Compare at stable speeds before judging the disc.";
				advice.Print(std::cout);
			}
			break;
		}

			   // ── 22. Seek time analysis ────────────────────────────────
		case 22: {
			std::vector<SeekTimeResult> results;
			Console::Info("\nRunning seek time analysis...\n");
			if (copier.RunSeekTimeAnalysis(disc, results)) {
				Console::Success("Seek time analysis complete.\n");
			}
			else {
				if (!g_interrupt.IsInterrupted()) Console::Warning("Seek time analysis incomplete.\n");
				dispatchStatus = 1;
			}
			break;
		}

		// Button 25 uses a fresh hardware selection without a disc scan.
		case 23: {
			disc = {};
			hasTOC = false;
			ChipsetInfo chipsetInfo;
			const auto session = copier.GetDriveRef().OpenSession();
			const bool identified = copier.DetectChipset(chipsetInfo);
			if (g_interrupt.IsInterrupted()) {
				dispatchStatus = 2;
			}
			else if (identified && copier.GetDriveRef().IsOpen() &&
			         copier.GetDriveRef().OpenSession() == session) {
				copier.PrintChipsetInfo(chipsetInfo);
			}
			else {
				Console::Error("Could not verify the optical drive identity. Select the drive again.\n");
				dispatchStatus = 1;
			}
			break;
		}

			   // ── 24. Disc balance check ────────────────────────────────
		case 24: {
			int balanceScore = 0;
			Console::Info("\nDisc Balance  |  Full scan  |  Up to 40x\n");
			std::string balanceReport;
            Diagnostics::History history;
            const bool scored=copier.CheckDiscBalance(disc,balanceScore,&balanceReport,&history);
            if (!scored) {
                if (disc.tracks.empty()) hasTOC=false;
                Console::Warning("Balance check incomplete or cancelled. No valid score is available.\n");
                dispatchStatus=1;
            }
            if (!balanceReport.empty() && !g_interrupt.IsInterrupted()) {
                std::filesystem::path path;
                std::string comparison;
                if (Diagnostics::SaveDiagnostic(workDir,true,history,[&](const auto& file) {
                        std::ofstream out(file,std::ios::binary);
                        out<<BuildInfo::Current().log<<balanceReport;
                        out.close();
                        return bool(out);
                    },path,comparison)) {
                    std::cout<<comparison;
                    std::wcout<<L"Disc balance report saved to: "<<path.wstring()<<L"\n";
                } else MenuOutcome::ReportSaveFailed(dispatchStatus, "Could not save the disc balance report.\n");
            }
            break;
        }

			   // ════════════════════════════════════════════════════════════
			   //  Utility
			   // ════════════════════════════════════════════════════════════

			   // ── 25. Rescan disc ───────────────────────────────────────
		case 25: {
			Console::Info("\nScanning drives...\n");
			wchar_t newAudioDrive = 0;
			std::vector<wchar_t> newAudioDrives;
			std::vector<wchar_t> newCdDrives = ScanDrives(newAudioDrives);
			if (g_interrupt.IsInterrupted()) { dispatchStatus = 2; break; }

			if (newCdDrives.empty()) {
				Console::Error("No CD/DVD drives found!\n");
				dispatchStatus = 1;
				break;
			}

			if (newAudioDrives.size() == 1) {
				newAudioDrive = newAudioDrives[0];
			}
			else if (newAudioDrives.size() > 1) {
				newAudioDrive = SelectAudioDrive(newAudioDrives);
				if (!newAudioDrive) {
					Console::Info("Disc rescan cancelled.\n");
					dispatchStatus = 1;
					break;
				}
			}

			if (!newAudioDrive) {
				newAudioDrive = WaitForDisc(newCdDrives, 0);
				if (!newAudioDrive) {
					Console::Error("No disc selected.\n");
					dispatchStatus = 1;
					break;
				}
			}

			if (g_interrupt.IsInterrupted()) { dispatchStatus = 2; break; }
			const bool driveChanged = newAudioDrive != audioDrive;
			const wchar_t originalDrive = audioDrive;
			// Always cycle the handle. A same-drive disc replacement can leave the
			// device/driver cache serving the previous TOC on the existing handle.
			copier.Close();
			if (!copier.Open(newAudioDrive)) {
				Console::Error("Failed to open selected drive\n");
				if (!originalDrive || !copier.Open(originalDrive)) {
					Console::Error("Failed to reopen original drive\n");
					return 1;
				}
				audioDrive = originalDrive;
				disc = DiscInfo{};
				hasTOC = false;
				dispatchStatus = 1;
				break;
			}
			audioDrive = newAudioDrive;

			PrintDriveIdentity(audioDrive,
				driveChanged ? "Switched to drive" : "Using drive");
			Console::Info("Rescanning disc...\n");
			const auto mediaBeforeScan = copier.GetDriveRef().ReadMediaIdentity();
			disc = DiscInfo{};
			hasTOC = !g_interrupt.IsInterrupted() && copier.ReadTOC(disc);
			if (g_interrupt.IsInterrupted()) { hasTOC = false; disc = {}; dispatchStatus = 2; break; }
			bool didTOCScan = false;

			if (!hasTOC) {
				Console::Warning("No TOC found.\n");
				Console::Info("Attempting TOC-less disc scan from LBA 0...\n");
				hasTOC = copier.ScanDiscWithoutTOC(disc);
				didTOCScan = hasTOC;
				if (!hasTOC) {
					Console::Warning("Disc scan failed. Disc-dependent features will be unavailable.\n");
					dispatchStatus = 1;
					break;
				}
			}

			// Bad TOC — rescan ONLY if ReadTOC was the source
			// AND the LBAs could not be recovered from Full TOC data.
			if (hasTOC && disc.tocRepaired && !disc.tocLBAsRecovered && !didTOCScan) {
				Console::Warning("TOC had out-of-range entries that were clamped.\n");
				Console::Info("Re-scanning disc without TOC for accurate boundaries...\n");
				DiscInfo rescanned;
				if (copier.ScanDiscWithoutTOC(rescanned)) {
					disc = rescanned;
				}
				else {
					Console::Warning("TOC-less scan failed - using clamped TOC instead.\n");
				}
			}

			if (hasTOC) {
				if (!g_interrupt.IsInterrupted()) copier.ReadCDText(disc);
				if (!g_interrupt.IsInterrupted()) copier.ReadISRC(disc);
				if (!g_interrupt.IsInterrupted()) copier.ReadMCN(disc);
				if (!g_interrupt.IsInterrupted()) AccurateRip::Lookup(disc, disc.accurateRipPressings);
				if (g_interrupt.IsInterrupted()) { hasTOC = false; disc = {}; dispatchStatus = 2; break; }
				if (!CommitScanIdentity(disc, mediaBeforeScan, copier.GetDriveRef().ReadMediaIdentity())) {
					disc = DiscInfo{};
					hasTOC = false;
					dispatchStatus = 1;
					Console::Error("The media changed or became unavailable during the scan.\n");
					break;
				}
				if (disc.mediaIdentity && disc.pregapAdvice && !DiscAdvice::ConsoleSummary::InBatch()) {
					const auto targets=PlayerCompatibility::Inspect(disc).checkTracks;
					if (!targets.empty()) {
						const int choice=GuiInput::PromptYesNoCancel("Check recovered track starts",
							"Repeat raw Q reads at flagged boundaries?\n\n"
							"Yes compares two raw Q passes with the scan, without changing track timing. "
							"No keeps the scan. Cancel stops this operation.",true);
						if (choice<0) { hasTOC=false; disc={}; dispatchStatus=2; break; }
						auto& drive=copier.GetDriveRef();
						const auto same=[&]{return !g_interrupt.IsInterrupted() && drive.IsOpen() &&
							drive.ReadMediaIdentity()==disc.mediaIdentity;};
						std::optional<BoundaryRescan::Result> report;
						// The disc may have changed during the prompt, including
						// when the user declined the additional reads.
						if (choice && same()) {
							ScopedDriveSpeed speed(drive,4);
							report=BoundaryRescan::Run(drive,disc,targets,same,[] {return g_interrupt.IsInterrupted();});
						}
						if ((choice && !report) || !same()) {
							hasTOC=false; disc={}; dispatchStatus=g_interrupt.IsInterrupted() ? 2 : 1;
							Console::Warning("Boundary check interrupted or media identity lost. Results discarded.\n");
							break;
						}
						if (report) {
							disc.pregapAdvice->detail=report->text;
							if (report->conflict) {
								disc.pregapAdvice->Consider(DiscAdvice::CheckQ);
								disc.pregapAdvice->timingWarning=true;
								const auto& conflicts=report->conflictingTracks;
								for (auto& track:disc.tracks)
									track.probeHistory.focusedConflict=std::find(conflicts.begin(),conflicts.end(),
										track.trackNumber)!=conflicts.end();
							}
						}
					}
				}
				PrintDiscInfo(disc);
				Console::Success("Disc rescan complete.\n");
			}
			break;
		}

			   // ── 26. Check for updates ─────────────────────────────────
		case 26: {
			if (!CheckForUpdates(APP_VERSION)) dispatchStatus = 1;
			break;
		}

			   // ── 27. Help ──────────────────────────────────────────────
		case 27:
			PrintHelpMenu();
			break;

			// ── 28. Pioneer CD Check ────────────────────────────────
		case 28:
			if (!RunPioneerCdCheck(copier, disc)) dispatchStatus = 1;
			break;

		// Button 31 validates audio and device identity before any speed request.
		case JitterMenuOperation:
			dispatchStatus = copier.RunJitterWorkflow(disc,hasTOC,workDir,MoveFileExW,[] {
				const int choice=GuiInput::PromptYesNoCancel("CL9P beta estimates",
					"Include a beta estimate after each CD second?\n\n"
					"Yes measures jitter and beta. No measures jitter only. Cancel stops the scan.\n"
					"Both modes read one CD second at a time and can take longer than playback.\n"
					"On CD-R, OptiScan can recheck a missing beta estimate once, up to five times per scan.\n\n"
					"Beta temporarily changes undocumented measurement controls. OptiScan checks "
					"restoration after every snapshot. A failed cleanup may require a drive power cycle.",true);
				return choice==1 ? Cl9pBetaCadence::PerSecond : Cl9pBetaCadence::Off;
			});
			break;

		// Button 33 owns its speed, drive identity and CSV publication.
		case FeTeMenuOperation:
			dispatchStatus = copier.RunFeTeWorkflow(disc,hasTOC,workDir);
			break;

			// ── 30. Recovery rip (drive-independent) ────────────────
			// Stable op id 30; surfaced as GUI button 5 (Ripping section) via
			// ButtonToMenuChoice. Rebuilds hard sectors from cross-read
			// consensus instead of trusting the drive's C2.
		case 30:
			if (!RunRecoveryRipWorkflow(copier, disc, workDir)) dispatchStatus = 1;
            else { disc = DiscInfo{}; hasTOC = false; }
			break;

		case 31:
			dispatchStatus = CdRwErase::RunMenu(copier, disc, audioDrive, hasTOC);
			break;

		default:
			Console::Warning("Unknown option.\n");
			dispatchStatus = 1;
			break;
		}
	}

	bool settingsRestored = true;
	if (isPioneer && pioneerPolicy == PioneerMenuReadPolicy::StrictContent &&
		!strictPureRead.Restore()) {
		Console::Error("Failed to restore the previous Pioneer PureRead state.\n");
		settingsRestored = false;
	}
	if (isPioneer && pioneerPolicy == PioneerMenuReadPolicy::RawMeasurement &&
		!rawMeasurementPureRead.Restore()) {
		Console::Error("Failed to restore the previous Pioneer PureRead state "
			"after the diagnostic.\n");
		settingsRestored = false;
	}

	return MenuOutcome::Finish(dispatchStatus, settingsRestored, g_interrupt.IsInterrupted(), choice);
}
