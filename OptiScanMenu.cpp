// GUI menu routing and batch execution. The worker and tests use this same entry point.
#include "OptiScanWorkflowHost.h"
#include "OptiScanUi.h"
#include "BatchPrescan.h"
#include "ConsoleFormat.h"
#include "Accessibility.h"
#include "DiscAdvice.h"
#include "PlayerCompatibility.h"
#include "ListeningChecklist.h"
#include "Drive.h"
#include "FileUtils.h"
#include "GuiWorker.h"
#include "GuiSink.h"
#include "InterruptHandler.h"
#include "MainMenu.h"
#include <algorithm>
#include <charconv>
#include <exception>
#include <new>
#include <string_view>

extern const LPCWSTR CommandLabels[COMMAND_BUTTON_COUNT] =
{
    L"1. Copy disc *",
    L"2. Rip tracks (WAV/FLAC) *",
    L"3. Write disc (.bin/.cue/.sub files)",
    L"4. Write tracks to disc using current disc's pregaps *",
    L"5. Write disc from CUE sheet + audio files",
    L"6. Recovery rip (drive-independent) *",
    L"7. Quality scan (hardware error graphs) *",
    L"8. C2 error scan *",
    L"9. BLER scan (detailed) *",
    L"10. Disc rot detection *",
    L"11. Generate surface map *",
    L"12. Multi-pass verification *",
    L"13. Compare disc CRCs (original vs. copy) *",
    L"14. Audio content analysis *",
    L"15. Disc fingerprint (CDDB/MusicBrainz/AccurateRip IDs) *",
    L"16. Lead area check *",
    L"17. Subchannel integrity check *",
    L"18. Verify subchannel burn status *",
    L"19. Copy-protection check *",
    L"20. Drive capabilities & characterization",
    L"21. Drive offset detection *",
    L"22. C2 validation test *",
    L"23. Speed comparison test *",
    L"24. Seek time analysis *",
    L"25. Chipset identification",
    L"26. Disc balance check *",
    L"27. Rescan disc",
    L"28. Check for updates",
    L"29. Help (test descriptions)",
    L"30. Pioneer CD Check (audio quality) *",
    L"31. Jitter / beta scan (LiteOn) *",
    L"32. Erase CD-RW (rewritable)",
    L"33. FE/TE servo scan (LiteOn) *",
    L"34. Check CD against AccurateRip *",
    L"35. Batch run (multiple operations)",
    L"36. Clear info box",
    L"37. Exit"
};

// Write Disc (option 3) burns from .bin/.cue/.sub files on disk — it does not
// need an audio CD in the drive, so it should skip EnsureDriveOpen's 30-second
// "wait for audio disc" path when no audio CD is present.
bool ButtonNeedsAudioDisc(int btnIndex) {
    if (InspectionForOperation(ButtonToMenuChoice(btnIndex)) != DriveInspection::None) return false;
    // Button index 2 == menu choice 3 == Write Disc.
    // Buttons that don't touch the drive at all (handled by ButtonNeedsDrive)
    // also don't need an audio disc.
    if (btnIndex == 2) return false;
    // Button index 4 == op id 33 == Write disc from CUE sheet. Its whole point
    // is that no source disc is involved, so waiting for one would be absurd.
    if (btnIndex == 4) return false;
    if (btnIndex == 27 || btnIndex == 28) return false;  // Check updates / Help
    if (btnIndex == 31) return false;                    // Erase CD-RW (any RW disc, may be full)
    return true;
}

// Check-for-updates (menu 26) and Help (menu 27) don't touch the drive at all
// — they just hit the network / print text. Skip EnsureDriveOpen entirely so
// the user isn't forced to insert a disc to read the help screen.
bool ButtonNeedsDrive(int btnIndex) {
    // Button index 27 == Check for updates (op id 26).
    // Button index 28 == Help (op id 27).
    return btnIndex != 27 && btnIndex != 28;
}

// Check-for-updates (menu 26) and Help (menu 27) are quick, drive-free
// operations — there's no need to grey out the rest of the menu while they
// run. The worker's IsRunning() guard still prevents overlapping workflows.
bool ButtonDisablesMenu(int btnIndex) {
    return btnIndex != 27 && btnIndex != 28;  // Check updates / Help
}

