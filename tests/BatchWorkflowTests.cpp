// Production Batch Run, drive preparation and worker with simulated devices.
// A test must never open a drive, wait for hardware, show a dialog or use a network.
#define NOMINMAX
#include "../OptiScanWorkflowHost.h"
#include "../OptiScanUi.h"
#include "../GuiSink.h"
#include "../GuiInput.h"
#include "../GuiWorker.h"
#include "../MainMenu.h"
#include "../DiscAdvice.h"
#include "../InterruptHandler.h"
#include "../Drive.h"
#include "../DriveReadiness.h"
#include "../AccurateRip.h"
#include "../SurfaceMapPlot.h"
#include <new>
#include <sstream>
#include <stdexcept>

namespace {
struct Script {
    std::string fault;
    int scans = 0, opens = 0, picks = 0, dialogs = 0, ids = 0, reads = 0, metadata = 0;
    int starts = 0, ends = 0, maps = 0, endsAtMap = -1;
    std::wstring probes;
    int names = 0, trackQueries = 0;
    int readyChecks = 0, blankPrompts = 0, servoStatusReads = 0;
    int stopChecks = 0;
    DWORD readyTimeout = 0;
    unsigned medium = 1;
    bool dataOnly = false, wrongSource = false, writerReady = false;
    std::vector<int> operations;
    std::wstring markers;
    std::ostringstream log;
    bool Is(const char* name) const { return fault == name; }
} sim;

void Stop() { GuiWorker::RequestCancel(); }
void SimulatedWait(DWORD) { if (sim.Is("stop-wait") || sim.Is("servo-cancel-wait")) Stop(); }
int SimulatedDialog(HWND, LPCWSTR, LPCWSTR, UINT) { ++sim.dialogs; return IDOK; }
}

// Substitute only the two Win32 UI/wait calls made by the host.
#define Sleep SimulatedWait
#define MessageBoxW SimulatedDialog
#include "../OptiScanWorkflowHost.cpp"
#undef MessageBoxW
#undef Sleep

