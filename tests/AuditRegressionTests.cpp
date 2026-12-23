#define NOMINMAX
#include "../ArtifactTransaction.h"
#include "../WorkflowChecks.h"
#include "../BatchPrescan.h"
#include "../ImageSource.h"
#include "../TrackFileOutput.h"
#include "../NumericInput.h"
#include "../OpticalDrive.h"
#include "../MainMenu.h"
#include "../GuiWorker.h"
#include "../Recording.h"
#include "../InterruptHandler.h"
#include <atomic>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <map>

// These tests never open a drive. The only ScsiDrive entry referenced by the
// file-output tests is destruction of the default, unopened OpticalDrive.
void ScsiDrive::Close() {}

namespace {
int failed = 0;
void Check(bool value, const char* name) {
    std::cout << (value ? "[PASS] " : "[FAIL] ") << name << "\n";
    if (!value) ++failed;
}
void Put(const std::filesystem::path& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary); file << text;
}
std::string Get(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}
}

int RunAuditRegressionTests() {
    {
        constexpr int warning = MenuOutcome::LeadArea(OpticalDrive::LeadAreaResult::CompletedWithWarnings);
        Check(CompletionOutcome(warning, true) == 2 && !HasRecordedDisc(warning),
              "Cancellation takes precedence over an optional overread warning");
        for (int stop : {1, 2, 3, 4, 5, 99}) {
            const int result = MenuOutcome::AfterStep(warning, stop);
            Check(result == stop && !MenuOutcome::Completed(result),
                  "A terminal step after a warning stops the batch with its own outcome");
        }
    }
    {
        BatchPrescan batch;
        wchar_t drive = L'D';
        bool hasTOC = true;
        DiscInfo disc;
        std::optional<MediaIdentity> inserted = MediaIdentity{1,0};
        int scans = 0;
        auto query = [&] { return inserted; };
        auto refresh = [&] {
            ++scans;
            hasTOC = ScanWithMediaIdentity(disc, query, [&] {
                disc = DiscInfo{};
                TrackInfo track; track.startLBA = 123; disc.tracks.push_back(track);
                return true;
            }) == SourceScanResult::Ready;
            return hasTOC;
        };
        auto prepare = [&](bool fresh = false) {
            return batch.Prepare(fresh, drive, hasTOC, disc.mediaIdentity, query, refresh);
        };
        Check(prepare() && scans == 1, "Batch establishes a new shared prescan");
        Check(disc.mediaIdentity && disc.mediaIdentity->changeCount == 0,
            "Zero media-change count is a valid identity");
        batch.FinishStep(14, drive, hasTOC, MenuOutcome::Completed(MenuOutcome::CompletedWithWarnings));
        Check(prepare() && scans == 1, "An option 16 warning preserves the unchanged-disc prescan for option 17");
        batch.FinishStep(15, drive, hasTOC, true);
        Check(prepare() && scans == 1, "Further read-only steps retain the shared prescan");
        batch.FinishStep(27, drive, hasTOC, true);
        Check(prepare() && scans == 1, "Help does not invalidate an unchanged disc");

        inserted = MediaIdentity{1,1}; // Replacement disc is already ready.
        Check(prepare() && scans == 2, "Ready replacement disc in the same drive forces refresh");
        Check(disc.mediaIdentity == inserted, "Replacement disc receives its own scan identity");
        inserted = MediaIdentity{2,1}; // Same counter, newly opened drive handle.
        Check(prepare() && scans == 3, "Reopened drive cannot reuse an old open-session identity");
        drive = L'E';
        Check(prepare() && scans == 4, "Different drive letter requires a fresh source scan");
        hasTOC = false;
        Check(prepare() && scans == 5, "Invalid TOC cannot be reused despite matching media identity");
        for (int operation : {1,3,4,11,30,31,33}) {
            const int before = scans;
            batch.FinishStep(operation, drive, hasTOC, true);
            Check(prepare() && scans == before + 1,
                "Disc-changing operation still invalidates batch preparation");
        }

        // Exercise the actual sequence: explicit scan first, then finish its
        // dispatcher step, then prepare a diagnostic using the recovered data.
        Check(refresh(), "Explicit option 27 rescan completes");
        disc.tracks[0].startLBA = 777; // Represents the recovered TOC-less layout.
        disc.tocRepaired = true;
        const int afterExplicitScan = scans;
        batch.FinishStep(25, drive, hasTOC, true);
        Check(prepare() && scans == afterExplicitScan,
            "Option 27 then 17 does not scan twice");
        Check(disc.tocRepaired && disc.tracks[0].startLBA == 777,
            "Recovered TOC-less layout survives into the next batch step");
        batch.FinishStep(25, drive, hasTOC, false);
        Check(prepare() && scans == afterExplicitScan + 1,
            "Failed or cancelled explicit rescan is not reusable");

        inserted.reset();
        const int beforeUnavailable = scans;
        Check(prepare() && scans == beforeUnavailable + 1 && !disc.mediaIdentity,
            "Missing media counter uses a fresh scan without certifying a cache");
        Check(prepare() && scans == beforeUnavailable + 2,
            "Repeated unavailable identity never falls back to readiness-only reuse");
        inserted = MediaIdentity{2,2};
        Check(prepare() && scans == beforeUnavailable + 3 && disc.mediaIdentity == inserted,
            "Identity becoming available later requires a newly identified scan");

        Check(!batch.Prepare(false, drive, hasTOC, disc.mediaIdentity,
                [] { return std::optional<MediaIdentity>{}; }, [] { return false; }),
            "Failed media refresh prevents the next operation");
        const int beforeRecovery = scans;
        Check(prepare() && scans == beforeRecovery + 1,
            "Failed preparation invalidates the previous batch cache");

        const int beforeFresh = scans;
        BatchPrescan newlyOpened;
        Check(newlyOpened.Prepare(true, drive, hasTOC, disc.mediaIdentity, query, refresh)
                && scans == beforeFresh,
            "Fresh drive-open scan is reused by the first operation");
        inserted = MediaIdentity{2,3};
        Check(newlyOpened.Prepare(true, drive, hasTOC, disc.mediaIdentity, query, refresh)
                && scans == beforeFresh + 1,
            "Disc changed after a fresh scan is detected before dispatch");
        BatchPrescan infoFirst;
        infoFirst.RecordFreshScan(drive);
        infoFirst.FinishStep(18, drive, hasTOC, true);
        Check(infoFirst.Prepare(false, drive, hasTOC, disc.mediaIdentity, query, refresh)
                && scans == beforeFresh + 1,
            "Initial drive-information scan is shared with later diagnostics");
        BatchPrescan nextBatch;
        Check(nextBatch.Prepare(false, drive, hasTOC, disc.mediaIdentity, query, refresh)
                && scans == beforeFresh + 2,
            "A new batch cannot reuse the previous batch's preparation");
        hasTOC = false;
        Check(!newlyOpened.Prepare(true, drive, hasTOC, disc.mediaIdentity, query, refresh),
            "Fresh flag cannot certify missing disc data");
    }
    {
        DiscInfo disc;
        const std::optional<MediaIdentity> first = MediaIdentity{10,5};
        const std::optional<MediaIdentity> changed = MediaIdentity{10,6};
        Check(CommitScanIdentity(disc, first, first) && disc.mediaIdentity == first,
            "Unchanged media across scan receives a reusable identity");
        Check(!CommitScanIdentity(disc, first, changed) && !disc.mediaIdentity,
            "Media swap during scan rejects its cached result");
        Check(!CommitScanIdentity(disc, first, std::nullopt) && !disc.mediaIdentity,
            "Media disappearance during scan rejects its cached result");
        Check(!CommitScanIdentity(disc, std::nullopt, first) && !disc.mediaIdentity,
            "An after-scan counter alone requires a fresh scan");
        Check(CommitScanIdentity(disc, std::nullopt, std::nullopt) && !disc.mediaIdentity,
            "Unsupported counter permits immediate scan use but not later reuse");
        disc.mediaIdentity = first;
        Check(ScanWithMediaIdentity(disc, [&] { return first; }, [&] {
                disc.mediaIdentity = first; disc.tocRepaired = true; return false;
            }) == SourceScanResult::ReadFailed && !disc.mediaIdentity && !disc.tocRepaired,
            "Failed scan cannot retain an inherited identity or stale TOC flags");
        int queries = 0;
        Check(ScanWithMediaIdentity(disc, [&] { return ++queries == 1 ? first : changed; },
                [&] { disc.tracks.emplace_back(); return true; }) == SourceScanResult::IdentityChanged &&
                !disc.mediaIdentity && disc.tracks.empty(),
            "Scan wrapper rejects and clears media that changed during the scan callback");
        Check(ScanWithMediaIdentity(disc, [&] { return first; }, [&] {
                disc = DiscInfo{}; return true;
            }) == SourceScanResult::Ready && disc.mediaIdentity == first,
            "Scan wrapper binds identity after replacing the disc object");
    }
    {
        int parsed = 99;
        Check(!ParseBoundedInteger(L"erase", 1, 3, parsed) && parsed == 99,
            "Malformed numeric input cannot select the default action");
        Check(!ParseBoundedInteger(L"2xyz", 1, 3, parsed), "Numeric input rejects trailing junk");
        Check(!ParseBoundedInteger(L"4", 1, 3, parsed), "Out-of-range input is rejected instead of clamped");
        Check(!ParseBoundedInteger(L"99999999999999999", 1, 3, parsed), "Numeric overflow is rejected");
        Check(!ParseBoundedInteger(L"", 1, 3, parsed), "Empty numeric input is rejected");
        Check(ParseBoundedInteger(L"  -667 \t", -10000, 10000, parsed) && parsed == -667,
            "Valid signed offsets retain their exact value");
        Check(ParseBoundedInteger(L"0", -4, 4, parsed) && parsed == 0,
            "Zero remains valid for numeric settings that allow it");
    }
    const auto temp = std::filesystem::temp_directory_path() /
        (L"OptiScanAuditTests-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    std::filesystem::create_directory(temp);
    {
        std::istringstream source("ABCDEFGHIJKL");
        char batch[4]{};
        Check(WorkflowChecks::RewindWriteSource(source, 1, 4), "Write batch positioned at destination coordinate");
        source.read(batch, 4);
        Check(std::string(batch, 4) == "EFGH", "Pending write payload is the expected source sector");
        // A not-ready timeout consumed the payload without committing it.
        Check(WorkflowChecks::RewindWriteSource(source, 1, 4), "Failed write can restore the pending source cursor");
        source.read(batch, 4);
        Check(std::string(batch, 4) == "EFGH", "Retry repeats identical data instead of consuming the next batch");
        source.setstate(std::ios::failbit);
        Check(WorkflowChecks::RewindWriteSource(source, 2, 4), "Retry resets stale stream failure state");
    }
    {
        const auto base = temp / L"previous";
        const auto bin = temp / L"previous.bin", cue = temp / L"previous.cue";
        Put(bin, "original-bin"); Put(cue, "original-cue");
        {
            ArtifactTransaction transaction(base);
            Put(transaction.Stage(bin), "new-bin");
            transaction.Stage(cue); // failure before the CUE was created
            Check(!transaction.Commit(), "Incomplete staged set cannot replace previous artifacts");
        }
        Check(Get(bin) == "original-bin" && Get(cue) == "original-cue", "Failed staging preserves existing BIN and CUE");
        {
            ArtifactTransaction transaction(base);
            Put(transaction.Stage(bin), "new-bin"); Put(transaction.Stage(cue), "new-cue");
            HANDLE lock = CreateFileW(cue.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            Check(lock != INVALID_HANDLE_VALUE, "Locked destination fault is established");
            Check(!transaction.Commit(), "Publication fails when a later destination is locked");
            if (lock != INVALID_HANDLE_VALUE) CloseHandle(lock);
        }
        Check(Get(bin) == "original-bin" && Get(cue) == "original-cue", "Failed multi-file publication rolls back already replaced files");
        {
            const auto companion = temp / L"previous_subchannel.cue";
            ArtifactTransaction transaction(base);
            Put(transaction.Stage(bin), "new-bin");
            Put(transaction.Stage(cue), "new-cue");
            Put(transaction.Stage(companion, [](const std::filesystem::path& path) {
                return Get(path) == "generated";
            }), "generated");
            Put(companion, "custom"); // Appeared after the initial ownership check.
            Check(!transaction.Commit() && Get(companion) == "custom" && Get(bin) == "original-bin" &&
                Get(cue) == "original-cue", "A late companion collision restores the previous artifact set");
        }
        {
            ArtifactTransaction transaction(base);
            Put(transaction.Stage(bin), "new-bin"); Put(transaction.Stage(cue), "new-cue");
            Check(transaction.Commit(), "Complete artifact set can be published");
        }
        Check(Get(bin) == "new-bin" && Get(cue) == "new-cue", "Successful publication replaces the complete set");

        OpticalDrive drive;
        DiscInfo disc;
        TrackInfo track{}; track.trackNumber = 1; track.isAudio = true;
        track.startLBA = track.pregapLBA = track.endLBA = 0;
        disc.tracks.push_back(track); disc.leadOutLBA = 1;
        disc.pregapMode = PregapMode::Include;
        disc.includeSubchannel = false;
        Check(!drive.SaveToFile(disc, base.wstring()), "Actual SaveToFile rejects a missing source sector");
        Check(Get(bin) == "new-bin" && Get(cue) == "new-cue", "Actual SaveToFile failure preserves existing output files");
        disc.rawSectors.emplace_back(static_cast<size_t>(AUDIO_SECTOR_SIZE), static_cast<BYTE>(0x12));
        Check(drive.SaveToFile(disc, base.wstring()), "Actual SaveToFile publishes a complete image");
        Check(Get(bin).size() == AUDIO_SECTOR_SIZE && Get(cue).find("previous.bin") != std::string::npos,
            "Staged CUE references final image name, not the temporary staging file");
    }
    {
        Put(temp / L"album.bin", "audio"); Put(temp / L"unrelated.bin", "other");
        Put(temp / L"album.cue", "FILE \"album.bin\" BINARY\n  TRACK 01 AUDIO\n    INDEX 01 00:00:00\n");
        std::wstring image; std::string error;
        Check(ResolveCueImage((temp / L"album.cue").wstring(), image, error) &&
            std::filesystem::equivalent(image, temp / L"album.bin"), "CUE FILE reference selects its own image in an ambiguous folder");
        const auto nested = temp / L"Disc" / L"Audio.bin";
        std::filesystem::create_directory(nested.parent_path());
        Put(nested, "intended");
        Put(temp / L"nested.cue", "FILE \"Disc\\Audio.bin\" BINARY\n");
        const auto resolves = [&](const auto& target) {
            return ResolveCueImage((temp / L"nested.cue").wstring(), image, error) &&
                std::filesystem::equivalent(image, target);
        };
        Check(resolves(nested), "Quoted CUE preserves a Windows path separator");
        Put(temp / L"DiscAudio.bin", "wrong");
        Check(resolves(nested), "Adjacent file with a flattened name cannot replace the intended BIN");
        const auto unicode = temp / L"Disc" / L"Audio \u03a9.bin";
        Put(unicode, "unicode");
        for (auto path : {unicode, unicode.lexically_relative(temp)}) {
            const auto u8 = path.u8string();
            std::string name(u8.begin(),u8.end());
            Put(temp / L"nested.cue", "FILE \"" + name + "\" BINARY\n");
            Check(resolves(unicode), "Absolute and relative UTF-8 image names support spaces");
        }
        Put(temp / L"nested.cue", "FILE \"Disc/Audio.bin\" BINARY\n");
        Check(resolves(nested), "Forward slash CUE path still resolves");
        Put(temp / L"bad.cue", "FILE \"album.bin\" BINARY\nFILE \"unrelated.bin\" BINARY\n");
        Check(!ResolveCueImage((temp / L"bad.cue").wstring(), image, error), "Image writer rejects multi-file CUE input");
        Put(temp / L"bad.cue", "FILE \"absent.bin\" BINARY\n");
        Check(!ResolveCueImage((temp / L"bad.cue").wstring(), image, error), "Missing referenced image fails before media preparation");
        Put(temp / L"bad.cue", "FILE \"album.bin\" WAVE\n");
        Check(!ResolveCueImage((temp / L"bad.cue").wstring(), image, error), "Audio-file CUE cannot be silently treated as raw binary sectors");
    }
    {
        const auto base = (temp / L"track").wstring();
        const auto wav = temp / L"track.wav", flac = temp / L"track.flac";
        Put(wav, "previous-wav"); Put(flac, "previous-flac");
        std::wstring actual; bool fallback = false, cancelled = false;
        auto stop = [&] { return cancelled; };
        auto write = [&](const std::wstring& path) { Put(path, "new-pcm"); return true; };
        auto encode = [&](const std::wstring&, const std::wstring& path) { Put(path, "new-flac"); return true; };
        auto failWrite = [&](const std::wstring& path) { Put(path, "partial"); return false; };
        auto publish = [&](bool compress, auto writer, auto encoder) {
            ArtifactTransaction album{std::filesystem::path(base), stop};
            std::wstring staged;
            actual.clear();
            if (!StageTrackArtifact(album, base, compress, writer,
                [&](const auto& input, const auto& output, auto&) { return encoder(input, output); },
                [&](const auto& path, bool compressed, auto&) {
                    return Get(path) == (compressed ? "new-flac" : "new-pcm");
                }, staged, fallback) || !album.Commit()) return false;
            actual = (temp / std::filesystem::path(staged).filename()).wstring();
            return true;
        };
        Check(!publish(false, failWrite, encode),
            "Failed track write cannot publish partial WAV output");
        Check(Get(wav) == "previous-wav" && Get(flac) == "previous-flac" && actual.empty(),
            "Track write failure preserves previous WAV and FLAC");
        auto failEncode = [&](const std::wstring&, const std::wstring& path) { Put(path, "partial-flac"); return false; };
        Check(publish(true, write, failEncode) && fallback && actual == wav.wstring(),
            "Failed FLAC conversion publishes its complete WAV fallback");
        Check(Get(wav) == "new-pcm" && Get(flac) == "previous-flac",
            "FLAC fallback does not overwrite a previous FLAC with partial encoded data");
        Check(publish(true, write, encode) && !fallback && actual == flac.wstring(),
            "Successful FLAC conversion publishes the encoded file");
        Check(Get(wav) == "new-pcm" && Get(flac) == "new-flac",
            "Successful FLAC publication preserves the unrelated existing WAV");
        auto cancelEncode = [&](const std::wstring&, const std::wstring& path) {
            Put(path, "cancelled-output"); cancelled = true; return true;
        };
        Check(!publish(true, write, cancelEncode),
            "Cancellation after encoding prevents publication");
        Check(Get(wav) == "new-pcm" && Get(flac) == "new-flac" && actual.empty(),
            "Cancelled encoding preserves both previous output files");
        cancelled = false;
        for (const char* invalid : {"", "corrupt"}) {
            auto broken = [&](const std::wstring&, const std::wstring& path) {
                Put(path, invalid); return true;
            };
            Check(publish(true, write, broken) && fallback && actual == wav.wstring() &&
                Get(flac) == "new-flac", "Invalid FLAC with successful exit preserves WAV and prior FLAC");
        }
        auto missing = [](const auto&, const auto&) { return true; };
        Check(publish(true, write, missing) && fallback && actual == wav.wstring(),
            "Missing FLAC after successful exit uses verified WAV fallback");
        auto corruptWav = [&](const std::wstring& path) { Put(path, "changed"); return true; };
        Check(!publish(false, corruptWav, encode) && Get(wav) == "new-pcm",
            "Wrong saved PCM cannot be published as the selected rip");
    }
    {
        int commands = 0;
        g_interrupt.SetInterrupted(true);
        Check(!WorkflowChecks::RunMediaAction([&] { ++commands; return true; }) && commands == 0,
            "Already-cancelled media action issues no destructive command");
        g_interrupt.SetInterrupted(false);
        Check(WorkflowChecks::RunMediaAction([&] { ++commands; return true; }) && commands == 1,
            "Uncancelled media action executes normally");
        WorkflowChecks::RunMediaAction([&] { ++commands; g_interrupt.SetInterrupted(true); return false; });
        Check(!WorkflowChecks::RunMediaAction([&] { ++commands; return true; }) && commands == 2,
            "Cancellation during an attempt prevents its recovery command");
        g_interrupt.SetInterrupted(false);
    }
    Check(!WorkflowChecks::MediaStateKnown(false, 0xFF, 0), "Transport failure is not confirmed media presence");
    Check(!WorkflowChecks::MediaStateKnown(false, 0, 0), "Failed command with no sense is not confirmed media presence");
    Check(WorkflowChecks::MediaStateKnown(false, 2, 0x3A), "Explicit medium-not-present remains a known state");
    Check(WorkflowChecks::MediaStateKnown(true, 0, 0), "Successful readiness is a known media state");
    Check(!WorkflowChecks::HasUniqueQuorum(std::map<int,int>{{0,2},{1,2}}, 2),
        "Competing quorum-sized byte values remain unconfirmed");
    Check(WorkflowChecks::HasUniqueQuorum(std::map<int,int>{{0,3},{1,2}}, 2),
        "A unique quorum winner may be confirmed");
    Check(!WorkflowChecks::HasUniqueQuorum(std::map<int,int>{{0,1}}, 2),
        "A unique value below quorum remains unconfirmed");
    BYTE information[4]{0, 2, 0x0E, 0};
    Check(WorkflowChecks::DiscSessionComplete(information, sizeof(information)), "Closed disc and last session confirm finalization");
    information[2] = 0;
    Check(!WorkflowChecks::DiscSessionComplete(information, sizeof(information)), "Blank but ready disc does not confirm finalization");
    information[2] = 0x05;
    Check(!WorkflowChecks::DiscSessionComplete(information, sizeof(information)), "Incomplete session cannot be reported finalized");
    {
        const auto start = std::chrono::steady_clock::now();
        WorkflowChecks::ScanProgressWatch watch(start);
        Check(!watch.Stalled(0, false, start), "Empty startup response starts a bounded progress window");
        Check(watch.Stalled(0, false, start + std::chrono::seconds(30)), "Repeated empty startup responses time out after 30 seconds");
        Check(!watch.Stalled(75, false, start + std::chrono::seconds(31)), "Forward movement resets stall deadline");
        Check(watch.Stalled(0, false, start + std::chrono::seconds(61)), "Backward or alternating positions cannot reset the stall deadline");
        Check(!watch.Stalled(75, true, start + std::chrono::seconds(62)), "Completed scans do not report a false stall");
    }
    {
        std::atomic<int> outcome{-1}; std::atomic<uint64_t> notified{0};
        Check(GuiWorker::RunAsync([] { throw std::runtime_error("expected regression-test exception"); },
            [&](uint64_t id, int status) { notified = id; outcome = status; }), "Exception test worker starts");
        Check(GuiWorker::WaitAndJoin(5000) && outcome == 1 && notified == GuiWorker::CurrentJobId(),
            "Worker exception delivers failure and the matching job identity");
        const uint64_t previous = notified;
        std::atomic<bool> entered{false};
        Check(GuiWorker::RunAsync([&] {
            entered = true;
            while (!g_interrupt.IsInterrupted()) Sleep(1);
            GuiWorker::SetOutcome(0);
        }, [&](uint64_t id, int status) { notified = id; outcome = status; }), "Cancellation test worker starts");
        Check(!GuiWorker::RunAsync([] {}), "Second workflow cannot overlap an active job");
        GuiWorker::RequestCancel();
        Check(GuiWorker::WaitAndJoin(5000) && outcome == 2 && notified > previous,
            "Cancellation overrides a normal return and preserves generation ordering");
        for (auto recorded : {Recording::Differences, Recording::Inconclusive}) {
            const int expected = RecordingOutcome(recorded);
            Check(GuiWorker::RunAsync([expected] {
                GuiWorker::RequestCancel();
                GuiWorker::SetOutcome(CompletionOutcome(expected, true));
            }, [&](uint64_t, int status) { outcome = status; }) &&
                GuiWorker::WaitAndJoin(5000) && outcome == expected && HasRecordedDisc(outcome),
                "Interrupt during readback preserves recorded status through worker completion");
        }
        g_interrupt.SetInterrupted(false);
    }
    std::filesystem::remove_all(temp);
    return failed;
}