// A trailing "*" in CommandLabels[] marks a workflow that depends on the source
// disc — its TOC, its pregaps, or its surface. Those must re-offer the drive
// selector and re-read the disc before running; without it they operate on
// whatever disc was last scanned, in whatever drive it was last seen in, and
// quietly report results for the wrong disc.
//
// This is derived from the label rather than listed separately on purpose. It
// used to be a hand-maintained parallel array of button indices, and every
// workflow added after it was written — Pioneer CD Check, the LiteOn jitter and
// FE/TE scans, the fingerprint and lead-area checks — was missed, so none of
// them ever refreshed the disc. One source of truth can't drift.
bool ButtonNeedsPrescan(int btnIndex) {
    if (btnIndex < 0 || btnIndex >= COMMAND_BUTTON_COUNT) return false;

    std::wstring_view label(CommandLabels[btnIndex]);
    while (!label.empty() && label.back() == L' ')
        label.remove_suffix(1);
    return !label.empty() && label.back() == L'*';
}

// Map the displayed button index to the stable dispatcher ID.
int ButtonToMenuChoice(int btnIndex) {
    if (btnIndex >= 0 && btnIndex <= 3) return btnIndex + 1;  // Copy/Rip/Write/WriteTracks → 1..4
    if (btnIndex == 4) return 33;                             // Write disc from CUE → op id 33
    if (btnIndex == 5) return 30;                             // Recovery rip → op id 30
    if (btnIndex >= 6 && btnIndex <= 30) return btnIndex - 1; // shifted display, original op id
    if (btnIndex == 31) return 31;                            // Erase CD-RW → op id 31
    if (btnIndex == 32) return 32;                            // FE/TE servo scan → op id 32
    if (btnIndex == kAccurateRipButtonIndex) return 34;       // AccurateRip check → op id 34
    return -1;                                                // Batch/Clear/Exit
}

// Validate the entire queue before opening a drive. A stray digit inside a
// name, decimal or range must never select a write or erase operation.
std::vector<int> ParseBatchChoices(const std::string& input, std::string* error) {
    if (error) error->clear();
    std::vector<int> choices;
    std::string invalid;
    const std::string_view list(input);
    constexpr auto spaces = " \t\r\n\f\v";
    const auto first = list.find_first_not_of(spaces);
    bool afterComma = false;
    size_t pos = 0;
    while ((pos = list.find_first_not_of(spaces, pos)) != list.npos) {
        if (list[pos] == ',') {
            if (afterComma || pos == first) {
                if (error) *error = "A menu number is missing before a comma.";
                return {};
            }
            afterComma = true;
            ++pos;
            continue;
        }
        afterComma = false;
        const auto end = list.find_first_of(", \t\r\n\f\v", pos);
        const auto token = list.substr(pos, end - pos);
        int value = 0;
        const auto last = token.data() + token.size();
        const auto parsed = std::from_chars(token.data(), last, value);
        if (parsed.ec != std::errc{} || parsed.ptr != last || value < 1 || value > kBatchButtonIndex) {
            if (invalid.size() < 120) {
                if (!invalid.empty()) invalid += ", ";
                invalid += token.substr(0, 40);
                if (token.size() > 40) invalid += "...";
            }
        } else if (std::find(choices.begin(), choices.end(), value) == choices.end()) {
            choices.push_back(value);
        }
        pos += token.size();
    }
    if (!invalid.empty() || afterComma || choices.empty()) {
        if (error) *error = !invalid.empty() ? "Invalid menu numbers: " + invalid :
            afterComma ? "A menu number is missing after the last comma." : "Enter at least one menu number.";
        return {};
    }
    return choices;
}
// Keep each batch result visibly separate, including its name and outcome.
// AppendInfoText shares the stream's FIFO and accessible output mirror.
static void AppendBatchBoundary(size_t step, size_t total, int choice,
                                const wchar_t* outcome = nullptr)
{
    if (choice < 1 || choice > kBatchButtonIndex) return;
    std::wstring label = CommandLabels[choice - 1];
    const size_t last = label.find_last_not_of(L" *");
    if (last != std::wstring::npos) label.resize(last + 1);
    const std::wstring rule(64, L'\x2550');
    std::wstring text = L"\r\n\r\n" + rule + L"\r\n";
    text += outcome ? L"END OF BATCH STEP " : L"BATCH STEP ";
    text += std::to_wstring(step) + L" OF " + std::to_wstring(total) + L"\r\n";
    text += label + L"\r\n";
    if (outcome) text += L"Status: " + std::wstring(outcome) + L"\r\n";
    text += rule + L"\r\n\r\n";
    AppendInfoText(hInfoEdit, text.c_str());
}