namespace Accessibility { bool IsEnabled() { return !sim.Is("player-map"); } }
HWND hInfoEdit = nullptr;
void AppendInfoText(HWND, LPCWSTR text) {
    sim.markers += text;
    if (std::wstring_view(text).find(L"END OF BATCH STEP") == std::wstring_view::npos) {
        ++sim.starts;
    } else {
        ++sim.ends;
        if (sim.Is("stop-footer")) Stop();
    }
}
void GuiSink::AppendSurfaceMap(std::shared_ptr<const SurfaceMapPlot> plot) {
    sim.endsAtMap = sim.ends;
    if (sim.Is("map-memory")) throw std::bad_alloc{};
    if (plot) ++sim.maps;
}
std::string DriveIdentityLine(wchar_t letter, const char* action) {
    if (sim.operations == std::vector<int>{15} && std::string_view(action) == "Using drive") {
        if (sim.Is("swap-announcement")) ++sim.medium;
        if (sim.Is("stop-announcement")) Stop();
    }
    if (sim.Is("stop-writer-announcement")) Stop();
    return std::string(action) + " [" + char(letter) + ":] Simulated drive\n";
}
void PrintDriveIdentity(wchar_t letter, const char* action) {
    std::cout << DriveIdentityLine(letter,action);
}
std::wstring GetWorkingDirectory() { return L"simulated"; }
bool ScsiDrive::Open(wchar_t letter) {
    ++sim.opens;
    if (sim.Is("unusable-source") && letter == L'D') return false;
    if (sim.Is("writer-open-failed") && letter == L'G') return false;
    m_driveLetter = letter;
    ++m_openSession;
    m_handle = nullptr;
    if (sim.Is("stop-writer-open") && letter == L'G') Stop();
    return true;
}
bool ScsiDrive::TestUnitReady() {
    ++sim.readyChecks;
    if (sim.Is("stop-ready")) { Stop(); return false; }
    if (sim.Is("stop-ready-success")) Stop();
    if (sim.Is("stop-blank") || sim.Is("cancel-blank")) return sim.readyChecks > 1;
    if (sim.Is("stop-retry") || sim.Is("stop-retry-success")) {
        if (sim.readyChecks == 2) Stop();
        return sim.readyChecks > 2 || (sim.readyChecks == 2 && sim.Is("stop-retry-success"));
    }
    return !sim.Is("writer-spin-up") || sim.readyChecks >= 3;
}
bool ScsiDrive::SendSCSIWithSense(void* cdb, BYTE length, void* data, DWORD bytes, BYTE* sense,
    BYTE* asc, BYTE* ascq, bool, DWORD timeout, DWORD* got) {
    if (length==10 && *static_cast<BYTE*>(cdb)==0x51 && bytes==34 && data && got) {
        ++sim.servoStatusReads;
        if (sim.Is("servo-empty-tray") || sim.Is("servo-unsupported")) {
            *got = 0;
            *sense = sim.Is("servo-empty-tray") ? 2 : 5;
            *asc = sim.Is("servo-empty-tray") ? 0x3a : 0x20;
            *ascq = 0;
            return false;
        }
        const bool attention = sim.Is("servo-attention") && sim.servoStatusReads == 1;
        if (attention || sim.Is("servo-not-ready") || sim.Is("servo-cancel-wait") ||
            (sim.Is("servo-spin-blank") && sim.servoStatusReads < 3)) {
            *got = 0;
            if (sense) *sense = attention ? 6 : 2;
            if (asc) *asc = attention ? 0x28 : 4;
            if (ascq) *ascq = attention ? 0 : 1;
            return false;
        }
        *got=bytes;
        static_cast<BYTE*>(data)[2]=(sim.Is("blank-servo") || sim.Is("servo-spin-blank") ||
                                     sim.Is("servo-attention")) ? 0 : 14;
        return true;
    }
    if (length != 6 || *static_cast<BYTE*>(cdb) != 0 || bytes)
        throw std::runtime_error("Unexpected command during writer readiness");
    sim.readyTimeout = timeout;
    *sense = 0x06;
    *asc = *ascq = 0;
    return TestUnitReady();
}
bool GuiInput::PromptForBlankDisc(wchar_t, wchar_t) {
    ++sim.blankPrompts;
    if (sim.Is("stop-blank")) Stop();
    return !sim.Is("cancel-blank");
}
void ScsiDrive::Close() { m_handle = INVALID_HANDLE_VALUE; }
void ScsiDrive::SetSpeed(int, int) {}
std::optional<MediaIdentity> ScsiDrive::ReadMediaIdentity() const {
    ++sim.ids;
    // The source was certified. Simulate removal or a new disc just before batch dispatch.
    if (g_hasTOC && m_driveLetter==L'D' && sim.Is("servo-removed")) return {};
    if (g_hasTOC && sim.Is("servo-replaced")) return MediaIdentity{m_openSession, sim.medium + 1};
    // Warm start queries once before refresh, then twice for each full scan.
    if (sim.Is("unstable-counter") && sim.ids > 1 && sim.ids % 2 == 1) return {};
    if (sim.Is("no-counter") || sim.Is("copy-no-id") || sim.Is("advice-fail-no-id") || (sim.Is("first-missing") && sim.ids == 1) ||
        (sim.Is("refresh-missing") && sim.ids == 2) ||
        (sim.Is("missing-at-dispatch") && sim.ids == 4) ||
        (sim.Is("returns-at-dispatch") && sim.ids < 3)) return {};
    return MediaIdentity{m_openSession, sim.medium};
}
bool OpticalDrive::ReadTOC(DiscInfo& disc, bool) {
    ++sim.reads;
    if (sim.Is("servo-swap-retry") && sim.reads == 1) {
        ++sim.medium;
        return false;
    }
    if (sim.Is("no-toc") || sim.Is("servo-spin-blank") || sim.Is("servo-attention") ||
        (sim.Is("spin-up") && sim.reads < 3)) return false;
    disc.tracks.resize(sim.Is("mixed") ? 2 : 1);
    disc.tracks.front().isAudio = !sim.dataOnly && !sim.Is("mixed");
    if (sim.Is("mixed")) disc.tracks.back().isAudio = true;
    disc.leadOutLBA = 10000 * sim.medium;
    if (sim.fault.starts_with("advice-") || sim.Is("cancel-advice")) {
        disc.pregapAdvice = sim.medium == 1 ? DiscAdvice::Pregap({.unverified = true}) : DiscAdvice::Clean;
        disc.tracks.front().trackNumber = 1;
        disc.tracks.front().pregapStatus = sim.medium == 1 ? PregapStatus::Unverified : PregapStatus::Verified;
    }
    if (sim.fault.starts_with("copy-")) {
        disc.tracks.front().trackNumber = 1;
        disc.tracks.front().pregapStatus = PregapStatus::Verified;
        disc.pregapAdvice = DiscAdvice::Clean;
    }
    if (sim.Is("player") || sim.Is("player-map") || sim.Is("advice-fail-recovered")) {
        disc.tracks.front().trackNumber = 1;
        disc.tracks.front().pregapStatus = PregapStatus::Reconstructed;
        if (sim.Is("player-map")) {
            for (int n=2; n<=13; ++n) {
                auto& t=disc.tracks.emplace_back();
                t.trackNumber=n;
                t.pregapStatus=PregapStatus::Verified;
                t.probeHistory.advanced=n==13;
            }
        }
        if (sim.Is("advice-fail-recovered")) {
            disc.tracks.front().pregapStatus = PregapStatus::NoGap;
            disc.tracks.front().probeHistory.advanced = true;
        }
        disc.pregapAdvice = DiscAdvice::Clean;
    }
    return true;
}
bool OpticalDrive::ReadCDText(DiscInfo&) {
    ++sim.metadata;
    if (sim.Is("stop-text")) Stop();
    if (sim.Is("unstable-disc")) ++sim.medium;
    if (sim.reads == 1 && (sim.Is("first-missing") || sim.Is("refresh-missing") ||
                           sim.Is("returns-at-dispatch") || sim.Is("change-in-text"))) ++sim.medium;
    return true;
}
bool OpticalDrive::ReadISRC(DiscInfo&) { ++sim.metadata; return true; }
bool OpticalDrive::ReadMCN(DiscInfo&) { ++sim.metadata; return true; }
bool AccurateRip::Lookup(DiscInfo&, std::vector<AccurateRipPressing>&) {
    if (sim.Is("stop-lookup")) Stop();
    return false;
}
std::vector<wchar_t> EnumerateOpticalDrives() {
    if (sim.Is("single-writer")) return {L'G'};
    return {L'D', L'G', L'J'};
}
std::vector<wchar_t> ScanDrives(std::vector<wchar_t>& audio, bool) {
    ++sim.scans;
    if (sim.Is("throw-setup")) throw std::runtime_error("simulated drive discovery failure");
    if (sim.Is("stop-scan")) Stop();
    if (sim.Is("multiple") || sim.Is("cancel-picker")) audio = {L'D', L'G'};
    else if (sim.Is("servo-removed") || sim.Is("warm-G") ||
             (sim.Is("other-drive") && sim.scans > 1)) audio = {L'G'};
    else if (!sim.dataOnly) audio = {L'D'};
    return EnumerateOpticalDrives();
}
HANDLE OpenDriveHandle(wchar_t letter) {
    sim.probes += letter;
    if (sim.Is("stop-open")) Stop();
    return CreateEventW(nullptr, FALSE, FALSE, nullptr);
}
std::string GetDriveName(HANDLE) {
    ++sim.names;
    if (sim.Is("stop-name")) Stop();
    return "Simulated drive";
}
int GetAudioTrackCount(HANDLE, int) {
    ++sim.trackQueries;
    if (sim.Is("stop-tracks")) Stop();
    return 1;
}
int GuiInput::PromptInt(const char* title, const char*, int, int, int, bool* ok) {
    ++sim.picks;
    *ok = !sim.Is("cancel-picker");
    return std::string_view(title) == "Select Writer Drive" ? 2 : 1;
}
wchar_t WaitForDisc(const std::vector<wchar_t>&, int) { return 0; }