// The caller owns cache invalidation on all preparation failures, including
// cancellation and a media change after metadata was read.
static bool PrepareBatchStep(HWND owner, int index, int op, BatchPrescan& prescan) {
    if (g_interrupt.IsInterrupted()) return false;
    if (OwnsDriveSelection(op)) {
        if (g_workDir.empty()) g_workDir = GetWorkingDirectory();
        return !g_interrupt.IsInterrupted();
    }
    if (!ButtonNeedsDrive(index)) return true;

    bool fresh = false;
    const bool audio = ButtonNeedsAudioDisc(index);
    if (!EnsureDriveOpen(owner, &fresh, audio, audio, op) ||
        g_interrupt.IsInterrupted()) return false;

    // Menu 33 always picks a drive afresh. Only a recorded disc has a TOC
    // to cache. Never refresh a blank by switching to another audio source.
    if (op == FeTeMenuOperation && !g_hasTOC) return fresh;
    if (ButtonNeedsPrescan(index)) {
        // The model lookup opens another handle. Do it before validation, but
        // only print the line if this scan survives. Refresh announces its own drive.
        std::string announcement;
        if (!fresh && prescan.HasScanFor(g_audioDrive) && g_hasTOC && g_disc.mediaIdentity) {
            announcement = DriveIdentityLine(g_audioDrive);
            if (g_interrupt.IsInterrupted()) return false;
        }
        bool refreshedTOC = false;
        const bool prepared = prescan.Prepare(fresh, g_audioDrive, g_hasTOC, g_disc.mediaIdentity,
            [] { return g_interrupt.IsInterrupted()
                ? std::optional<MediaIdentity>{}
                : g_copier.GetDriveRef().ReadMediaIdentity(); },
            [&] {
                // Menu 33 already opened the user's selection and certified its TOC.
                // Losing that identity must not redirect this step to another disc.
                if (op == FeTeMenuOperation) {
                    if (!g_interrupt.IsInterrupted())
                        Console::Error("The selected servo disc changed or became unavailable. Reselect it and retry.\n");
                    return false;
                }
                if (g_interrupt.IsInterrupted() || !ReselectSourceDriveIfMultiple() ||
                    g_interrupt.IsInterrupted() || !RefreshDisc()) return false;
                refreshedTOC = g_hasTOC;
                if (!refreshedTOC && !g_interrupt.IsInterrupted())
                    Console::Error("Could not obtain a current table of contents. Check the source disc and rescan.\n");
                return refreshedTOC;
            });
        if (g_interrupt.IsInterrupted()) return false;
        if (!prepared) {
            if (refreshedTOC)
                Console::Error("Could not confirm the source disc after refresh. The disc changed or its identity is unavailable.\n");
            return false;
        }
        if (audio && std::none_of(g_disc.tracks.begin(), g_disc.tracks.end(),
                                  [](const auto& track) { return track.isAudio; })) {
            Console::Error("The selected disc has no audio tracks. Insert an audio CD and retry.\n");
            return false;
        }
        if (!refreshedTOC && !announcement.empty()) Console::Info(announcement.c_str());
    } else if (!fresh) {
        PrintDriveIdentity(g_audioDrive);
    }
    return !g_interrupt.IsInterrupted();
}

// Keep the numbered text list in the report, exported sheet and accessible
// output. The GUI alone adds a compact, colour- and shape-coded strip.
static void DrawStereoTracks(const PlayerCompatibility::TrackMap& map) {
    using namespace Console;
    for (auto row=map.begin(); row!=map.end();) {
        auto next=row;
        std::cout << "  ";
        for (int col=0; next!=map.end() && col<12; ++next, ++col) {
            if (next->second.test) {
                SetColorRGB(Theme::BgR>150 ? 173 : 255, Theme::BgR>150 ? 78 : 163, 32);
                std::cout << "███";
            } else {
                SetColorRGB(Theme::DimR, Theme::DimG, Theme::DimB);
                std::cout << "───";
            }
            std::cout << ' ';
        }
        Reset();
        std::cout << "\n  ";
        for (; row!=next; ++row)
            std::cout << (row->first<10 ? " " : "") << row->first << "  ";
        std::cout << '\n';
    }
}

static void ShowPlayback(const PlayerCompatibility::Layout& layout, int operation, bool completed,
                         const std::optional<DiscAdvice::Recommendation>& scan,
                         const std::optional<DiscAdvice::Recommendation>& source) {
    auto starts=layout.starts;
    if (scan) starts.Merge(scan->starts);
    const auto tracks=starts.Tracks();
    const auto map=layout.ListeningMap(tracks,starts);
    size_t afterTracks=0;
    const auto report=PlayerCompatibility::Report(layout,operation,completed,scan,&afterTracks);
    const std::string_view text=report;
    std::cout << text.substr(0,afterTracks);
    if (!map.empty() && !Accessibility::IsEnabled()) DrawStereoTracks(map);
    std::cout << text.substr(afterTracks) << std::flush;
    const bool readback=operation==3 || operation==4 || operation==33;
    // A recorded disc with confirmed differences returns a non-success
    // status. Its observed starts still belong on a recorded-copy sheet.
    if ((!completed && !(readback && scan && scan->action!=DiscAdvice::Action::None)) ||
        g_interrupt.IsInterrupted()) return;
    if (tracks.empty()) return;
    auto decision=scan.value_or(DiscAdvice::Recommendation{});
    if (source) decision.Consider(*source);
    decision.starts={};
    std::ostringstream saved;
    decision.Print(saved);
    saved << report;
    const auto a=PlayerCompatibility::Assess(layout,operation,completed,scan);
    const bool recording=readback || (scan && scan->recordable) || layout.priorBurnMismatch;
    ListeningChecklist::Save(g_workDir.empty() ? GetWorkingDirectory() : g_workDir, saved.str(), tracks, map,
        recording,a,a.copy==PlayerCompatibility::Copy::OriginalImage || (readback && a.replace));
}

// Group completed observations by validated medium, even if a later
// operation ejects it. Never feed this display-only recap into the next step.
struct BatchFindings {
    struct Entry {
        std::optional<MediaIdentity> id;
        int firstStep;
        bool recording;
        DiscAdvice::Recommendation finding;
    };
    std::vector<Entry> entries;
    int step=0;
    void Add(std::optional<MediaIdentity> id, bool recording, DiscAdvice::Recommendation finding) {
        for (auto& e:entries)
            if (id && !recording && e.id==id && !e.recording) {
                e.finding.Consider(finding);
                return;
            }
        entries.push_back({id,step,recording,std::move(finding)});
    }
    void Print() const {
        if (entries.empty()) return;
        std::ostringstream out;
        out << "\n=== Batch listening summary ===\n";
        for (const auto& e:entries) {
            out << (e.recording ? "Recorded copy" : "Source") << " (step " << e.firstStep << ") - ";
            const auto& f=e.finding;
            if (f.evidence==DiscAdvice::Evidence::BurnLayout) out << "Validate the original image before replacing the recording.";
            else if (f.action==DiscAdvice::Action::Replace) out << (e.recording ?
                "Verify the source before replacing this recording." : "Prioritize secure recovery and independent verification.");
            else if (f.action==DiscAdvice::Action::Test) out << "Further checks pending. " << f.reason;
            else if (!f.starts.items.empty()) out << "Check recovered starts on the stereo.";
            else out << "See individual scan coverage.";
            out << '\n';
            f.starts.PrintMissing(out,"  ");
            const auto tracks=f.starts.Tracks();
            if (!tracks.empty()) {
                out << "  Outstanding stereo checks:";
                for (int track:tracks) out << " " << track;
                out << '\n';
            }
        }
        std::cout << out.str() << std::flush;
    }
};