int DispatchMenuChoice(OpticalDrive& copier, DiscInfo& disc, const std::wstring& folder,
                       wchar_t& letter, bool& hasTOC, int op, std::shared_ptr<const SurfaceMapPlot>* finalMap) {
    sim.operations.push_back(op);
    if (sim.Is("missing-copy") && op==3) {
        auto finding=DiscAdvice::BurnMismatch;
        finding.starts.MarkMissing(4);
        finding.timingWarning=finding.confirmedTimingDifference=true;
        finding.Print(std::cout);
        return 0;
    }
    if (sim.fault.starts_with("copy-")) {
        if (op == 5) DiscAdvice::Uncorrectable.Print(std::cout);
        if (op == 6) DiscAdvice::Clean.Print(std::cout);
        if (op == 16)
            DiscAdvice::BurnMismatch.For(DiscAdvice::Evidence::BurnLayout).Print(std::cout);
        if (sim.Is("copy-swap") && sim.operations.size() == 1) ++sim.medium;
        return 0;
    }
    if (sim.Is("player") || sim.Is("player-map")) {
        DiscAdvice::Clean.Print(std::cout);
        return 0;
    }
    if (op == 25 && sim.Is("player-rescan")) {
        disc = {};
        hasTOC = true;
        disc.tracks.resize(1);
        disc.tracks.front().trackNumber = 1;
        disc.tracks.front().pregapStatus = PregapStatus::CrcRecovered;
        disc.pregapAdvice = DiscAdvice::CheckQ;
        std::cout << "Disc rescan complete.\n";
        return 0;
    }
    if (op == 25 && sim.fault.starts_with("recovered-")) {
        disc = {};
        hasTOC = true;
        disc.tracks.resize(1);
        disc.tracks.front().isAudio = !sim.Is("recovered-data");
        std::cout << "Disc rescan complete.\n";
        return 0;
    }
    if (sim.fault.starts_with("advice-fail")) {
        if (sim.Is("advice-fail-swap")) ++sim.medium;
        if (sim.Is("advice-fail-invalid")) hasTOC = false;
        std::cout << "Scan unavailable.\n";
        return 1;
    }
    if (sim.fault.starts_with("advice-")) {
        std::cout << "Starting " << op << '\n';
        if (sim.Is("advice-swap") && sim.operations.size() == 1) ++sim.medium;
        if (sim.Is("advice-strong")) DiscAdvice::ReadFailures.Print(std::cout);
        else if (op == 4) DiscAdvice::BurnMismatch.Print(std::cout);
        else if (op == 5 || op == 6) DiscAdvice::Clean.Print(std::cout);
        return 0;
    }
    if (sim.Is("cancel-advice")) {
        DiscAdvice::CheckAudio.Print(std::cout);
        return 2;
    }
    if (sim.Is("advice")) {
        if (op == 5) {
            DiscAdvice::ReadFailures.Print(std::cout);
        } else {
            DiscAdvice::CheckQ.Print(sim.log);
            DiscAdvice::Clean.Print(std::cout);
        }
        std::cout << "Finished " << op << '\n';
        return 0;
    }
    if (op == FeTeMenuOperation && (sim.Is("blank-servo") || sim.Is("servo-spin-blank") ||
                                    sim.Is("servo-attention"))) {
        sim.wrongSource=hasTOC || !disc.tracks.empty();
        return 0;
    }
    if (op == 34 && sim.Is("stop-check-cleanup")) Stop();
    if (op == 27 || op == 26) return 0;
    if (op == 3 || op == 33) {
        const bool direct = folder == L"simulated" && !sim.picks && !sim.scans && !sim.opens;
        const bool ready = PrepareFileWriter(copier,letter);
        sim.writerReady = direct && ready;
        hasTOC = false;
        disc = {};
        return ready ? 0 : 1;
    }
    if (op == 15 && sim.Is("throw-step")) throw std::runtime_error("simulated operation failure");
    if (!hasTOC || disc.leadOutLBA != 10000 * sim.medium) sim.wrongSource = true;
    if (sim.operations.size() == 1 && (sim.Is("swap") || sim.Is("data-replacement") || sim.Is("other-drive"))) {
        ++sim.medium;
        sim.dataOnly = sim.Is("data-replacement");
    }
    if (op == 9) {
        auto plot = std::make_shared<SurfaceMapPlot>(std::span<const int>{}, 0, 0);
        if (finalMap) *finalMap = std::move(plot);
        else GuiSink::AppendSurfaceMap(std::move(plot));
    }
    if (op == 13 && sim.Is("save-failed")) {
        int status = 0;
        MenuOutcome::ReportSaveFailed(status, "Simulated report failure.\n");
        return status;
    }
    if ((op == 10 || op == 15 || op == 16) && sim.Is("log-failed"))
        return MenuOutcome::Diagnostic(true, true);
    return 0;
}