// Both GUI buttons and batch steps enter here after validating the source.
int DispatchWithAdvice(DiscAdvice::ConsoleSummary& advice, int operation, bool prescanned,
                       std::shared_ptr<const SurfaceMapPlot>* finalMap, BatchFindings* batch) {
    auto pregap = prescanned && g_hasTOC ? g_disc.pregapAdvice : std::nullopt;
    auto layout = pregap ? PlayerCompatibility::Inspect(g_disc) : PlayerCompatibility::Layout{};
    const auto source = g_disc.mediaIdentity;
    // Copy, write using the source layout, and compare original vs copy.
    // The source warning belongs before the timing is used or the disc changes.
    if (pregap && (operation == 1 || operation == 4 || operation == 11)) {
        auto finding=*pregap;
        if (layout.priorBurnMismatch)
            finding.Consider(DiscAdvice::BurnMismatch.For(DiscAdvice::Evidence::BurnLayout));
        if (layout.priorReadRisk)
            finding.Consider(DiscAdvice::Replace("Earlier checks found serious read problems on this source."));
        const bool warn=finding.action!=DiscAdvice::Action::None || !layout.checkTracks.empty();
        if (warn && operation==4)
            std::cout << "Do not reuse suspect timing for Write tracks until independently checked.\n";
        if (warn && operation==11)
            std::cout << "Original comparison disc: this finding applies to the original. A CRC difference cannot identify which disc is wrong.\n";
        DiscAdvice::ConsoleSummary::PrintSource(finding);
        if (layout.audio && (operation==1 || warn)) ShowPlayback(layout,0,true,{},finding);
        if (batch && warn) {
            finding.starts=layout.starts;
            batch->Add(source,false,finding);
        }
        pregap.reset();
        layout = {};
    }

    const int status = DispatchMenuChoice(g_copier, g_disc, g_workDir, g_audioDrive,
                                          g_hasTOC, operation, finalMap);
    const int step = MenuOutcome::StepOutcome(operation, status, g_interrupt.IsInterrupted());
    const bool completed = MenuOutcome::Completed(step);
    if (operation == 25 && completed && g_hasTOC) {
        // A successful TOC-less recovery or clamped TOC bypasses the normal
        // audio pregap report. Never present those boundaries as verified.
        if (!g_disc.pregapAdvice && std::any_of(g_disc.tracks.begin(), g_disc.tracks.end(),
                [](const auto& track) { return track.isAudio; }))
            g_disc.pregapAdvice = DiscAdvice::CheckLayout;
        pregap = g_disc.pregapAdvice;
        layout = PlayerCompatibility::Inspect(g_disc);
    }
    if (!completed && step != 2 && pregap) {
        // A diagnostic may be unsupported even after a valid source scan.
        // Preserve the warning only if we can still identify the scanned disc.
        if ((!advice.Scan() && pregap->action == DiscAdvice::Action::None && layout.checkTracks.empty()) ||
            !source || !g_hasTOC || g_disc.mediaIdentity != source ||
            !g_copier.GetDriveRef().IsOpen() || g_copier.GetDriveRef().ReadMediaIdentity() != source)
            pregap.reset();
    }
    const bool cancelled = MenuOutcome::StepOutcome(operation, status, g_interrupt.IsInterrupted()) == 2;
    // Only a completed check of the same stamped source can affect a later
    // copy. File writers and disc swaps never contribute readback findings.
    if (completed && !cancelled && pregap && source && g_hasTOC && g_disc.mediaIdentity == source &&
        advice.Scan()) {
        const auto& scan=*advice.Scan();
        g_disc.earlierStarts.Merge(scan.starts);
        if (scan.action==DiscAdvice::Action::Replace) {
            if (scan.evidence==DiscAdvice::Evidence::BurnLayout) g_disc.confirmedBurnLayoutMismatch=true;
            else g_disc.confirmedReadRisk=true;
        }
    }
    if (advice.Finish(completed, cancelled, pregap, pregap && !layout.checkTracks.empty())) {
        const auto active=pregap ? layout : PlayerCompatibility::Layout{};
        ShowPlayback(active,operation,completed,advice.Scan(),pregap);
        if (batch && (completed || HasRecordedDisc(step)) && !cancelled && !g_interrupt.IsInterrupted()) {
            auto finding=advice.Scan().value_or(DiscAdvice::Recommendation{});
            if (pregap) finding.Consider(*pregap);
            finding.starts.Merge(active.starts);
            batch->Add(pregap ? g_disc.mediaIdentity : std::nullopt,
                operation==3 || operation==4 || operation==33,finding);
        }
    }
    return status;
}

void RunMenuBatch(HWND owner, const std::string& raw) {
    std::string error;
    const auto choices = ParseBatchChoices(raw, &error);
    if (choices.empty()) {
        Console::Error((error + " No batch steps were run.\n").c_str());
        GuiWorker::SetOutcome(1);
        return;
    }

    std::string summary = "Batch will run, in order: ";
    for (size_t i = 0; i < choices.size(); ++i) {
        if (i) summary += ", ";
        summary += std::to_string(choices[i]);
    }
    Console::Info((summary + "\n").c_str());

    BatchFindings findings;
    int batchStatus = 0;
    size_t stepsRun = 0;
    BatchPrescan prescan;
    std::shared_ptr<const SurfaceMapPlot> finalMap;
    for (size_t i = 0; i < choices.size(); ++i) {
        if (g_interrupt.IsInterrupted()) {
            batchStatus = 2;
            break;
        }
        const int choice = choices[i];
        const int op = ButtonToMenuChoice(choice - 1);
        AppendBatchBoundary(i + 1, choices.size(), choice);
        bool dispatched = false;
        int step = 1;
        try {
            findings.step=int(i+1);
            DiscAdvice::ConsoleSummary advice(op == 25,true);
            ScopedBalanceRefresh balanceRefresh(g_copier.GetDriveRef(), op);
            ScopedMeasurementPrescan holdSpeed(g_copier.GetDriveRef(), op);
            if (PrepareBatchStep(owner, choice - 1, op, prescan) && !g_interrupt.IsInterrupted()) {
                dispatched = true;
                ++stepsRun;
                const int status = DispatchWithAdvice(advice, op, ButtonNeedsPrescan(choice - 1),
                    op == 9 && i + 1 == choices.size() ? &finalMap : nullptr,&findings);
                step = MenuOutcome::StepOutcome(op, status, g_interrupt.IsInterrupted());
            } else if (g_interrupt.IsInterrupted()) {
                step = 2;
            }
        } catch (const std::exception& ex) {
            std::cerr << "Batch step " << i + 1 << " failed unexpectedly: " << ex.what() << "\n";
        } catch (...) {
            std::cerr << "Batch step " << i + 1 << " failed with an unexpected exception.\n";
        }

        if (!MenuOutcome::Completed(step)) {
            g_disc = {};
            g_hasTOC = false;
        }
        g_driveOpen = g_copier.GetDriveRef().IsOpen();
        prescan.FinishStep(op, g_audioDrive, g_hasTOC, MenuOutcome::Completed(step));
        batchStatus = MenuOutcome::AfterStep(batchStatus, step);
        AppendBatchBoundary(i + 1, choices.size(), choice,
            !dispatched && step == 1 ? L"NOT RUN" : MenuOutcome::BatchLabel(step));
        if (!MenuOutcome::Completed(step)) break;
        // Stop after a published step applies at the next iteration only.
    }

    // The terminal result has been published. A later Stop must not contradict
    // the last marker or change the worker's completion notification.
    GuiWorker::SetOutcome(batchStatus, true);
    Console::Info("\n");
    if (MenuOutcome::Completed(batchStatus) || HasRecordedDisc(batchStatus)) findings.Print();
    if (MenuOutcome::Completed(batchStatus)) {
        if (batchStatus == MenuOutcome::CompletedWithWarnings)
            Console::Warning("Batch completed with warnings.\n");
        else
            Console::Success("Batch complete.\n");
    } else {
        std::string msg = std::to_string(stepsRun) + " of " + std::to_string(choices.size()) +
            " steps ran" + (stepsRun < choices.size() ? "; the rest were skipped.\n" : ".\n");
        if (batchStatus == 2)
            Console::Warning(("Batch cancelled — " + msg).c_str());
        else if (batchStatus == EraseUnconfirmed)
            Console::Warning(("Batch stopped. Erase unconfirmed, drive may still be busy. " + msg).c_str());
        else if (batchStatus == EraseCleanupFailed)
            Console::Warning(("Batch stopped. Erase verified, drive cleanup failed. " + msg).c_str());
        else if (batchStatus == RecordingUnconfirmed)
            Console::Warning(("Batch stopped. Recording submitted, finalization unconfirmed. " + msg).c_str());
        else if (HasRecordedDisc(batchStatus))
            Console::Warning(("Batch stopped after disc readback. " + msg).c_str());
        else
            Console::Error(("Batch stopped after a failed step — " + msg).c_str());
    }
    // Keep the final plot last in the UI queue. The existing map controls
    // then respect scroll position and accessibility mode as in a single scan.
    if (finalMap) {
        try {
            GuiSink::AppendSurfaceMap(std::move(finalMap));
        } catch (const std::bad_alloc&) {
            // Display is optional. The scan reports and outcome are already published.
            Console::Warning("Insufficient memory to display the disc in the console.\n");
        }
    }
}