namespace {
int Run(std::string input, std::string fault = {}, bool warm = false) {
    sim = Script{};
    sim.fault = std::move(fault);
    g_interrupt.SetInterrupted(false);
    g_copier.Close();
    g_disc = {};
    g_workDir.clear();
    g_audioDrive = warm ? L'D' : 0;
    g_driveOpen = warm && g_copier.Open(L'D');
    sim.opens = 0;
    g_hasTOC = false;
    int result = -1;
    auto out = std::cout.rdbuf(sim.log.rdbuf());
    auto err = std::cerr.rdbuf(sim.log.rdbuf());
    const bool started = GuiWorker::RunAsync([&] { RunMenuBatch(nullptr, input); },
        [&](uint64_t, int status) { result = status; });
    if (started) while (!GuiWorker::WaitAndJoin(5000)) Stop();
    std::cout.rdbuf(out);
    std::cerr.rdbuf(err);
    g_interrupt.SetInterrupted(false);
    if (!started || result < 0 || sim.starts != sim.ends || sim.wrongSource)
        throw std::runtime_error("worker, markers or source mismatch in " + input + " " + sim.fault);
    return result;
}
int passed = 0;
int CountLinesContaining(std::string_view label) {
    std::istringstream log(sim.log.str());
    int count = 0;
    for (std::string line; std::getline(log,line); )
        if (line.find(label) != std::string::npos) ++count;
    return count;
}
void Check(bool ok, const std::string& label) {
    if (!ok) throw std::runtime_error(label + "\n" + sim.log.str());
    ++passed;
    std::cout << "[PASS] " << label << '\n';
}

void Tests() {
    constexpr auto panel = "=== Standalone CD Player Compatibility Assessment ===";
    Check(Run("7 1","copy-failure") == 0 && sim.reads == 1 && CountLinesContaining(panel) == 2 &&
          CountLinesContaining("Secure a backup now") == 2 && CountLinesContaining("Secure - Paranoid") == 2 &&
          CountLinesContaining("Pre-gap Extraction 1") == 2 && !CountLinesContaining("Pre-gap Extraction 4") &&
          !CountLinesContaining("Optional backup"),
          "Confirmed read damage follows the verified source into Copy Disc");
    Check(Run("7 8 1","copy-failure") == 0 && sim.reads == 1 &&
          CountLinesContaining("No action suggested by this scan") == 1 &&
          CountLinesContaining("Secure - Paranoid") == 3 && CountLinesContaining("An earlier scan") == 2,
          "A clean follow-up keeps its own verdict without erasing earlier damage");
    for (const auto fault : {"copy-swap", "copy-no-id"})
        Check(Run("7 1",fault) == 0 && sim.reads == 2 && CountLinesContaining("Optional backup") == 1 &&
              CountLinesContaining("Secure - Paranoid") == 1 && !CountLinesContaining("An earlier scan"),
              std::string(fault) + " never transfers earlier failures to an unidentified or different disc");
    Check(Run("18 1","copy-layout") == 0 && sim.reads == 1 &&
          CountLinesContaining("Do not copy this recording") == 2 &&
          CountLinesContaining("Write disc (3) > original CUE") == 2 && !CountLinesContaining("Copy disc (1)"),
          "The failed recording remains unsuitable as a timing source when Copy Disc starts");
    for (const auto input : {"18 4","18 13","7 4"}) {
        Check(Run(input,input[0]=='7' ? "copy-failure" : "copy-layout")==0 && sim.reads==1 &&
            CountLinesContaining("Source disc recommendation")==1 &&
            CountLinesContaining(input[3]=='1' ? "Original comparison disc" : "Do not reuse suspect timing")==1,
            std::string(input)+" retains confirmed source advice at point of use");
    }
    Check(Run("3","missing-copy")==0 && CountLinesContaining("Track 4 is missing from the recorded TOC")==2 &&
          !CountLinesContaining("Outstanding stereo checks") && !CountLinesContaining("Tracks to test") &&
          !CountLinesContaining("regular CD player"),
          "A missing recorded track is a defect in both the panel and batch recap, never a listening task");
    Check(Run("34","player-map")==0 && CountLinesContaining("███")==2 && CountLinesContaining("───")==1 &&
          CountLinesContaining("Tracks to test        1, 13")==1,
          "The visual stereo strip wraps after 12 tracks and keeps the text list");
    Check(Run("34 7","player")==0 && CountLinesContaining("Batch listening summary")==1 &&
          !CountLinesContaining("███") &&
          CountLinesContaining("Outstanding stereo checks: 1")==1,
          "A source retains one listening list across the AccurateRip and quality checks");
    Check(Run("27","player-rescan") == 0 && CountLinesContaining(panel) == 1 &&
          sim.log.str().find("Further testing recommended") < sim.log.str().find(panel) &&
          CountLinesContaining("Standalone CD player") && CountLinesContaining("NOT TESTED BY THIS CHECK") &&
          CountLinesContaining("CRC-RECOVERED") && CountLinesContaining("MODERATE") &&
          CountLinesContaining("Pre-gap Extraction 4") && CountLinesContaining("Secure - Standard") &&
          CountLinesContaining("_Playback.cue") && CountLinesContaining("1. Playback compatibility") &&
          CountLinesContaining("2 - Comprehensive") && !CountLinesContaining("Replacement disc recommended"),
          "The playback assessment and correct menu choices follow the original rescan recommendation");
    Check(Run("34 7","player") == 0 && sim.reads == 1 && CountLinesContaining(panel) == 2 &&
          CountLinesContaining("VERIFIED (AccurateRip)") == 1 && CountLinesContaining("RECONSTRUCTED") == 2,
          "Only the successful reference check claims audio verification, while the TOC remains reusable");
    Check(Run("7 8", "advice") == 0 && CountLinesContaining("=== Disc recommendation ===") == 2 &&
          CountLinesContaining("Replacement disc recommended") == 1 &&
          CountLinesContaining("Further testing recommended") == 1 &&
          sim.log.str().find("Finished 5\n\n=== Disc recommendation ===\nReplacement disc recommended\n") != std::string::npos &&
          sim.log.str().find("Finished 6\n\n=== Disc recommendation ===\nNo action suggested by this scan.\n") != std::string::npos,
          "Batch steps show the strongest recommendation last and keep log-only advice separate");
    Check(Run("7", "cancel-advice") == 2 && !CountLinesContaining("Disc recommendation") &&
          !CountLinesContaining("Further testing recommended") && !CountLinesContaining(panel),
          "Cancelled step has no recommendation or player assessment");
    Check(Run("7 8", "advice-same") == 0 && sim.reads == 1 &&
          CountLinesContaining("Wait to write") == 2 && !CountLinesContaining("Pre-gap Extraction 4") &&
          CountLinesContaining("Further testing recommended") == 2 && !CountLinesContaining("No action suggested"),
          "Reusing the same TOC preserves its warning for both diagnostic steps");
    Check(Run("7 8", "advice-swap") == 0 && sim.reads == 2 &&
          CountLinesContaining("Wait to write") == 1 && CountLinesContaining("Optional backup") == 1 &&
          CountLinesContaining("Further testing recommended") == 1 &&
          CountLinesContaining("No action suggested by this scan") == 1,
          "A new disc replaces the first disc's warning");
    Check(Run("7", "advice-strong") == 0 && CountLinesContaining("Replacement disc recommended") == 1 &&
          !CountLinesContaining("Further testing recommended"), "A confirmed failure outranks the pregap warning");
    Check(Run("7", "advice-fail-recovered") == 1 && CountLinesContaining("regular CD player") &&
          CountLinesContaining("Track 1") && !CountLinesContaining("No action suggested"),
          "An unavailable diagnostic retains an advanced zero-gap listening check on the same disc");
    Check(Run("7", "advice-fail") == 1 && CountLinesContaining("Further testing recommended") == 1 &&
          sim.log.str().find("Scan unavailable.") < sim.log.str().find("Further testing recommended"),
          "Failed diagnostic preserves the independently verified source warning");
    for (auto fault : {"advice-fail-swap", "advice-fail-invalid", "advice-fail-no-id"})
        Check(Run("7", fault) == 1 && !CountLinesContaining("Further testing recommended") && !CountLinesContaining(panel),
              std::string(fault) + " suppresses a stale source result after failure");
    for (auto input : {"1", "4", "13"}) {
        Check(Run(input, "advice-source") == 0 && CountLinesContaining("Source disc recommendation") == 1 &&
              CountLinesContaining("Further testing recommended") == 1 &&
              sim.log.str().find("Further testing recommended") < sim.log.str().find("Starting ") &&
              sim.log.str().find("Starting ") != std::string::npos &&
              (input[0] != '4' || (CountLinesContaining("Replacement disc recommended") == 1 &&
               sim.log.str().find("Replacement disc recommended") > sim.log.str().find("Starting "))),
              std::string(input) + " warns before using the source timing and separates any readback result");
        if (input[0] == '4')
            Check(CountLinesContaining(panel) == 2 && CountLinesContaining("Wait to write") == 1 &&
                  CountLinesContaining("CHECK READBACK") == 1 && CountLinesContaining("Pregap integrity      NOT ASSESSED") == 1,
                  "The recorded disc does not inherit timing from the source disc");
    }
    Check(Run("27", "recovered-audio") == 0 &&
          sim.log.str().find("Disc rescan complete.\n\n=== Disc recommendation ===\nFurther testing recommended") != std::string::npos &&
          CountLinesContaining("recovered track boundaries") == 1 && !CountLinesContaining("No action suggested") &&
          CountLinesContaining("Track seeking risk    HIGH") && CountLinesContaining("Wait to write"),
          "A recovered audio layout without a normal pregap report needs further testing");
    Check(Run("27", "recovered-data") == 0 && !CountLinesContaining("Disc recommendation") && !CountLinesContaining(panel),
          "No audio timing verdict for a data-only rescan");
    for (auto input : {"", " ", "-32", "disc32x", "3.2", "7-10", "7+8", "15,0", "15 35 999 17",
                       "7 9999999999999999999999 8", "29,32,", "7,,8", ",15", "7;8", "34 36 37"}) {
        Check(Run(input) == 1 && sim.operations.empty() && !sim.starts && !sim.scans && !sim.opens,
              std::string("Reject complete queue before I/O for [") + input + "]");
    }
    std::string error;
    Check(ParseBatchChoices("7 35 99 8", &error).empty() &&
          error.find("35") != error.npos && error.find("99") != error.npos, "All invalid choices identified");
    Check(ParseBatchChoices(" 34 , 5,\t1 34  32\n5 ", &error) == std::vector<int>{34,5,1,32} &&
          error.empty(), "Valid delimiters and first-occurrence order");
    Check(Run("29,28") == 0 && !sim.scans && !sim.opens, "Drive-free batch needs no hardware");
    Check(std::wstring(CommandLabels[30]) == L"31. Jitter / beta scan (LiteOn) *" &&
          std::wstring(CommandLabels[32]) == L"33. FE/TE servo scan (LiteOn) *" &&
          ButtonNeedsPrescan(30) && ButtonNeedsPrescan(32),
          "LiteOn scan labels keep the source disc prescan marker");
    Check(!ButtonNeedsAudioDisc(32) && Run("33","blank-servo",true)==0 && sim.reads==0 &&
          sim.opens==1 && sim.picks==1 && sim.operations==std::vector<int>{FeTeMenuOperation},
          "33 reselects hardware and dispatches a blank without an audio prescan");
    Check(Run("33","blank-servo")==0 && !g_hasTOC && !sim.metadata,
          "blank servo on a cold open never creates a reusable TOC");
    Check(Run("33")==0 && sim.reads==1 && g_hasTOC && sim.metadata==3,
          "recorded servo obtains fresh, verified metadata");
    Check(Run("33","no-toc")==1 && sim.operations.empty(),
          "a failed audio TOC cannot be mistaken for blank media");
    for (const auto fault : {"servo-removed", "servo-replaced"}) {
        Check(Run("33,17", fault)==1 && sim.operations.empty() && sim.picks==1 && sim.opens==1 &&
              sim.scans==0 && sim.reads==1 && g_audioDrive==L'D' && !g_hasTOC && g_disc.tracks.empty(),
              std::string(fault) + " stops the batch without selecting a different drive or disc");
    }
    Check(Run("33","servo-spin-blank")==0 && sim.servoStatusReads==3 && sim.reads==0 &&
          !g_hasTOC && sim.operations==std::vector<int>{FeTeMenuOperation},
          "33 waits for a spinning blank without probing an audio TOC");
    Check(Run("33","servo-attention")==0 && sim.servoStatusReads==2 && !sim.reads,
          "33 retries initial unit attention on the selected drive");
    Check(Run("33","spin-up")==0 && sim.reads==3 && sim.opens==1 && !sim.scans && g_hasTOC,
          "33 retries a recorded disc still spinning up without changing drives");
    Check(Run("33","servo-not-ready")==1 && sim.servoStatusReads>1 && sim.servoStatusReads<=20 &&
          !sim.reads && sim.operations.empty() && !g_hasTOC,
          "33 bounds spin-up retries without treating a busy drive as audio");
    Check(Run("33","servo-cancel-wait")==2 && sim.servoStatusReads==1 && !sim.reads &&
          sim.operations.empty() && !g_hasTOC,"33 cancels during spin-up before another command");
    Check(Run("33","change-in-text")==1 && sim.reads==1 && !sim.scans && sim.operations.empty(),
          "33 does not retry a change of disc during the audio prescan");
    Check(Run("33","servo-swap-retry")==1 && sim.reads==1 && !sim.scans && sim.operations.empty(),
          "33 stops if the selected disc changes during TOC retry");
    Check(Run("33","servo-empty-tray")==1 && sim.servoStatusReads==1 && !sim.reads &&
          sim.operations.empty(),"33 immediately reports an empty tray");
    Check(Run("33","servo-unsupported")==0 && sim.servoStatusReads==1 && sim.reads==1 && g_hasTOC,
          "33 preserves audio support on drives without READ DISC INFORMATION");
    Check(Run("15,17,15,34") == 0 && sim.operations == std::vector<int>{13,15,34} && sim.reads == 1,
          "AccurateRip and earlier checks share one verified source scan");
    Check(Run("34", "stop-lookup") == 0 && sim.operations == std::vector<int>{34},
          "Fresh item 34 defers the reference lookup to the guarded check");
    Check(Run("34", "stop-check-cleanup") == 0 && sim.markers.find(L"COMPLETED") != std::wstring::npos,
          "Stop during disc check cleanup keeps the final verified step complete");
    Check(Run("34 15", "stop-check-cleanup") == 2 && sim.operations == std::vector<int>{34} &&
          sim.markers.find(L"COMPLETED") != std::wstring::npos,
          "Stop during disc check cleanup leaves the completed marker and skips the next step");
    Check(Run("15 34","swap") == 0 && sim.reads == 2, "AccurateRip refreshes for a changed disc");
    Check(Run("17 15","swap-announcement") == 0 && sim.reads == 2 &&
          sim.operations == std::vector<int>{15,13} && g_disc.leadOutLBA == 20000,
          "Swap during the drive announcement refreshes before fingerprint dispatch");
    Check(Run("17 15","stop-announcement") == 2 && sim.operations == std::vector<int>{15} &&
          sim.ids == 3 && !g_hasTOC, "Stop during announcement prevents even the next identity query");
    Check(Run("15","warm-G",true) == 0 && g_audioDrive == L'G' &&
          sim.log.str().find("[D:]") == std::string::npos &&
          sim.log.str().find("Refreshing disc on drive [G:]") != std::string::npos,
          "A warm handle does not announce the previous drive before reselection");
    Check(Run("17 15","other-drive") == 0 && g_audioDrive == L'G' && sim.reads == 2 &&
          CountLinesContaining("Using drive [D:]") == 1 &&
          sim.log.str().find("Refreshing disc on drive [G:]") != std::string::npos,
          "A changed source discards the old label and announces the selected drive");
    Check(Run("17 15") == 0 && sim.reads == 1 &&
          CountLinesContaining("Using drive [D:]") == 2,
          "Reusing the same scan still announces the drive for each step");
    Check(Run("15 34","no-counter") == 0 && sim.reads == 2, "No reuse on drives without an identity counter");
    for (auto fault : {"first-missing", "refresh-missing", "change-in-text", "returns-at-dispatch"}) {
        Check(Run("15", fault, std::string_view(fault) == "refresh-missing") == 0 &&
              sim.reads == 2 && sim.operations.size() == 1 && g_disc.leadOutLBA == 20000,
              std::string(fault) + " discards the old fingerprint source");
    }
    Check(Run("15 17","missing-at-dispatch",true) == 1 && sim.operations.empty() && !g_hasTOC &&
          g_disc.tracks.empty() && sim.log.str().find("confirm the source disc") != std::string::npos,
          "Lost final identity invalidates cache and explains the aborted step");
    Check(Run("15","no-toc") == 1 && sim.reads <= 11 && !g_hasTOC && sim.operations.empty() &&
          sim.log.str().find("current table of contents") != std::string::npos,
          "TOC retries are bounded");
    Check(Run("15","spin-up",true) == 0 && sim.reads == 3 && g_hasTOC,
          "Genuine TOC read failure allows the disc to spin up");
    for (auto fault : {"unstable-counter", "unstable-disc"}) {
        Check(Run("15 17",fault,true) == 1 && sim.reads == 2 && sim.operations.empty() &&
              !g_hasTOC && g_disc.tracks.empty() && !g_disc.mediaIdentity &&
              sim.log.str().find("confirm the source disc") != std::string::npos &&
              sim.log.str().find("No TOC") == std::string::npos &&
              sim.log.str().find("current table of contents") == std::string::npos &&
              sim.log.str().find("Waiting for disc") == std::string::npos,
              std::string(fault) + " gets one retry and a specific identity error");
    }
    Check(Run("17 15","data-replacement") == 1 && sim.operations == std::vector<int>{15} &&
          !g_hasTOC && g_disc.tracks.empty(), "Data-only replacement cannot supply an audio operation");
    Check(Run("15 17","mixed") == 0 && sim.reads == 1, "Mixed-mode disc remains eligible");
    for (auto input : {"3", "5"}) {
        for (auto fault : {"multiple","unusable-source"}) {
            Check(Run(input, fault) == 0 && sim.writerReady && g_driveOpen && g_audioDrive == L'G',
                  std::string(input) + " uses writer selection without opening source for " + fault);
        }
    }
    Check(Run("5 17") == 0 && sim.writerReady && sim.reads == 1 && g_audioDrive == L'D',
          "Reading after a file writer obtains a new source");
    Check(Run("5 15") == 0 && sim.writerReady && g_audioDrive == L'D' &&
          CountLinesContaining("Using drive [G:]") == 1 &&
          sim.log.str().find("Refreshing disc on drive [D:]") != std::string::npos,
          "The fingerprint step never announces the preceding writer as its source");
    for (auto input : {"3 15", "5 15"}) {
        for (auto fault : {"stop-writer-open","stop-writer-announcement","stop-ready","stop-ready-success",
                           "stop-blank","cancel-blank","stop-retry","stop-retry-success"}) {
            const std::string_view where(fault);
            const bool beforeReady = where == "stop-writer-open" || where == "stop-writer-announcement";
            const bool retry = where == "stop-retry" || where == "stop-retry-success";
            const bool prompt = retry || where == "stop-blank" || where == "cancel-blank";
            Check(Run(input,fault) == 2 && sim.operations.size() == 1 && !sim.writerReady &&
                  sim.readyChecks == (beforeReady ? 0 : retry ? 2 : 1) && sim.blankPrompts == int(prompt) &&
                  (where != "stop-writer-open" || sim.log.str().find("Using drive") == std::string::npos) &&
                  sim.log.str().find("did not become ready") == std::string::npos &&
                  g_audioDrive == L'G' && g_driveOpen && !g_hasTOC,
                  std::string(input) + " " + fault + " stops before further checks, prompts or queued steps");
        }
    }
    Check(Run("3","writer-spin-up") == 0 && sim.writerReady && sim.blankPrompts == 1 &&
          sim.readyChecks == 3 && sim.readyTimeout == 2,
          "Writer readiness retries can succeed after inserting media");
    Check(DriveReadiness::RetryDelayMs(6,0) == 100 && DriveReadiness::RetryDelayMs(2,4) == 250 &&
          DriveReadiness::RetryDelayMs(2,0x3a) == 500 && DriveReadiness::RetryDelayMs(0,0) == 500,
          "Readiness retains the original retry timing for each drive response");
    sim = Script{};
    sim.fault = "writer-spin-up";
    Check(!DriveReadiness::Wait(g_copier.GetDriveRef(),30,[] { return ++sim.stopChecks == 3; }) &&
          sim.readyChecks == 1, "Stop during readiness backoff prevents the next probe");
    sim = Script{};
    g_interrupt.SetInterrupted(true);
    Check(DriveReadiness::Wait(g_copier.GetDriveRef(),0) && sim.readyChecks == 1 && sim.readyTimeout == 60,
          "A required cleanup probe can still run after Stop");
    g_interrupt.SetInterrupted(false);
    Check(Run("5","single-writer") == 0 && sim.writerReady && !sim.picks && sim.readyChecks == 1,
          "A single writer still skips the picker and checks the media");
    Check(Run("3 15","writer-open-failed",true) == 1 && sim.opens == 2 && sim.operations.size() == 1 &&
          !sim.readyChecks && !sim.blankPrompts && g_driveOpen && g_audioDrive == L'D',
          "Failed writer open restores the original drive and stops the batch");
    for (auto fault : {"stop-open", "stop-name", "stop-tracks"}) {
        const std::string_view at(fault);
        Check(Run("3 15",fault) == 2 && sim.operations == std::vector<int>{3} &&
              sim.probes == L"D" && !sim.picks && sim.names == (at == "stop-open" ? 0 : 1) &&
              sim.trackQueries == (at == "stop-tracks" ? 1 : 0),
              std::string(fault) + " prevents further writer probes, prompts and batch steps");
    }
    Check(Run("5","writer-picker") == 0 && sim.probes == L"DGJ" && sim.picks == 1 &&
          sim.names == 3 && sim.trackQueries == 3, "Uninterrupted writer selection still lists every drive");
    Check(Run("15 17","save-failed") == 6 && sim.operations.size() == 2 &&
          sim.log.str().find("Batch completed with warnings") != std::string::npos,
          "Report save warning survives a subsequent successful operation");
    for (auto input : {"12 15", "17 15", "18 15"}) {
        Check(Run(input,"log-failed") == MenuOutcome::CompletedWithWarnings &&
              sim.operations.size() == 2 && sim.markers.find(L"COMPLETED WITH WARNINGS") != std::wstring::npos &&
              sim.log.str().find("Batch completed with warnings") != std::string::npos,
              std::string(input) + " preserves a diagnostic save warning across later steps");
    }
    Check(MenuOutcome::Diagnostic(false, true) == 1 &&
          MenuOutcome::Finish(MenuOutcome::Diagnostic(true, true),true,true) == 2,
          "A missing diagnostic cannot override scan failure or cancellation");
    int failure = 1;
    MenuOutcome::ReportSaveFailed(failure, "Simulated secondary report failure.\n");
    Check(failure == 1, "Report warning never replaces a failed operation");
    for (auto fault : {"cancel-picker","stop-scan","stop-wait","stop-lookup","stop-text"}) {
        const std::string_view name(fault);
        Check(Run("15 17", fault, name == "stop-wait") == 2 && sim.operations.empty() && !sim.dialogs &&
              sim.opens == (name == "stop-lookup" || name == "stop-text" ? 1 : 0) &&
              sim.metadata == (name == "stop-text" ? 1 : 0) && !g_hasTOC,
              std::string(fault) + " stops before the next command or dialog");
    }
    Check(Run("15","stop-footer") == 0 && sim.log.str().find("Batch complete.") != std::string::npos,
          "Stop after the final marker leaves both outcome and summary complete");
    Check(Run("15 17","stop-footer") == 2 && sim.operations.size() == 1,
          "Stop after the first marker cancels queued work");
    Check(Run("15 17","throw-setup") == 1 && sim.operations.empty() && sim.ends == 1 &&
          sim.markers.find(L"NOT RUN") != std::wstring::npos && sim.log.str().find("0 of 2") != std::string::npos,
          "Setup exception closes the marker and identifies unstarted work");
    Check(Run("15 17 19","throw-step") == 1 && sim.ends == 2 && sim.operations.size() == 2 &&
          sim.markers.find(L"FAILED") != std::wstring::npos && sim.log.str().find("2 of 3") != std::string::npos,
          "Dispatch exception closes the failed step and reports the skipped work");
    Check(Run("11") == 0 && sim.maps == 1 && sim.endsAtMap == 1, "Sole map follows its batch footer");
    Check(Run("15 11") == 0 && sim.maps == 1 && sim.endsAtMap == 2, "Final map remains the last output");
    Check(Run("11 15") == 0 && sim.maps == 1 && sim.endsAtMap == 0, "Earlier map stays with its own step");
    Check(Run("11","map-memory") == 0 && sim.endsAtMap == 1 && !sim.maps &&
          sim.log.str().find("Batch complete.") != std::string::npos &&
          sim.log.str().find("Insufficient memory to display") != std::string::npos &&
          sim.log.str().find("failed unexpectedly") == std::string::npos,
          "Final map allocation failure keeps the published scan and worker outcome consistent");
}
}

int main() {
    try {
        Tests();
        std::cout << passed << " Batch Run checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "[FAIL] " << error.what() << '\n';
        return 1;
    }
}
