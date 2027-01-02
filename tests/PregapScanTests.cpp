#define NOMINMAX
#include "OpticalDrive.h"
#include "BuildInfo.h"
#include "DiscAdvice.h"
#include "PlayerCompatibility.h"
#include "BoundaryRescan.h"
#include "ListeningChecklist.h"
#include "ConsoleFormat.h"
#include "MenuHelpers.h"
#include "PregapHistory.h"
#include "PregapCrc.h"
#include "PregapBudget.h"
#include "BurnFidelity.h"
#include "FileUtils.h"
#include "InterruptHandler.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iomanip>
#include <map>
#include <set>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>

// Exercise the complete production ReadTOC/ReadFullTOC with a synthetic TOC
// and Q results. No physical drive is opened and no write command is linked.
namespace {
namespace fs = std::filesystem;
fs::path reportRoot;
std::wostringstream notices;
bool logReadyBeforeHidden;

// Isolate the report directory while exercising the real file writer.
struct ScanLogFixture {
    fs::path root;
    std::wstreambuf* previous;
    ScanLogFixture() {
        root = fs::temp_directory_path() / (L"OptiScan pregap test \u03a9 " +
            std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        if (!fs::create_directory(root)) throw std::runtime_error("Cannot isolate pregap log tests");
        reportRoot = root;
        previous = std::wcout.rdbuf(notices.rdbuf());
    }
    ~ScanLogFixture() {
        std::wcout.rdbuf(previous);
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
    size_t Count() const {
        const auto dir = root / L"PregapLogs";
        if (!fs::is_directory(dir)) return 0;
        return static_cast<size_t>(std::distance(fs::directory_iterator(dir), fs::directory_iterator{}));
    }
};

fs::path ReportedLog() {
    const auto line = notices.str();
    const std::wstring prefix = L"Pregap log: ";
    if (!line.starts_with(prefix) || line.find(L'\n') != line.size() - 1) return {};
    return line.substr(prefix.size(), line.size() - prefix.size() - 1);
}

std::string ReadLog(const fs::path& path) {
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

enum class Fault { None, FalseCoarse, Separated, NoQ, LaterQMissing, ShortEndMissing,
    ShortBeforeMissing, InteriorMissing, CancelCoarse, CancelFine,
    CancelFirstRefinement, RetrySeparated, LongWindowMissing, FirstQMissing,
    FirstSeparated, FirstFalseCoarse, ShortWrongBefore, LastMissing, FiveFailures,
    RefinementMissing, RefinementConflict, DataOnly };
Fault fault;
enum class Recovery { None, Good, RawDelayed, QOnly, AudioSingle, BadCRC, BadBCD,
    MissingBoundary, MissingInterior, Stale, ShortTransfer, Conflict, Cancel, Transient, Reversal,
    TailOnly, PGuided, POnly, PNoise, PassOutlier, PassSplit, CalibratedHole, CancelPass, MixedReport,
    MissingAnchor, AnchorOutlier, IncompletePass, MixedTiming, PauseDelayed, TimeHole,
    BadCountdown, BadElapsed, BadRelativeBCD, SpeedSplit, No4x, Only8x, CancelSweep,
    EarlierConflict, PartialConflict, UnconfirmedOutlier,
    NoisyCountdown, DistantNoise, SplitElapsed, FrozenClock, ModeSplit, ModeHoles,
    FormattedOnly, OneMode, CancelMode, ReportedStarts, LoggedQ, FrozenPause, AlignedSplit,
    LoggedLateQ, LoggedDisc, MissingBridge, BoundaryHole, CopiedDisc, Logged19,
    LatePause, LateRiseOnly, LateFallOnly, LateOneSpeed, LateBadTime, LateTwoHoles, LateNoGapStart,
    LateOpposingQ, LateCancel, LateDirect, LateDirectBadEnd, LateDirectBadRise };
Recovery recovery;
enum class BoundaryCode { None, Mcn, Isrc, BadCrc, OmittedCrc, BadEncoding, WrongFrame, Split, OtherSlot, MixedError, TransientError };
BoundaryCode boundaryCode;
enum class FirstCase { Off, Clean, Shifted, MissingLast, MissingStart, MissingBoth, Frozen, NoClock,
    WrongClock, Contrary, LateTransition, NoCrc, NoRaw, RawOnly, QOnly, RawHole, RawStart, RawShifted, BadAddress,
    TwoBits, Split, Checksum, ChecksumMatch, MissingNeighbor, DistantOffset, LocalSplit, FirstLayoutFails, OneSpeed,
    FastShift, FastBadCrc, FastBadClock, OpposingStart, UncertainStart,
    DiscMcn, Isrc, CorruptMcn, OmittedIsrc, MalformedIsrc, Cancel };
FirstCase firstCase;
int firstSpeed, anchorReads, prefixReads;
std::array<bool,107> firstCoverage{};
enum class CrcCase { Off, Logged, Previous, TooFew, Split, MultiBit, WrongLba, WrongCount,
    WrongTrack, Metadata, ChecksumOnly, ChecksumRawOnly, ChecksumQOnly, ChecksumAudioQ,
    ChecksumOmitted, BothChecksumsOmitted, MissingNeighbor, BadClock, DirectConflict, DirectWins, Cancel };
CrcCase crcCase;
int crcRawShift;
bool crcUnknown;
constexpr PregapCrc::Packet loggedDamage{
    0x01,0x04,0x00,0x00,0x00,0x25,0x00,0x11,0x29,0x05,0xbc,0x4d};
std::optional<DWORD> initialGap;
int edgeReads, correctedTailReads;
bool singleOnly;
bool skipInitialProbe;
DWORD reversalOffset;
int singleDelay;
DWORD cancelRequest;
int blocks, slowdowns, audioProbes;
bool initialRequest, rejectQOnly;
int initialBlocks, initialQOnlyBlocks;
enum class InitialFault { None, Stale, Ahead, SingleOnly, OneValid, RawUnavailable, BadTime, FirstStale, StaleSingles,
    EmptyBlocks, QOnlyBlocks, MissingSlot, CancelFallback, LoneVote, DelayedAudioBlocks };
InitialFault initialFault;
int startOffset;
std::map<int, std::vector<DWORD>> readsAtSpeed;
std::map<ScsiDrive::PregapRead, int> sweepReads;
std::vector<DWORD> seeks;
std::vector<std::pair<DWORD,DWORD>> distantReads;
int cacheKB, sampleSeed, sampleShift;
bool focused, cancelEviction, failEviction, cancelFocused, oppose, nonPosition;
unsigned readableModes;
DWORD focusMissing;
std::array<bool,4> alignmentSeen{};
std::vector<DWORD> starts, gaps;
const BurnFidelity::Image* playbackImage = nullptr;
std::map<DWORD, int> votedAt;
int singles, voted, hiddenCalls, readsAfterCancel, checks, failures, speed;

void Expect(std::string_view name, bool pass) {
    ++checks;
    if (!pass) ++failures;
    std::cerr << (pass ? "[PASS] " : "[FAIL] ") << name << '\n';
}

void Reset(std::vector<DWORD> positions, std::vector<DWORD> pregaps, Fault inject = Fault::None) {
    notices.str(L"");
    logReadyBeforeHidden = false;
    starts = std::move(positions); gaps = std::move(pregaps); fault = inject;
    singles = voted = hiddenCalls = readsAfterCancel = 0;
    recovery = Recovery::None;
    boundaryCode = BoundaryCode::None;
    firstCase = FirstCase::Off;
    firstSpeed = anchorReads = prefixReads = 0;
    firstCoverage.fill(false);
    crcCase = CrcCase::Off;
    crcRawShift = 0;
    crcUnknown = false;
    initialGap.reset();
    edgeReads = correctedTailReads = 0;
    singleOnly = false;
    skipInitialProbe = false;
    reversalOffset = 4;
    singleDelay = 0;
    cancelRequest = MAXDWORD;
    blocks = slowdowns = audioProbes = 0;
    initialRequest = rejectQOnly = false;
    initialBlocks = initialQOnlyBlocks = 0;
    initialFault = InitialFault::None;
    readsAtSpeed.clear();
    sweepReads.clear();
    seeks.clear();
    distantReads.clear();
    cacheKB = 64;
    sampleSeed = sampleShift = 0;
    focused = cancelEviction = failEviction = cancelFocused = oppose = nonPosition = false;
    readableModes = 7;
    focusMissing = 52280;
    alignmentSeen.fill(false);
    startOffset = 0;
    votedAt.clear(); speed = 0;
    g_interrupt.SetInterrupted(false);
}

bool Position(DWORD lba, int& track, int& index, bool fine) {
    if (g_interrupt.IsInterrupted()) ++readsAfterCancel;
    if (fine) { ++voted; ++votedAt[lba]; } else ++singles;
    if (playbackImage) {
        if (lba >= playbackImage->sectors) return false;
        const auto q = BurnFidelity::Extract(playbackImage->Subcode(BurnFidelity::Program + lba));
        if (!BurnFidelity::Valid(q) || (q[0] & 15) != 1) return false;
        track = BcdToBin(q[1]);
        index = BcdToBin(q[2]);
        return true;
    }
    const DWORD window = starts[1] > 450 ? starts[1] - 450 : 0;
    if (fault == Fault::NoQ || (fault == Fault::LaterQMissing && lba > starts.front())) return false;
    // A one-frame lead hides the real transition at 33 from a label-only reader.
    if (firstCase == FirstCase::FastShift && lba < 107) {
        track = 1; index = lba + 1 >= 33 ? 1 : 0;
        return true;
    }
    if (firstCase != FirstCase::Off && firstCase != FirstCase::FastBadCrc &&
        firstCase != FirstCase::FastBadClock && lba == (starts.front() ? starts.front() - 1 : 0)) return false;
    if (crcUnknown && lba >= 52305 - 450 && lba < 52305) return false;
    if (recovery == Recovery::MixedReport || recovery == Recovery::MixedTiming) {
        if (lba == starts[0]) return false;
        for (size_t i : {4u, 8u, 9u, 11u})
            if (lba >= starts[i] - 450 && lba < starts[i]) return false;
    }
    if (initialGap && lba < starts[1]) {
        track = lba >= starts[1] - *initialGap ? 2 : 1;
        index = track == 2 ? 0 : 1;
        return true;
    }
    if (fine && lba == starts[1] - gaps[1] - 1 && votedAt[lba] >= 3) {
        if (fault == Fault::RefinementMissing) return false;
        if (fault == Fault::RefinementConflict) { track = 2; index = 0; return true; }
    }
    if (fault == Fault::LastMissing && lba == starts[1] - 1) return false;
    if (recovery == Recovery::Logged19) {
        for (size_t i : {7u,12u,13u,18u})
            if (lba == starts[i] - gaps[i] - 1) return false;
    }
    // Repeat the incomplete normal measurements from the D: rescan.
    if (recovery == Recovery::CopiedDisc) {
        for (size_t i : {2u,4u,8u,9u,10u,11u})
            if (lba >= starts[i] - 450 && lba < starts[i]) return false;
    }
    if (fault == Fault::FiveFailures) {
        for (size_t i : {2u, 4u, 8u, 9u, 11u})
            if (lba >= starts[i] - 450 && lba < starts[i]) return false;
    }
    if (fault == Fault::FirstQMissing && lba <= 1) return false;
    if (fault == Fault::FirstSeparated && lba < 225) {
        if (lba != 5 && lba != 7 && lba != 9) return false;
        track = 1; index = 1; return true;
    }
    if (fault == Fault::LongWindowMissing && lba == window) return false;
    if (fault == Fault::FirstFalseCoarse && lba < starts[0]) {
        track = 1; index = lba >= starts[0] - 145 ? 0 : 1;
        if (!fine && lba == starts[0] - 435) index = 0;
        return true;
    }
    if (fault == Fault::CancelCoarse && !fine) g_interrupt.SetInterrupted(true);
    if (fault == Fault::CancelFine && fine && lba >= window) g_interrupt.SetInterrupted(true);
    if (fault == Fault::FalseCoarse && !fine && lba == window + 15) {
        track = 2; index = 0; return true;
    }
    if (fault == Fault::RetrySeparated && !fine && lba >= window && speed != 2) return false;
    if (fault == Fault::Separated || (fault == Fault::RetrySeparated && speed == 2)) {
        if (lba == window + 16 || lba == window + 18) return false;
        if (lba == window + 15 || lba == window + 17 || lba == window + 19) {
            track = 2; index = 0; return true;
        }
    }
    if (fault == Fault::ShortEndMissing && lba == starts[1]) return false;
    if (fault == Fault::ShortBeforeMissing && lba == starts[1] - gaps[1] - 1) return false;
    if (fault == Fault::ShortWrongBefore && lba == starts[1] - gaps[1] - 1) {
        track = 3; index = 1; return true;
    }
    if (fault == Fault::InteriorMissing && lba == starts[1] - gaps[1] + 7) return false;
    if (fault == Fault::CancelFirstRefinement && lba < starts[0]) {
        const DWORD boundary = starts[0] - 145;
        track = 1; index = lba >= boundary ? 0 : 1;
        if (fine && lba == boundary - 1 && votedAt[lba] >= 3) {
            g_interrupt.SetInterrupted(true); index = 0;
        }
        return true;
    }
    for (size_t i = starts.size(); i-- > 0;) {
        if (lba >= starts[i]) { track = static_cast<int>(i + 1); index = 1; return true; }
        if (lba >= starts[i] - gaps[i]) { track = static_cast<int>(i + 1); index = 0; return true; }
    }
    track = 1; index = 0; return true;
}

void GapCase(DWORD gap, Fault inject = Fault::None, DWORD expected = MAXDWORD) {
    Reset({0, 3000}, {0, gap}, inject);
    if (inject == Fault::None) recovery = Recovery::Good;
    DiscInfo disc; OpticalDrive drive;
    const bool ok = drive.ReadTOC(disc);
    const DWORD actual = disc.tracks[1].startLBA - disc.tracks[1].pregapLBA;
    Expect("gap " + std::to_string(gap) + ", fault " + std::to_string(static_cast<int>(inject)),
        ok && actual == (expected == MAXDWORD ? gap : expected));
    Expect("previous track ends before detected gap", disc.tracks[0].endLBA == disc.tracks[1].pregapLBA - 1);
}
}

std::wstring GetWorkingDirectory() { return reportRoot.wstring(); }
void ScsiDrive::Close() {}
bool ScsiDrive::Open(wchar_t letter) { m_driveLetter = letter; return true; }
bool ScsiDrive::GetModePage2A(std::vector<BYTE>& page) {
    focused = true;
    page.assign(14, 0);
    page[0] = 0x2a;
    page[12] = static_cast<BYTE>(cacheKB >> 8);
    page[13] = static_cast<BYTE>(cacheKB);
    return cacheKB > 0;
}
bool ScsiDrive::SeekToLBA(DWORD lba) {
    if (g_interrupt.IsInterrupted()) ++readsAfterCancel;
    if (lba >= starts.back() + 3000) throw std::runtime_error("seek outside audio");
    seeks.push_back(lba);
    return true;
}
bool ScsiDrive::ReadSectorsAudioOnly(DWORD first, DWORD count, BYTE* audio) {
    if (g_interrupt.IsInterrupted()) ++readsAfterCancel;
    if (!count || count > 24 || first + count > starts.back() + 3000)
        throw std::runtime_error("cache read outside audio");
    distantReads.emplace_back(first,count);
    if (cancelEviction) g_interrupt.SetInterrupted(true);
    if (failEviction) return false;
    for (DWORD i = 0; i < count * AUDIO_SECTOR_SIZE; i += 4) {
        uint32_t x = first * 588u + i / 4 + static_cast<unsigned>(sampleShift);
        x = (x ^ (x >> 16)) * (0x45d9f3bu + static_cast<unsigned>(sampleSeed));
        x = sampleSeed ? (x ^ (x >> 16)) * 0x45d9f3bu : 0;
        std::memcpy(audio + i, &x, 4);
    }
    return true;
}
void ScsiDrive::SetSpeed(int read, int) { speed = read; if (read == 2) ++slowdowns; }
// The normal reader discovers the CD-DA form before each request. Pass
// the fixture through the real raw/formatted decoder, including timestamps.
void ScsiDrive::EnsureCddaReadForm(DWORD) { initialRequest = true; }
bool ScsiDrive::ReadSectorAudioOnly(DWORD, BYTE* data, C2ReadTrace*) {
    if (g_interrupt.IsInterrupted()) ++readsAfterCancel;
    ++audioProbes;
    std::fill_n(data, AUDIO_SECTOR_SIZE, BYTE{0});
    return fault != Fault::RetrySeparated;
}
bool OpticalDrive::DetectHiddenTrack(DiscInfo& disc) {
    ++hiddenCalls;
    logReadyBeforeHidden = !disc.pregapDiagnostics.empty() &&
        ReadLog(ReportedLog()).find(disc.pregapDiagnostics) != std::string::npos;
    return false;
}

// The focused trace from drive G: returned the same damaged raw packet
// four times. Formatted requests repeated the preceding frame or a stale
// position from the reseek. Neither is a clean observation at 52280.
static void BoundaryPacket(BYTE* q, bool raw, bool audio, DWORD count) {
    if (!raw) {
        const bool omitCrc = (crcCase == CrcCase::ChecksumOmitted && !audio) ||
                             crcCase == CrcCase::BothChecksumsOmitted;
        if (focused && (omitCrc || (crcCase == CrcCase::ChecksumQOnly && !audio) ||
                        (crcCase == CrcCase::ChecksumAudioQ && audio))) {
            BuildPositionQ(q,0,4,0,0,0,25,11,39,5);
            if (omitCrc) q[10] = q[11] = 0;
        }
        else if (focused && (crcCase == CrcCase::DirectWins || (crcCase == CrcCase::DirectConflict && !audio)))
            BuildPositionQ(q,0,3,1,4,59,52,11,39,5);
        else if (focused && count == 5 && audio) BuildPositionQ(q,0,3,1,4,39,62,11,19,14);
        else if (focused && count == 5) BuildPositionQ(q,0,4,1,0,20,18,11,59,48);
        else BuildPositionQ(q,0,3,1,4,59,51,11,39,4);
        return;
    }
    std::copy(loggedDamage.begin(), loggedDamage.end(), q);
    switch (crcCase) {
    case CrcCase::TooFew:
        if (count == 1 || count == 7) std::fill_n(q, 12, BYTE{0});
        break;
    case CrcCase::Split: if (count == 7) q[9] ^= 2; break;
    case CrcCase::MultiBit: q[9] ^= 2; break;
    case CrcCase::Previous: BuildPositionQ(q,0,3,1,4,59,52,11,39,5); q[8] ^= 0x10; break;
    case CrcCase::WrongLba: BuildPositionQ(q,0,4,0,0,0,25,11,39,6); q[8] ^= 0x10; break;
    case CrcCase::WrongCount: BuildPositionQ(q,0,4,0,0,0,24,11,39,5); q[8] ^= 0x10; break;
    case CrcCase::WrongTrack: BuildPositionQ(q,0,5,0,0,0,25,11,39,5); q[8] ^= 0x10; break;
    case CrcCase::Metadata: q[0] = 2; break;
    case CrcCase::ChecksumOnly:
    case CrcCase::ChecksumRawOnly:
    case CrcCase::ChecksumQOnly:
    case CrcCase::ChecksumAudioQ:
    case CrcCase::ChecksumOmitted:
    case CrcCase::BothChecksumsOmitted:
        q[8] = 0x39;
        // Only ChecksumRawOnly supplies a clean raw single-sector retry.
        if (crcCase != CrcCase::ChecksumRawOnly || !focused || count != 1) q[11] ^= 1;
        break;
    default: break;
    }
}

// Mock the transport, exercising the production READ CD layout, deinterleaver,
// CRC, BCD and timestamp checks. No drive is opened.
bool ScsiDrive::SendSCSIWithSense(void* cmd, BYTE len, void* output, DWORD bytes,
    BYTE*, BYTE*, BYTE*, bool dataIn, DWORD timeout, DWORD* transferred) {
    if (g_interrupt.IsInterrupted()) ++readsAfterCancel;
    const auto* cdb = static_cast<const BYTE*>(cmd);
    if (len == 10 && cdb[0] == 0x43) {
        const bool ok = SendSCSI(cmd, len, output, bytes, dataIn, timeout);
        if (transferred) *transferred = ok ? bytes : 0;
        return ok;
    }
    const DWORD count = cdb[8];
    const bool raw = cdb[10] == 1, audio = cdb[9] != 0;
    const DWORD stride = (audio ? AUDIO_SECTOR_SIZE : 0) + (raw ? SUBCHANNEL_SIZE : 16);
    const DWORD first = (DWORD(cdb[2]) << 24) | (DWORD(cdb[3]) << 16) | (DWORD(cdb[4]) << 8) | cdb[5];
    if (!dataIn || len != 12 || cdb[0] != SCSI_READ_CD || (speed != 2 && speed != 4 && speed != 8) ||
        !count || count > 24 ||
        bytes != stride * count || !transferred || timeout > 5 || (!audio && cdb[1] != 0) ||
        first + count > starts.back() + 3000 || (!raw && cdb[10] != 2))
        throw std::runtime_error("Invalid recovery command");
    const bool initial = initialRequest;
    initialRequest = false;
    if (playbackImage) {
        if (first + count > playbackImage->sectors) return false;
        for (DWORD i = 0; i < count; ++i) {
            const auto pw = playbackImage->Subcode(BurnFidelity::Program + first + i);
            auto* dest = static_cast<BYTE*>(output) + stride*i + (audio ? AUDIO_SECTOR_SIZE : 0);
            if (raw) std::copy(pw.begin(),pw.end(),dest);
            else {
                const auto q = BurnFidelity::Extract(pw);
                std::copy(q.begin(),q.end(),dest);
            }
        }
        *transferred = bytes;
        return true;
    }
    // Full-size transfers can lack any usable position records even though
    // singles work. Apply this to the independent verifier as well.
    if (initialFault == InitialFault::EmptyBlocks && first > 100 && count > 1) {
        *transferred = bytes;
        std::memset(output, 0, bytes);
        return true;
    }
    if (rejectQOnly && !audio) return false;
    if (initial) {
        if (count > 1) ++initialBlocks;
        if (count > 1 && !audio) ++initialQOnlyBlocks;
        if (first > 100 && count > 1 && audio &&
            (initialFault == InitialFault::QOnlyBlocks || initialFault == InitialFault::CancelFallback)) {
            if (!raw && initialFault == InitialFault::CancelFallback) g_interrupt.SetInterrupted(true);
            *transferred = bytes;
            std::memset(output, 0, bytes);
            return true;
        }
        if ((initialFault == InitialFault::SingleOnly && count > 1) ||
            (initialFault == InitialFault::RawUnavailable && raw)) return false;
        *transferred = bytes;
        for (DWORD i = 0; i < count && !g_interrupt.IsInterrupted(); ++i) {
            const DWORD requested = first + i;
            int track = 0, index = -1;
            if (initialFault == InitialFault::MissingSlot && count > 1 &&
                requested == starts[1] - gaps[1]) continue;
            if (!Position(requested,track,index,count > 1)) continue;
            DWORD at = requested;
            if (initialFault == InitialFault::DelayedAudioBlocks && requested > 1000 && audio && count > 1)
                at -= 3;
            if (initialFault == InitialFault::StaleSingles && count == 1 && requested >= 3) {
                at -= 3;
                track = 1; index = 1;
            }
            if (requested >= starts[1] - 450 && requested < starts[1]) {
                // OneValid still has reliable singles. LoneVote also displaces
                // every single-sector retry after the first block observation.
                const bool lone = initialFault == InitialFault::LoneVote;
                if (initialFault == InitialFault::Stale ||
                    ((lone || initialFault == InitialFault::OneValid) && count > 1 && votedAt[requested] != 1) ||
                    (lone && count == 1 && votedAt[requested] > 0)) {
                    at -= 3;
                    track = 1; index = 1;
                }
                if (initialFault == InitialFault::Ahead && count > 1) ++at;
            }
            if (initialFault == InitialFault::FirstStale && requested + 1 == starts[0]) {
                at = starts.back(); track = static_cast<int>(starts.size()); index = 1;
            }
            DWORD absolute = at + 150;
            BYTE q[12]{}, packed[96]{};
            BuildPositionQ(q,0,BYTE(track),BYTE(index),0,0,0,BYTE(absolute / 4500),
                BYTE((absolute / 75) % 60),BYTE(initialFault == InitialFault::BadTime &&
                    requested >= starts[1]-450 ? 75 : absolute % 75));
            BYTE* slot = static_cast<BYTE*>(output) + stride*i + (audio ? AUDIO_SECTOR_SIZE : 0);
            if (raw) {
                BuildPackedSubchannel(packed,q,index == 0);
                InterleaveSubchannel(packed,slot);
            } else std::copy_n(q,12,slot);
        }
        return true;
    }
    // Count the quick anchor separately from per-track recovery budgets.
    // Feed the production decoder the packed Q words for the voted labels.
    if (!blocks && !anchorReads && raw && speed == 4 && starts[0] <= 75 &&
        first == (starts[0] ? starts[0] - 1 : 0) && count == (starts[0] ? 2u : 1u)) {
        ++anchorReads;
        *transferred = bytes;
        for (DWORD i = 0; i < count; ++i) {
            const DWORD delta = firstCase == FirstCase::FastShift ? 1 : 0;
            const DWORD absolute = first + i + delta + 150;
            const bool pause = first + i < starts[0];
            BYTE q[12]{}, packed[96]{};
            BuildPositionQ(q,0,1,pause ? 0 : 1,0,0,static_cast<BYTE>(pause ? 1 :
                firstCase == FirstCase::FastBadClock ? 3 : 0),0,
                static_cast<BYTE>(absolute / 75),static_cast<BYTE>(absolute % 75));
            if (firstCase == FirstCase::FastBadCrc && !pause) q[11] ^= 1;
            BuildPackedSubchannel(packed,q,pause);
            InterleaveSubchannel(packed,static_cast<BYTE*>(output) + stride * i + AUDIO_SECTOR_SIZE);
        }
        return true;
    }
    ++blocks;
    readsAtSpeed[speed].push_back(first);
    const bool prefix = firstCase != FirstCase::Off && first < 107;
    if (prefix) {
        ++prefixReads;
        if (first + count > 107 || first + count > starts[1])
            throw std::runtime_error("Track 1 sweep crossed its read window");
        std::fill_n(firstCoverage.begin() + first, count, true);
        if (firstCase == FirstCase::OneSpeed && speed != firstSpeed) return false;
        if (firstCase == FirstCase::FirstLayoutFails && (speed != 4 || count == 7)) return false;
        if (firstCase == FirstCase::Cancel && speed == 4) g_interrupt.SetInterrupted(true);
        if ((firstCase == FirstCase::RawOnly && !raw) || (firstCase == FirstCase::QOnly && audio) ||
            (firstCase == FirstCase::NoRaw && raw)) return false;
    }
    if (focused && cancelFocused) g_interrupt.SetInterrupted(true);
    if (crcCase == CrcCase::Cancel && seeks.size() >= 8) g_interrupt.SetInterrupted(true);
    if (skipInitialProbe && speed == 2) return false;
    if (speed != 2) {
        using Form = ScsiDrive::PregapRead;
        ++sweepReads[raw ? Form::RawPW : audio ? Form::AudioQ : Form::QOnly];
        if (recovery == Recovery::CancelMode && !raw && audio) g_interrupt.SetInterrupted(true);
    }
    if (recovery == Recovery::LateCancel && speed == 8) g_interrupt.SetInterrupted(true);
    if (recovery == Recovery::Cancel || first == cancelRequest ||
        (recovery == Recovery::CancelSweep && speed == 8)) g_interrupt.SetInterrupted(true);
    if ((recovery == Recovery::No4x && speed == 4) || (recovery == Recovery::Only8x && speed != 8) ||
        (recovery == Recovery::SpeedSplit && speed == 2)) return false;
    if (count == 11) {
        ++edgeReads;
        if (recovery == Recovery::CancelPass) g_interrupt.SetInterrupted(true);
    }
    if (recovery == Recovery::TailOnly && (count > 5 || count == 1)) return false;
    if (singleOnly && count != 1) return false;
    if (recovery == Recovery::None || (recovery == Recovery::RawDelayed && !raw) ||
        (recovery == Recovery::QOnly && audio) ||
        (recovery == Recovery::AudioSingle && (raw || count != 1 || !audio))) return false;
    *transferred = recovery == Recovery::ShortTransfer ? bytes - 1 : bytes;
    const bool lateQ = recovery == Recovery::LoggedLateQ || recovery == Recovery::LoggedDisc;
    const bool alignedQ = recovery == Recovery::LoggedQ || recovery == Recovery::LoggedDisc;
    auto index01 = [&](size_t t) {
        if (recovery == Recovery::LoggedDisc && t == 6) return DWORD{87244};
        if (!t && (firstCase == FirstCase::OpposingStart || firstCase == FirstCase::UncertainStart ||
                   firstCase == FirstCase::FastShift)) return DWORD{33};
        if (lateQ && t == 2) return DWORD{29802};
        if (alignedQ && (t == 4 || t == 9)) return starts[t] + 3;
        if (recovery == Recovery::ReportedStarts && (t == 2 || t == 4 || t == 9))
            return starts[t] + 1;
        if (t != 1) return starts[t];
        const int delta = recovery == Recovery::EarlierConflict && speed == 2 ? 2 : startOffset;
        return static_cast<DWORD>(static_cast<int>(starts[t]) + delta);
    };
    auto edge = [&](size_t t) {
        if (recovery == Recovery::LoggedDisc && t == 6) return DWORD{87172};
        if (lateQ && t == 2) return DWORD{29800};
        const bool longer = ((recovery == Recovery::ModeSplit || recovery == Recovery::AlignedSplit) &&
            !raw && audio) ||
            (recovery == Recovery::SpeedSplit && speed == 8) ||
            (recovery == Recovery::PartialConflict && speed == 2);
        return index01(t) - gaps[t] - (longer && t == 1 ? 1u : 0u);
    };
    for (DWORD i = 0; i < count; ++i) {
        DWORD lba = first + i;
        if (prefix && (firstCase == FirstCase::FastShift ||
                       (firstCase == FirstCase::DistantOffset && lba == 93) ||
                       (firstCase == FirstCase::LocalSplit && lba == 35))) ++lba;
        if (prefix && firstCase == FirstCase::UncertainStart && lba == 33) continue;
        if (prefix && (firstCase == FirstCase::Shifted || firstCase == FirstCase::RawShifted)) {
            const int shift = raw ? (speed == 4 ? -2 : 3) : audio ? 1 : -4;
            if (static_cast<int>(lba) < shift) continue;
            lba = static_cast<DWORD>(static_cast<int>(lba) - shift);
        }
        if (prefix) {
            const DWORD start = starts[0];
            if ((firstCase == FirstCase::MissingLast && lba + 1 == start) ||
                (firstCase == FirstCase::MissingStart && lba == start) ||
                (firstCase == FirstCase::MissingBoth && (lba == start || lba + 1 == start)) ||
                (firstCase == FirstCase::MissingNeighbor && lba + 2 == start)) continue;
            const DWORD target = firstCase == FirstCase::RawStart ? start : start - 1;
            if (firstCase >= FirstCase::RawHole && firstCase <= FirstCase::OneSpeed && !raw) {
                // Allow one formatted reading at the target without a full formatted sweep.
                if (firstCase != FirstCase::ChecksumMatch || lba != target || audio) continue;
            }
        }
        if (singleOnly) lba = static_cast<DWORD>(static_cast<int>(lba) - singleDelay);
        if (recovery == Recovery::RawDelayed || recovery == Recovery::CalibratedHole) lba -= 3;
        if (recovery == Recovery::PauseDelayed && raw) lba -= 3;
        if (crcRawShift && raw && lba >= 52000)
            lba = static_cast<DWORD>(static_cast<int>(lba) - crcRawShift);
        if (recovery == Recovery::Stale) lba += 12;
        // Simulate a bad 2x boundary and a missing 8x start. The 4x
        // sweep sees both transitions directly, 8x must use its clocks.
        if (recovery == Recovery::CopiedDisc && speed == 8 && lba == starts[4]) continue;
        size_t t = starts.size() - 1;
        while (t && lba < edge(t)) --t;
        const DWORD absolute = lba + 150;
        BYTE q[12]{};
        // One sector is unreadable until the correct slot is requested
        // following a distant reseek. Each format needs a different slot.
        if (recovery == Recovery::BoundaryHole && lba == focusMissing) {
            const unsigned bit = raw ? 1u : audio ? 4u : 2u;
            const bool atStart = count == 5 && i == 0;
            const bool inMiddle = count == 7 && i == 3;
            const bool atEnd = count == 9 && i == 8;
            if (focused) {
                alignmentSeen[0] |= atStart;
                alignmentSeen[1] |= inMiddle;
                alignmentSeen[2] |= atEnd;
                alignmentSeen[3] |= count == 1;
            }
            if (!focused || seeks.empty() || !(readableModes & bit) ||
                !(raw ? atStart : audio ? atEnd : inMiddle)) continue;
            if (oppose && audio && !raw) t = 1;
        }
        // Track 5 lacks the middle INDEX 00 record. Track 10 lacks the
        // fourth INDEX 01 record. Both boundaries are directly visible.
        if (alignedQ && (lba == 63313 || lba == 130973)) continue;
        if (lateQ && lba == 52280 && crcCase == CrcCase::Off) continue;
        if (crcCase == CrcCase::MissingNeighbor && lba == 52279) continue;
        if (recovery == Recovery::MissingBridge && lba == starts[1] + 1) continue;
        if (lba == index01(1) && (recovery == Recovery::NoisyCountdown ||
            recovery == Recovery::DistantNoise || recovery == Recovery::SplitElapsed ||
            (recovery == Recovery::FormattedOnly && raw) ||
            (recovery == Recovery::OneMode && (raw || audio)))) continue;
        if (recovery == Recovery::ModeHoles &&
            lba == edge(1) - (raw ? 0u : audio ? 1u : 2u)) continue;
        // Successful transfers with isolated non-position records at the
        // TOC anchor, INDEX 00 edge, or final frame before INDEX 01.
        if ((recovery == Recovery::MixedReport || recovery == Recovery::MixedTiming) &&
            (lba == starts[2] || lba == starts[3] - gaps[3] ||
            lba == starts[4] || lba == starts[6] - 1 || lba == starts[9])) continue;
        if (recovery == Recovery::PartialConflict && speed == 2 && lba == index01(1)) continue;
        if ((recovery == Recovery::MissingAnchor || recovery == Recovery::AnchorOutlier ||
             recovery == Recovery::PauseDelayed || recovery == Recovery::BadCountdown ||
             recovery == Recovery::BadElapsed || recovery == Recovery::BadRelativeBCD ||
             recovery == Recovery::No4x || recovery == Recovery::CancelSweep) && lba == index01(1)) continue;
        if (recovery == Recovery::TimeHole && lba >= index01(1) - 3 && lba <= index01(1) + 3) continue;
        if (recovery == Recovery::AnchorOutlier && blocks == 1 && lba == starts[1] - 1) t = 0;
        if (recovery == Recovery::IncompletePass && count == 11 && lba == starts[1] - gaps[1]) continue;
        if (recovery == Recovery::UnconfirmedOutlier && count == 11 && lba == edge(1)) {
            if (edgeReads > 1) continue;
            t = 0;
        }
        if ((recovery == Recovery::MissingBoundary && lba == starts[1] - gaps[1] - 1) ||
            (recovery == Recovery::MissingInterior && lba == starts[1] - 5)) continue;
        if ((recovery == Recovery::Reversal && lba == starts[1] - reversalOffset) ||
            (recovery == Recovery::Conflict && blocks % 2 == 0) ||
            (recovery == Recovery::Transient && blocks == 1)) t = 0;
        if (count == 11 && lba == starts[1] - gaps[1] &&
            ((recovery == Recovery::PassOutlier && edgeReads == 1) ||
             (recovery == Recovery::PassSplit && edgeReads % 2 == 1))) t = 0;
        const bool latePause = recovery >= Recovery::LatePause && recovery <= Recovery::LateDirectBadRise;
        const DWORD opening = edge(1);
        if (recovery == Recovery::LateOpposingQ && speed == 8 && lba + 1 == opening) t = 1;
        const bool pause = lba < index01(t);
        DWORD relative = pause ? index01(t) - 1 - lba : lba - index01(t);
        if (lateQ && pause) relative = t == 2 ? 0 : relative + 1;
        if (crcCase != CrcCase::Off && t == 2 && lba >= 52200) --relative;
        if (crcCase == CrcCase::BadClock && lba == 52278) relative -= 2;
        if (recovery == Recovery::BoundaryHole && pause) ++relative;
        if (recovery == Recovery::BoundaryHole && focusMissing == starts[1] &&
            !focused && t == 1 && !pause) relative = 0;
        if (alignedQ) {
            if (t == 4 || t == 9) { if (pause) relative = 0; }
            if ((lba >= 63309 && lba <= 63311) || (lba >= 130964 && lba <= 130966)) --relative;
        }
        if ((recovery == Recovery::FrozenPause || recovery == Recovery::AlignedSplit) && pause) relative = 0;
        if (recovery == Recovery::MixedReport) relative = 0; // no usable running clock
        if (recovery == Recovery::MixedTiming && pause) ++relative; // ends at 1
        if (recovery == Recovery::LateBadTime && lba == opening) ++relative;
        if (recovery == Recovery::BadCountdown && pause) relative += 3;
        if (recovery == Recovery::BadElapsed && lba == index01(1) + 3) ++relative;
        if (recovery == Recovery::NoisyCountdown && lba == index01(1) - 6) ++relative;
        if (recovery == Recovery::DistantNoise && t == 1 && relative >= 20) relative = 0;
        if (recovery == Recovery::SplitElapsed && t == 1 && !pause && relative % 2) ++relative;
        if (recovery == Recovery::FrozenClock || recovery == Recovery::ModeSplit ||
            recovery == Recovery::ModeHoles || recovery == Recovery::FormattedOnly ||
            recovery == Recovery::OneMode || recovery == Recovery::CancelMode ||
            recovery == Recovery::ReportedStarts) relative = 0;
        BuildPositionQ(q, 0, static_cast<BYTE>(t + 1), pause ? 0 : 1,
            static_cast<BYTE>(relative / 4500), static_cast<BYTE>(relative / 75 % 60),
            static_cast<BYTE>(relative % 75),
            static_cast<BYTE>(absolute / 4500), static_cast<BYTE>(absolute / 75 % 60),
            static_cast<BYTE>(absolute % 75));
        if (prefix) {
            const DWORD start = starts[0];
            if ((firstCase == FirstCase::Contrary && !raw && audio && lba == start) ||
                (firstCase == FirstCase::LateTransition && lba == 65)) {
                q[2] = 0;
                SubchannelFillCRC(q);
            }
            if (firstCase == FirstCase::WrongClock && lba == start + 1) {
                q[5] = 2;
                SubchannelFillCRC(q);
            }
            if (firstCase == FirstCase::NoClock || (firstCase == FirstCase::Frozen && pause)) {
                q[3] = q[4] = q[5] = 0;
                SubchannelFillCRC(q);
            }
            if (firstCase == FirstCase::DiscMcn) {
                // Drive G: December 13 scan, including the actual CRC words.
                constexpr PregapCrc::Packet mcn{0x02,0x00,0x75,0x67,0x72,0x29,0x72,0x60,0,0x31,0x0f,0x89};
                constexpr PregapCrc::Packet zero{1,1,1,0,0,0,0,0,2,0x32,0x4c,0x39};
                if (lba == 31) std::copy(mcn.begin(),mcn.end(),q);
                else if (lba == 32) std::copy(zero.begin(),zero.end(),q);
                else if (lba < 31) { q[5] = BinToBcd(static_cast<BYTE>(32 - lba)); SubchannelFillCRC(q); }
            }
            if (lba == 31 && firstCase == FirstCase::CorruptMcn) {
                EncodeMCN(q,"0075677229726",31);
                q[10] ^= 1;
            }
            if (lba == 31 && (firstCase == FirstCase::Isrc || firstCase == FirstCase::OmittedIsrc ||
                              firstCase == FirstCase::MalformedIsrc)) {
                EncodeISRC(q,"US9AZ2600123",31);
                if (firstCase == FirstCase::OmittedIsrc) {
                    if (raw) continue;
                    q[10] = q[11] = 0;
                }
                if (firstCase == FirstCase::MalformedIsrc) { q[6] = 0xfa; SubchannelFillCRC(q); }
            }
            if (firstCase == FirstCase::NoCrc && !raw) q[10] = q[11] = 0;
            if (raw && firstCase >= FirstCase::RawHole && firstCase <= FirstCase::OneSpeed &&
                lba == (firstCase == FirstCase::RawStart ? start : start - 1)) {
                if (firstCase == FirstCase::BadAddress) { q[9] = 0x30; SubchannelFillCRC(q); }
                if (firstCase == FirstCase::Checksum || firstCase == FirstCase::ChecksumMatch) q[11] ^= 1;
                else q[8] ^= 0x10;
                if (firstCase == FirstCase::TwoBits || (firstCase == FirstCase::Split && count == 7)) q[9] ^= 2;
            }
        }
        if (boundaryCode != BoundaryCode::None) {
            const DWORD target = fault == Fault::LastMissing ? starts[1] - 1 :
                fault == Fault::ShortBeforeMissing ? starts[1] - gaps[1] - 1 : starts[1];
            if (lba == target + (boundaryCode == BoundaryCode::OtherSlot ? 1u : 0u)) {
                const auto frame = static_cast<BYTE>(lba % 75);
                if (boundaryCode == BoundaryCode::Isrc) EncodeISRC(q, "US9AZ2600123", frame);
                else EncodeMCN(q, "0075677229726", frame);
                if (boundaryCode == BoundaryCode::BadCrc) q[10] ^= 1;
                if (boundaryCode == BoundaryCode::OmittedCrc) q[10] = q[11] = 0;
                if (boundaryCode == BoundaryCode::BadEncoding) { q[1] = 0xFA; SubchannelFillCRC(q); }
                if (boundaryCode == BoundaryCode::WrongFrame) { q[9] = 0x12; SubchannelFillCRC(q); }
                if (boundaryCode == BoundaryCode::Split && !raw) EncodeMCN(q, "1234567890123", frame);
            }
            if (lba == target + 2 && (boundaryCode == BoundaryCode::MixedError ||
                (boundaryCode == BoundaryCode::TransientError && speed == 2))) q[10] ^= 1;
        }
        if (recovery == Recovery::BadRelativeBCD && !pause) { q[5] = 0x1a; SubchannelFillCRC(q); }
        if (recovery == Recovery::PauseDelayed && lba == edge(1)) {
            if (!raw || count != 3 || first != lba + 2) q[10] ^= 1;
            else ++correctedTailReads;
        }
        if (recovery == Recovery::Logged19) {
            // Missing Q addresses from the D: 4x and 8x Track 13 sweeps.
            static const std::set<DWORD> rejected = {139437,139460,139496,139537,139637,139651,
                139737,139765,139780,139837,139861,139879,139915,139916,139929,139937,139987};
            static const std::set<DWORD> otherRejected = {85137,85181,85219,85237,85271,85320,
                157537,157585,157633,157637,157697,157737,206749,206780,206805,206837,206919,206927,206937};
            if ((rejected.contains(lba) && !(lba == 139987 && speed == 8)) ||
                otherRejected.contains(lba)) q[10] ^= 1;
        }
        if (latePause && recovery <= Recovery::LateCancel && ((lba + 1 == opening && !(recovery == Recovery::LateOpposingQ && speed == 8)) ||
            (recovery == Recovery::LateTwoHoles && lba + 2 == opening) ||
            (recovery == Recovery::LateNoGapStart && lba == opening))) q[10] ^= 1;
        if (latePause && recovery >= Recovery::LateDirect &&
            (lba == opening + 6 || lba == starts[1] - 12)) q[10] ^= 1;
        if (recovery == Recovery::BadCRC) q[10] ^= 1;
        if (recovery == Recovery::CopiedDisc && speed == 2 && lba == starts[4] - gaps[4]) q[10] ^= 1;
        if (recovery == Recovery::BoundaryHole && lba == focusMissing && nonPosition) {
            if (raw) q[10] ^= 1;
            else { q[0] = 2; SubchannelFillCRC(q); }
        }
        if (lba == starts[1] - gaps[1]) {
            if (recovery == Recovery::POnly || (recovery == Recovery::PGuided && count != 3))
                q[10] ^= 1;
            if (recovery == Recovery::CalibratedHole) {
                if (count == 5 && first == lba + 1) ++correctedTailReads;
                else if (count != 11 && count != 3) q[10] ^= 1;
            }
        }
        if (recovery == Recovery::BadBCD) { q[9] = 0x1a; SubchannelFillCRC(q); }
        if (crcCase != CrcCase::Off && lba == 52280) BoundaryPacket(q,raw,audio,count);
        BYTE* sub = static_cast<BYTE*>(output) + stride * i + (audio ? AUDIO_SECTOR_SIZE : 0);
        if (raw) {
            BYTE packed[96]{};
            const bool beforeLoggedGap = alignedQ &&
                ((lba >= 63309 && lba <= 63311) || (lba >= 130964 && lba <= 130966));
            bool pHigh = beforeLoggedGap || q[2] == 0;
            if (recovery == Recovery::Logged19) {
                pHigh = false;
                for (size_t j = 1; j < starts.size(); ++j)
                    if (lba > edge(j) && lba <= starts[j]) pHigh = true;
            }
            if (latePause) {
                const bool riseLate = recovery != Recovery::LateFallOnly;
                const bool fallLate = recovery != Recovery::LateRiseOnly &&
                    !(recovery == Recovery::LateOneSpeed && speed == 8);
                pHigh = lba >= opening + riseLate && lba < index01(1) + fallLate;
                if (recovery == Recovery::LateDirectBadEnd && lba == index01(1)) pHigh = false;
                if (recovery == Recovery::LateDirectBadRise && lba == opening + 1) pHigh = false;
            }
            BuildPackedSubchannel(packed, q, pHigh);
            InterleaveSubchannel(packed, sub);
            if (recovery == Recovery::PNoise || recovery == Recovery::CalibratedHole)
                for (int k = 0; k < 96; ++k) sub[k] = static_cast<BYTE>((sub[k] & 0x7f) | ((k % 2) << 7));
        } else {
            if (recovery == Recovery::QOnly) q[10] = q[11] = 0;
            std::copy_n(q, 12, sub);
        }
    }
    return true;
}

bool ScsiDrive::SendSCSI(void* command, BYTE, void* output, DWORD size, bool, DWORD) {
    auto* cdb = static_cast<const BYTE*>(command);
    if (cdb[0] != 0x43) throw std::runtime_error("Unexpected command in scanner test");
    if (cdb[2] != 0) return false; // Only a standard format-0 TOC is needed.
    auto* data = static_cast<BYTE*>(output);
    std::fill_n(data, size, BYTE{0});
    const auto length = 2 + (starts.size() + 1) * 8;
    data[0] = static_cast<BYTE>(length >> 8); data[1] = static_cast<BYTE>(length);
    data[2] = 1; data[3] = static_cast<BYTE>(starts.size());
    for (size_t i = 0; i <= starts.size(); ++i) {
        auto* entry = data + 4 + i * 8;
        entry[1] = fault == Fault::DataOnly ? 0x14 : 0x10;
        entry[2] = i == starts.size() ? 0xAA : static_cast<BYTE>(i + 1);
        const DWORD lba = i == starts.size() ?
            (playbackImage ? playbackImage->sectors : starts.back() + 3000) : starts[i];
        entry[4] = static_cast<BYTE>(lba >> 24); entry[5] = static_cast<BYTE>(lba >> 16);
        entry[6] = static_cast<BYTE>(lba >> 8); entry[7] = static_cast<BYTE>(lba);
    }
    return true;
}

static void TestCrcRecovery(OpticalDrive& drive, DiscInfo& disc, std::ostringstream& display,
    const ScanLogFixture& logs) {
    auto corrected = loggedDamage;
    corrected[8] = 0x39;
    const auto fix = PregapCrc::UniqueRepair(loggedDamage,52280);
    Expect("recorded packet has exactly the logged 0x29 to 0x39 correction with the original BC4D CRC",
        fix && fix->byte == 8 && fix->mask == 0x10 && fix->packet == corrected &&
        fix->track == 4 && fix->index == 0 && fix->relative == 25 &&
        SubchannelCRC16(corrected.data(),10) == 0x43b2);
    Expect("valid or displaced packets cannot become repairs",
        !PregapCrc::UniqueRepair(corrected,52280) && !PregapCrc::UniqueRepair(loggedDamage,52281));
    int singlesFixed = 0, pairsAccepted = 0;
    for (int i = 0; i < 96; ++i) {
        auto damaged = corrected;
        damaged[i / 8] ^= static_cast<BYTE>(1u << (i % 8));
        const auto answer = PregapCrc::UniqueRepair(damaged,52280);
        if (answer && answer->packet == corrected) ++singlesFixed;
        for (int j = i + 1; j < 96; ++j) {
            auto pair = damaged;
            pair[j / 8] ^= static_cast<BYTE>(1u << (j % 8));
            if (PregapCrc::UniqueRepair(pair,52280)) ++pairsAccepted;
        }
    }
    Expect("one-bit search covers all 96 bits of the captured Q word", singlesFixed == 96);
    Expect("all 4560 two-bit corruptions of the captured Q word are rejected", pairsAccepted == 0);
    for (auto [offset, value] : {std::pair{0,0x41}, {1,0x00}, {2,0xfa}, {4,0x60}, {5,0x75},
                                {6,0x01}, {7,0xae}, {8,0x60}, {9,0x75}}) {
        auto bad = corrected;
        bad[offset] = static_cast<BYTE>(value);
        SubchannelFillCRC(bad.data());
        bad[3] ^= 1;
        Expect("structurally invalid packet rejected after mathematical repair byte " + std::to_string(offset),
            !PregapCrc::UniqueRepair(bad,52280));
    }
    PregapCrc::Consensus votes;
    for (int i = 0; i < 6; ++i) votes.Observe(loggedDamage,52280,1);
    votes.Observe(loggedDamage,52277,7);
    Expect("repeated identical layouts cannot vote twice", !votes.Ready());
    votes.Observe(loggedDamage,52272,9);
    Expect("three distinct raw layouts agree", votes.Ready());

    reportRoot = logs.root / L"CRC recovery";
    auto run = [&](CrcCase scenario, bool unknown = false, int seed = 0, int rawShift = 0) {
        Reset({32,14937,29797,52305,63312}, {32,10,0,24,3});
        recovery = Recovery::LoggedLateQ;
        crcCase = scenario;
        crcRawShift = rawShift;
        crcUnknown = unknown;
        sampleSeed = seed;
        display.str("");
        disc = {};
        return drive.ReadTOC(disc) && speed == 0 && disc.tracks.size() == 5 &&
            disc.tracks[3].startLBA == 52305 && disc.tracks[3].index01LBA == 52305 &&
            disc.tracks[2].endLBA + 1 == disc.tracks[3].pregapLBA;
    };
    for (bool unknown : {false,true}) {
        Expect(unknown ? "recover an unknown gap from the four logged packets" :
                         "correct track 4 from 24 to 25 frames using the four logged packets",
            run(CrcCase::Logged,unknown,12) && !audioProbes && disc.tracks[2].endLBA == 52279 &&
            disc.tracks[3].qIndexes && disc.tracks[3].qIndexes->index00LBA == 52280 &&
            disc.tracks[3].qIndexes->index01LBA == 52305 &&
            disc.tracks[2].qIndexes && disc.tracks[2].qIndexes->index01LBA == 29802 &&
            disc.tracks[4].startLBA == 63312 && disc.tracks[4].pregapLBA == 63309);
        const auto log = ReadLog(ReportedLog());
        Expect("original and corrected raw Q stay in the log, outside the direct vote history",
            log.find("CRC candidate at LBA 52280 from 4 raw layouts") != std::string::npos &&
            log.find("original=01040000002500112905bc4d corrected=01040000002500113905bc4d") != std::string::npos &&
            log.find("byte[8] xor=0x10") != std::string::npos &&
            log.find("Q boundary 52280 to 52305 (25 frames)") != std::string::npos &&
            log.find("# Q-boundary-v1 ") == std::string::npos);
        const auto output = display.str();
        Expect("the player assessment distinguishes corrected Q packets from Q confirmation",
            disc.tracks[3].pregapStatus == PregapStatus::CrcRecovered &&
            disc.tracks[2].pregapStatus == PregapStatus::QConfirmed &&
            PlayerCompatibility::Inspect(disc).repaired == 1);
        Expect("only the CRC-recovered row and summary reach the console",
            output.find("Track  4: 0:25 ( 25 frames) [CRC-recovered]") != std::string::npos &&
            output.find("1 CRC-recovered") != std::string::npos && output.find("LBA") == std::string::npos &&
            output.find("bc4d") == std::string::npos && output.find("CRC candidate") == std::string::npos &&
            output.find("Track  3: 0:02 (  2 frames) [Q-confirmed]") != std::string::npos);
    }
    for (int shift : {-4, -2, 2, 4}) {
        Expect("calibrated raw slot recovers the logical 25-frame gap at shift " + std::to_string(shift),
            run(CrcCase::Logged,false,0,shift) && disc.tracks[3].pregapLBA == 52280 &&
            disc.tracks[3].qIndexes && disc.tracks[3].qIndexes->index00LBA == 52280 &&
            disc.pregapDiagnostics.find("Requested LBA " + std::to_string(52280 + shift) + " in ") != std::string::npos &&
            disc.pregapDiagnostics.find("CRC candidate at LBA 52280 from 4 raw layouts") != std::string::npos &&
            display.str().find("Track  4: 0:25 ( 25 frames) [CRC-recovered]") != std::string::npos);
    }
    Expect("a repair matching only the shifted command slot fails the logical address check",
        run(CrcCase::WrongLba,false,0,1) && disc.tracks[3].pregapLBA == 52281 && !disc.tracks[3].qIndexes &&
        disc.pregapDiagnostics.find("no unique one-bit position repair at the exact target LBA") != std::string::npos);
    for (auto same : {CrcCase::ChecksumRawOnly, CrcCase::ChecksumOmitted}) {
        Expect(same == CrcCase::ChecksumRawOnly ? "raw retry alone cannot corroborate a checksum-only repair" :
                                                  "formatted Q without a CRC cannot corroborate a checksum repair",
            run(same) && disc.tracks[3].pregapLBA == 52281 && !disc.tracks[3].qIndexes &&
            disc.pregapDiagnostics.find("checksum-only change without matching") != std::string::npos &&
            display.str().find("Track  4: 0:24 ( 24 frames) [unverified]") != std::string::npos &&
            display.str().find("checksum-only") == std::string::npos);
    }
    Expect("two contrary formats without CRC block the fallback and cannot confirm a repair",
        run(CrcCase::BothChecksumsOmitted) && disc.tracks[3].pregapLBA == 52305 && !disc.tracks[3].qIndexes &&
        disc.tracks[3].pregapUnresolved &&
        disc.pregapDiagnostics.find("repeated contrary Q at LBA 52280") != std::string::npos &&
        display.str().find("Track  4: --:--             [conflicting]") != std::string::npos &&
        display.str().find("CRC-recovered") == std::string::npos);
    for (auto mode : {CrcCase::ChecksumQOnly, CrcCase::ChecksumAudioQ}) {
        Expect(mode == CrcCase::ChecksumQOnly ? "matching CRC-checked Q-only confirms a checksum repair" :
                                               "matching CRC-checked audio+Q confirms a checksum repair",
            run(mode) && disc.tracks[3].pregapLBA == 52280 &&
            disc.pregapDiagnostics.find("byte[11] xor=0x01") != std::string::npos &&
            display.str().find("Track  4: 0:25 ( 25 frames) [CRC-recovered]") != std::string::npos);
    }
    Expect("a repair can also identify the last previous-track sector and confirm 24 frames",
        run(CrcCase::Previous) && disc.tracks[3].pregapLBA == 52281 &&
        display.str().find("0:24 ( 24 frames) [CRC-recovered]") != std::string::npos);
    for (auto bad : {CrcCase::TooFew, CrcCase::Split, CrcCase::MultiBit, CrcCase::WrongLba,
                     CrcCase::WrongCount, CrcCase::WrongTrack, CrcCase::Metadata, CrcCase::ChecksumOnly,
                     CrcCase::MissingNeighbor, CrcCase::BadClock, CrcCase::DirectConflict}) {
        Expect("reject unsafe correction and retain measured fallback " + std::to_string(int(bad)),
            run(bad) && disc.tracks[3].pregapLBA == 52281 && !disc.tracks[3].qIndexes &&
            !disc.tracks[3].pregapUnresolved &&
            display.str().find("Track  4: 0:24 ( 24 frames) [unverified]") != std::string::npos &&
            display.str().find("CRC-recovered") == std::string::npos);
    }
    Expect("a failed repair cannot create a marker on an unknown track",
        run(CrcCase::MultiBit,true) && disc.tracks[3].pregapLBA == 52305 &&
        disc.tracks[3].pregapUnresolved &&
        display.str().find("Track  4: --:--             [unknown]") != std::string::npos);
    Expect("direct current Q takes priority over a competing damaged packet",
        run(CrcCase::DirectWins,false,21) && disc.tracks[3].pregapLBA == 52281 &&
        display.str().find("Track  4: 0:24 ( 24 frames) [Q-confirmed]") != std::string::npos &&
        disc.pregapDiagnostics.find("CRC candidate") == std::string::npos);
    Expect("a different earlier direct measurement vetoes the repair for matching audio and TOC",
        run(CrcCase::Logged,false,21) && !disc.tracks[3].qIndexes &&
        disc.pregapDiagnostics.find("conflicting prior direct boundary") != std::string::npos);
    Expect("interrupted CRC validation commits no marker, log or subsequent reads",
        !run(CrcCase::Cancel) && g_interrupt.IsInterrupted() && !readsAfterCancel && !hiddenCalls &&
        speed == 0 && notices.str().empty() && disc.tracks[2].endLBA == 52304 &&
        !disc.tracks[3].qIndexes);
    reportRoot = logs.root;
}

static void TestFocusedRecovery(OpticalDrive& drive, DiscInfo& disc, std::ostringstream& display,
    const ScanLogFixture& logs) {
    // Replay the missing frame 25 sectors before the TOC. Only the
    // dedicated final pass can read it in this fixture.
    auto prepareHole = [&](DWORD actual, unsigned formats, int seed, bool measured = true) {
        Reset({0,52305}, {0,actual}, measured ? Fault::None : Fault::LaterQMissing);
        if (measured) initialGap = 24;
        recovery = Recovery::BoundaryHole;
        readableModes = formats;
        sampleSeed = seed;
        display.str("");
        disc = {};
    };
    auto scanHole = [&](wchar_t letter) {
        drive.GetDriveRef().Open(letter);
        return drive.ReadTOC(disc) && focused && speed == 0 && blocks <= 384 &&
            disc.tracks[1].startLBA == 52305 && disc.tracks[1].index01LBA == 52305 &&
            disc.tracks[0].endLBA + 1 == disc.tracks[1].pregapLBA;
    };
    reportRoot = logs.root / L"focused";
    prepareHole(24,7,1);
    Expect("targeted verification recovers track 4's missing previous-program frame",
        scanHole(L'G') && disc.tracks[1].pregapLBA == 52281 &&
        display.str().find("0:24 ( 24 frames) [Q-confirmed]") != std::string::npos &&
        display.str().find("Focused") == std::string::npos && display.str().find("LBA") == std::string::npos &&
        display.str().find("CRC") == std::string::npos && display.str().find("Q-boundary") == std::string::npos);
    const auto focusedLog = ReadLog(ReportedLog());
    Expect("four read alignments reached the missing address in all formats",
        std::all_of(alignmentSeen.begin(),alignmentSeen.end(),[](bool value) { return value; }) &&
        focusedLog.find("Focused boundary at LBA 52280") != std::string::npos &&
        focusedLog.find("Confirmed by 3 current format(s)") != std::string::npos &&
        focusedLog.find("Requested LBA 52280 in 52280+5: validated") != std::string::npos &&
        focusedLog.find("Requested LBA 52280 in 52277+7: validated") != std::string::npos &&
        focusedLog.find("Requested LBA 52280 in 52272+9: validated") != std::string::npos);
    Expect("cache eviction exceeds capacity with distinct reads and approaches from both sides",
        seeks.size() == 6 && seeks[0] < 52200 && seeks[2] > 52380 && distantReads.size() >= 5 &&
        distantReads[0].first + distantReads[0].second == distantReads[1].first &&
        (distantReads[0].second + distantReads[1].second) * AUDIO_SECTOR_SIZE > 64 * 1024 &&
        focusedLog.find("read past reported capacity") != std::string::npos);
    prepareHole(25,7,2);
    Expect("direct Q can extend the tentative 24-frame gap by exactly one",
        scanHole(L'G') && disc.tracks[1].pregapLBA == 52280 &&
        display.str().find("0:25 ( 25 frames) [Q-confirmed]") != std::string::npos);
    prepareHole(24,7,3,false);
    Expect("unknown gap gets the same automatic targeted recovery",
        scanHole(L'G') && disc.tracks[1].pregapLBA == 52281 && !audioProbes &&
        display.str().find("0:24 ( 24 frames)") != std::string::npos);
    prepareHole(24,7,9);
    focusMissing = 52305;
    Expect("a focused INDEX 01 retry checks the entire 24-frame gap back to INDEX 00",
        scanHole(L'G') && disc.tracks[1].qIndexes && disc.tracks[1].pregapLBA == 52281 &&
        disc.pregapDiagnostics.find("Focused boundary at LBA 52305 (range 52277-") != std::string::npos);
    prepareHole(24,7,4);
    nonPosition = true;
    Expect("invalid CRC and ADR metadata remain forensic evidence only",
        scanHole(L'G') && !disc.tracks[1].qIndexes &&
        display.str().find("[unverified]") != std::string::npos &&
        disc.pregapDiagnostics.find("CRC mismatch ADR=1 Q=") != std::string::npos &&
        disc.pregapDiagnostics.find("non-position ADR=2 Q=") != std::string::npos &&
        disc.pregapDiagnostics.find("CRC stored=") != std::string::npos &&
        disc.pregapDiagnostics.find("absolute(raw BCD)=") != std::string::npos);
    prepareHole(24,7,5);
    oppose = true;
    Expect("a conflicting third targeted mode vetoes two matching modes",
        scanHole(L'G') && !disc.tracks[1].qIndexes &&
        disc.pregapDiagnostics.find("Focused reads disagree") != std::string::npos);
    prepareHole(24,1,6);
    Expect("one mode records a direct observation but cannot certify the measurement",
        scanHole(L'G') && display.str().find("[unverified]") != std::string::npos &&
        ReadLog(ReportedLog()).find("# Q-boundary-v1 ") != std::string::npos);
    {
        const auto history = reportRoot / L"history-validation";
        fs::create_directories(history);
        const auto key = PregapHistory::Key(disc,2,1,2);
        const auto row = PregapHistory::Observation(key,52281,52305,1,L'G');
        const std::string head = "# OptiScan pregap diagnostics\n";
        const std::string tail = std::string("\n") + PregapHistory::Footer + "\n";
        const auto lookup = [&]() {
            return PregapHistory::Lookup(history,key,52281,52305,[] { return false; });
        };
        std::ofstream(history / L"Pregap_incomplete.log") << head << row << '\n';
        std::ofstream(history / L"Pregap_damaged.log") << head << row << 'X' << tail;
        std::ofstream(history / L"Pregap_duplicate.log") << head << row << '\n' << row << tail;
        std::ofstream(history / L"Pregap_old.log") << head << "Track  2: 0:24 [verified]" << tail;
        Expect("damaged, incomplete, duplicated and legacy rows cannot corroborate Q",
            !lookup().agrees && !lookup().conflict);
        auto other = disc;
        ++other.leadOutLBA;
        std::ofstream(history / L"Pregap_other.log") << head <<
            PregapHistory::Observation(PregapHistory::Key(other,2,1,2),52281,52305,1,L'G') << tail;
        other = disc;
        ++other.tracks[0].session;
        std::ofstream(history / L"Pregap_session.log") << head <<
            PregapHistory::Observation(PregapHistory::Key(other,2,1,2),52281,52305,1,L'G') << tail;
        Expect("lead-out or session differences veto a match even with matching audio hashes",
            !lookup().agrees && !lookup().conflict);
        std::ofstream(history / L"Pregap_valid.log") << head << row << tail;
        Expect("a complete direct observation is recognized in the same directory",
            lookup().agrees && lookup().modes == 1 && !lookup().conflict);
        const auto large = history / L"Pregap_large.log";
        const auto opposing = PregapHistory::Observation(key,52280,52305,2,L'H');
        const auto writeLarge = [&](const std::string& rows) {
            std::ofstream file(large, std::ios::binary);
            file << head << std::string(4 * 1024 * 1024, 'x') << '\n' << PregapHistory::Section
                << '\n' << rows << tail;
        };
        writeLarge(opposing);
        Expect("a conflicting direct observation in a large log still vetoes confirmation",
            lookup().agrees && lookup().conflict);
        writeLarge(row + "\n" + opposing);
        Expect("duplicate observations in a large log cannot supply a vote or veto",
            lookup().modes == 1 && !lookup().conflict);
        writeLarge(opposing + "X");
        Expect("a damaged observation in a large log cannot override the valid file",
            lookup().modes == 1 && !lookup().conflict);
    }
    prepareHole(24,2,7);
    Expect("same TOC with different audio cannot borrow a previous vote",
        scanHole(L'H') && display.str().find("[unverified]") != std::string::npos);
    prepareHole(24,0,6);
    Expect("matching history never substitutes for a new direct read",
        scanHole(L'H') && !disc.tracks[1].qIndexes && display.str().find("[unverified]") != std::string::npos);
    prepareHole(24,2,6);
    sampleShift = 2;
    cacheKB = 0;
    Expect("another drive and format can corroborate a prior read despite a small sample offset",
        scanHole(L'H') && display.str().find("[Q-confirmed]") != std::string::npos &&
        disc.pregapDiagnostics.find("Matching prior scan from G:") != std::string::npos &&
        disc.pregapDiagnostics.find("reported 0 KiB, unconfirmed") != std::string::npos);
    prepareHole(25,4,6);
    Expect("conflicting cross-drive observation cannot decide between 24 and 25 frames",
        scanHole(L'I') && !disc.tracks[1].qIndexes &&
        disc.pregapDiagnostics.find("Conflicting earlier boundary") != std::string::npos);
    prepareHole(24,1,8);
    Expect("first same-drive observation stays provisional", scanHole(L'G') && !disc.tracks[1].qIndexes);
    prepareHole(24,1,8);
    cacheKB = 0;
    Expect("unconfirmed eviction cannot make a same-format replay independent",
        scanHole(L'G') && !disc.tracks[1].qIndexes &&
        disc.pregapDiagnostics.find("lacks an independent read") != std::string::npos);
    prepareHole(24,1,8);
    Expect("a later scan of the same disc after cache eviction can corroborate one current mode",
        scanHole(L'G') && disc.tracks[1].qIndexes &&
        disc.pregapDiagnostics.find("and a prior scan") != std::string::npos);
    prepareHole(24,1,0);
    Expect("silent audio never qualifies as a disc identity",
        scanHole(L'G') && !disc.tracks[1].qIndexes &&
        disc.pregapDiagnostics.find("# Q-boundary-v1 ") == std::string::npos);
    prepareHole(24,1,8);
    failEviction = true;
    Expect("failed distant reads do not authorize reuse or erase the fallback",
        scanHole(L'G') && display.str().find("[unverified]") != std::string::npos &&
        disc.pregapDiagnostics.find("reported 64 KiB, unconfirmed") != std::string::npos);
    for (bool early : {false,true}) {
        prepareHole(24,7,1);
        cancelEviction = early;
        cancelFocused = !early;
        Expect("cancelled final pass publishes no log or marker " + std::to_string(early),
            !scanHole(L'G') && g_interrupt.IsInterrupted() && speed == 0 && !readsAfterCancel &&
            notices.str().empty() && !hiddenCalls && !disc.tracks[1].qIndexes);
    }
    reportRoot = logs.root;
    drive.GetDriveRef().Open(0);
}

static void TestFirstTrackRecovery(OpticalDrive& drive, DiscInfo& disc, std::ostringstream& display,
    const ScanLogFixture& logs) {
    reportRoot = logs.root / L"Track 1";
    auto run = [&](FirstCase scenario, DWORD start = 32, int seed = 0, int rate = 0) {
        Reset({start,3000}, {start,150});
        firstCase = scenario;
        firstSpeed = rate;
        recovery = Recovery::Good;
        sampleSeed = seed;
        display.str("");
        disc = {};
        return drive.ReadTOC(disc) && speed == 0 && logReadyBeforeHidden && disc.tracks.size() == 2 &&
            disc.tracks[0].startLBA == start && disc.tracks[0].index01LBA == start &&
            disc.tracks[0].pregapLBA == 0 && !disc.tracks[0].qIndexes && disc.tracks[0].endLBA == 2849 &&
            disc.tracks[1].pregapLBA == 2850 && disc.tracks[1].index01LBA == 3000;
    };
    auto status = [&](const char* label) {
        return display.str().find(std::string("Track  1: 0:32 ( 32 frames) [") + label + "]") != std::string::npos;
    };
    Expect("verified first gap needs one exact anchor and no advanced recovery",
        run(FirstCase::Off) && anchorReads == 1 && !prefixReads && slowdowns == 1 && status("verified"));
    Expect("matching labels displaced by one frame cannot verify the wrong Track 1 start",
        run(FirstCase::FastShift) && anchorReads == 1 && blocks && status("TOC only") &&
        disc.pregapDiagnostics.find("anchor mismatch at Q LBA 32 displacement=-1") != std::string::npos &&
        disc.pregapDiagnostics.find("first INDEX 01 LBA 33") != std::string::npos);
    for (auto faultCase : {FirstCase::FastBadCrc, FirstCase::FastBadClock})
        Expect("bad anchor CRC or clock routes to independent verification " + std::to_string(int(faultCase)),
            run(faultCase) && anchorReads == 1 && blocks && status("Q-confirmed"));
    Expect("the zero-gap fast path validates only LBA zero",
        run(FirstCase::Off,0) && anchorReads == 1 && !prefixReads && slowdowns == 1 &&
        display.str().find("Track  1: 0:00 (  0 frames) [verified]") != std::string::npos);
    Expect("a verified first track can have a known zero-length gap without qIndexes",
        PlayerCompatibility::Inspect(disc).audioTracks.at(1).gap==0u);
    Expect("first track recovers after the basic check fails at LBA 31",
        run(FirstCase::Clean) && status("Q-confirmed") && prefixReads > 0 && prefixReads <= 79 &&
        std::all_of(firstCoverage.begin(), firstCoverage.end(), [](bool read) { return read; }) &&
        readsAtSpeed.size() == 3 && sweepReads.size() == 3 && !readsAtSpeed[2].empty());
    {
        const auto layout=PlayerCompatibility::Inspect(disc);
        const auto map=layout.ListeningMap(layout.checkTracks);
        const auto html=ListeningChecklist::Page("",layout.checkTracks,map,false,false,false,false);
        Expect("recovered Track 1 shows its verified 32-frame interval and from-stop instruction",
            !disc.tracks.front().qIndexes && map.at(1).gap==32u && map.at(1).fromStop &&
            html.find("32-frame pregap after advanced recovery")!=html.npos &&
            html.find("Start Track 1 from stop")!=html.npos);
    }
    const auto text = ReadLog(ReportedLog());
    Expect("pregap logs keep the history header and identify the running build before the scan data",
        text.starts_with(PregapHistory::Header) && text.find(BuildInfo::Current().log)<text.find("# === Pregap scan ===") &&
        text.find(BuildInfo::Current().log)==text.rfind(BuildInfo::Current().log));
    Expect("Track 1 log records both sides, packets, clocks and every read format",
        text.find("First track pass 1 LBA 31 Q unavailable") != std::string::npos &&
        text.find("scanning LBA 0-106") != std::string::npos &&
        text.find("Requested LBA 31") != std::string::npos && text.find("Requested LBA 32") != std::string::npos &&
        text.find("CRC stored=") != std::string::npos && text.find("relative(raw BCD)") != std::string::npos &&
        text.find("raw P-W requested 2x") != std::string::npos && text.find("Q-only requested 4x") != std::string::npos &&
        text.find("audio+Q requested 8x") != std::string::npos && text.find("LBA 32 track=1 index=1 relative=0f") != std::string::npos);
    Expect("Track 1 console stays one row with only the summary count",
        display.str().find("Track  1:") == display.str().rfind("Track  1:") &&
        display.str().find("TOC: 2 tracks | 1 Q-confirmed") != std::string::npos &&
        display.str().find("LBA") == std::string::npos && display.str().find("calibration") == std::string::npos);
    Expect("Track 1 calibration follows each format and speed", run(FirstCase::Shifted) && status("Q-confirmed") &&
        disc.pregapDiagnostics.find("raw P-W requested 4x calibration=-2") != std::string::npos &&
        disc.pregapDiagnostics.find("Q-only requested 2x calibration=-4") != std::string::npos &&
        disc.pregapDiagnostics.find("Requested LBA 34") != std::string::npos);
    Expect("a displaced LBA 93 does not suppress local CRC recovery at 31",
        run(FirstCase::DistantOffset) && status("CRC-recovered") &&
        disc.pregapDiagnostics.find("CRC-recovered LBA 31") != std::string::npos);
    Expect("Track 1 CRC recovery warns without flagging an inter-track recovery",
        disc.subchannelWarnings && disc.subchannelWarnings->crcRepair == std::vector<int>{1} &&
        disc.subchannelWarnings->advancedRecovery.empty() &&
        display.str().find("[WARN] Subchannel anomalies | CRC repair: 1") != std::string::npos);
    Expect("Track 1 CRC repair suggests testing only",
        display.str().find("Further testing recommended") != std::string::npos &&
        display.str().find("Replacement disc recommended") == std::string::npos);
    Expect("a split offset inside the calibration window supplies no raw repair votes",
        run(FirstCase::LocalSplit) && status("TOC only") &&
        disc.pregapDiagnostics.find("raw P-W requested 4x calibration=unavailable") != std::string::npos);
    Expect("a TOC-only first track does not display a confirmed gap",
        !PlayerCompatibility::Inspect(disc).audioTracks.at(1).gap);
    Expect("Track 1 TOC-only fallback offers a conditional timing check",
        display.str().find("If exact Track 1 timing matters") != std::string::npos);
    for (int rate : {2,4,8}) {
        Expect("all four raw layouts and fresh validation with only " + std::to_string(rate) + "x working",
            run(FirstCase::OneSpeed,32,0,rate) && status("CRC-recovered") &&
            disc.pregapDiagnostics.find("CRC at LBA 31 from 4 raw layouts") != std::string::npos &&
            disc.pregapDiagnostics.find("Fresh raw P-W requested " + std::to_string(rate) + "x") != std::string::npos);
    }
    Expect("three remaining layouts can recover when the only working speed loses its primary request",
        run(FirstCase::FirstLayoutFails) && status("CRC-recovered") &&
        disc.pregapDiagnostics.find("CRC at LBA 31 from 3 raw layouts") != std::string::npos);
    Expect("both CRC-checked formatted modes can work without raw P-W", run(FirstCase::NoRaw) && status("Q-confirmed"));
    Expect("a contrary index outside the immediate boundary still blocks Track 1 recovery",
        run(FirstCase::LateTransition) && status("TOC only") &&
        disc.pregapDiagnostics.find("Last INDEX 00 LBA 65") != std::string::npos);
    Expect("a frozen countdown requires a direct transition with running elapsed time",
        run(FirstCase::Frozen) && status("Q-confirmed"));
    for (auto scenario : {FirstCase::MissingLast, FirstCase::MissingStart, FirstCase::MissingBoth}) {
        Expect("timing verification with missing Track 1 boundary sector(s) " + std::to_string(int(scenario)),
            run(scenario,32,17) && status("reconstructed") &&
            disc.pregapDiagnostics.find("Countdown and elapsed clocks agree") != std::string::npos &&
            disc.pregapDiagnostics.find(PregapHistory::Prefix) == std::string::npos);
    }
    for (auto scenario : {FirstCase::RawHole, FirstCase::RawStart, FirstCase::RawShifted, FirstCase::ChecksumMatch}) {
        Expect("fresh Track 1 CRC repair with valid neighbors " + std::to_string(int(scenario)),
            run(scenario,32,18) && status("CRC-recovered") &&
            disc.pregapDiagnostics.find("corrected=") != std::string::npos &&
            disc.pregapDiagnostics.find("Fresh raw P-W") != std::string::npos &&
            disc.pregapDiagnostics.find(PregapHistory::Prefix) == std::string::npos &&
            display.str().find("1 CRC-recovered") != std::string::npos);
    }
    for (auto scenario : {FirstCase::WrongClock, FirstCase::NoClock, FirstCase::Contrary, FirstCase::NoCrc,
                          FirstCase::RawOnly, FirstCase::BadAddress, FirstCase::TwoBits, FirstCase::Split,
                          FirstCase::Checksum, FirstCase::MissingNeighbor}) {
        Expect("retain 32 TOC frames for weak or conflicting Track 1 evidence " + std::to_string(int(scenario)),
            run(scenario) && status("TOC only") && display.str().find("CRC-recovered") == std::string::npos);
    }
    for (DWORD first : {0u,1u,2u,75u})
        Expect("bounded verification at Track 1 origin " + std::to_string(first),
            run(FirstCase::Clean,first) && display.str().find("[Q-confirmed]") != std::string::npos);
    Expect("long first gap needs matching labels and an exact raw TOC anchor",
        run(FirstCase::Off,95) && display.str().find("Track  1: 1:20 ( 95 frames) [verified]") != std::string::npos);
    Expect("missing Q at a long first gap retains the TOC without entering the short-gap sweep",
        run(FirstCase::Clean,76) && prefixReads == 1 &&
        display.str().find("Track  1: 1:01 ( 76 frames) [TOC only]") != std::string::npos);
    Expect("silent audio disables Track 1 scan history", run(FirstCase::RawOnly) && status("TOC only") &&
        disc.pregapDiagnostics.find(PregapHistory::Prefix) == std::string::npos);
    Expect("one direct mode saves one Track 1 observation", run(FirstCase::RawOnly,32,50) && status("TOC only") &&
        ReadLog(ReportedLog()).find(PregapHistory::Prefix) != std::string::npos);
    Expect("multiple speeds and repeats of one format cannot vote twice",
        run(FirstCase::RawOnly,32,50) && status("TOC only"));
    Expect("different Track 1 content cannot reuse a matching TOC",
        run(FirstCase::QOnly,32,51) && status("TOC only"));
    Expect("a matching earlier Track 1 observation can supply the other format",
        run(FirstCase::QOnly,32,50) && status("Q-confirmed") &&
        disc.pregapDiagnostics.find("Prior Track 1 observation") != std::string::npos);
    {
        const std::string tag = PregapHistory::Prefix;
        const auto at = disc.pregapDiagnostics.find(tag);
        if (at != std::string::npos) {
            const auto from = at + tag.size();
            const auto key = disc.pregapDiagnostics.substr(from, disc.pregapDiagnostics.find(' ',from) - from);
            std::ofstream(reportRoot / "PregapLogs" / "Pregap_opposing.log")
                << "# OptiScan pregap diagnostics\n" << PregapHistory::Observation(key,0,33,1,L'G')
                << '\n' << PregapHistory::Footer << '\n';
        }
        Expect("conflicting prior Track 1 observation vetoes otherwise matching evidence",
            run(FirstCase::Clean,32,50) && status("TOC only") &&
            disc.pregapDiagnostics.find("Conflicting prior Track 1 boundary") != std::string::npos);
    }
    // Use only production-created logs for the whole sequence. The TOC
    // and the two audio fingerprints stay fixed while the observed Q changes.
    Expect("Track 1 history starts with a single direct observation at 32",
        run(FirstCase::RawOnly,32,123) && status("TOC only"));
    Expect("the scanner records a direct opposing boundary without moving the TOC",
        run(FirstCase::OpposingStart,32,123) && status("TOC only") &&
        ReadLog(ReportedLog()).find("Direct Track 1 observation at LBA 33") != std::string::npos &&
        disc.pregapDiagnostics.find(PregapHistory::Prefix) != std::string::npos);
    Expect("direct Track 1 discrepancy warns once while leaving the TOC start at 32",
        disc.subchannelWarnings && disc.subchannelWarnings->tocQMismatch == std::vector<int>{1} &&
        display.str().find("[WARN] Subchannel anomalies | TOC/Q mismatch: 1") != std::string::npos &&
        display.str().find("[WARN]") == display.str().rfind("[WARN]") &&
        ReadLog(ReportedLog()).find("TOC/Q mismatch: 1") != std::string::npos);
    Expect("the real intervening 33-frame scan vetoes a later 32-frame historical confirmation",
        run(FirstCase::QOnly,32,123) && status("TOC only") &&
        disc.pregapDiagnostics.find("Conflicting prior Track 1 boundary") != std::string::npos);
    Expect("historical evidence alone cannot create a current Track 1 mismatch",
        disc.subchannelWarnings && disc.subchannelWarnings->tocQMismatch.empty());
    Expect("silent audio still reports a direct mismatch without publishing a history vote",
        run(FirstCase::OpposingStart) && status("TOC only") && disc.subchannelWarnings &&
        disc.subchannelWarnings->tocQMismatch == std::vector<int>{1} &&
        disc.pregapDiagnostics.find(PregapHistory::Prefix) == std::string::npos);
    Expect("inferred opposing timing cannot create a persistent veto",
        run(FirstCase::UncertainStart,32,124) && status("TOC only") &&
        disc.pregapDiagnostics.find(PregapHistory::Prefix) == std::string::npos);
    Expect("an inferred start cannot trigger a direct Track 1 discrepancy",
        disc.subchannelWarnings && disc.subchannelWarnings->tocQMismatch.empty());
    Expect("an isolated contradictory mode cannot create a history record",
        run(FirstCase::Contrary,32,125) && status("TOC only") &&
        disc.pregapDiagnostics.find(PregapHistory::Prefix) == std::string::npos);
    Expect("split Track 1 evidence cannot trigger a direct discrepancy",
        disc.subchannelWarnings && disc.subchannelWarnings->tocQMismatch.empty());
    Expect("the recorded G: MCN and INDEX 01 packets still reconstruct a 32-frame gap",
        run(FirstCase::DiscMcn,32,88) && status("reconstructed") &&
        disc.pregapDiagnostics.find("MCN=0075677229726 frame=31 (CRC valid)") != std::string::npos &&
        disc.pregapDiagnostics.find("010101000000000002324c39") != std::string::npos &&
        disc.pregapDiagnostics.find("absolute(raw BCD)=00:02:32") != std::string::npos &&
        disc.pregapDiagnostics.find("67:72:29") == std::string::npos &&
        disc.pregapDiagnostics.find("60:00:31") == std::string::npos &&
        disc.pregapDiagnostics.find(PregapHistory::Prefix) == std::string::npos &&
        display.str().find("MCN") == std::string::npos);
    Expect("ISRC diagnostics decode letters and digits without manufacturing an INDEX 00",
        run(FirstCase::Isrc) && status("reconstructed") &&
        disc.pregapDiagnostics.find("ISRC=US9AZ2600123 frame=31 (CRC valid)") != std::string::npos &&
        display.str().find("ISRC") == std::string::npos);
    Expect("bad catalog CRC prevents decoding", run(FirstCase::CorruptMcn) &&
        disc.pregapDiagnostics.find("MCN (CRC mismatch)") != std::string::npos &&
        disc.pregapDiagnostics.find("MCN=") == std::string::npos);
    Expect("omitted formatted CRC cannot validate metadata", run(FirstCase::OmittedIsrc) &&
        disc.pregapDiagnostics.find("ISRC (CRC omitted)") != std::string::npos &&
        disc.pregapDiagnostics.find("ISRC=") == std::string::npos);
    Expect("malformed BCD with a good CRC cannot create a plausible ISRC", run(FirstCase::MalformedIsrc) &&
        disc.pregapDiagnostics.find("ISRC (invalid encoding)") != std::string::npos &&
        disc.pregapDiagnostics.find("ISRC=") == std::string::npos);
    Expect("a repaired Track 1 packet cannot supply a history vote",
        run(FirstCase::RawOnly,32,18) && status("TOC only"));
    Reset({32,14937,29797,52305,63312}, {32,10,0,24,3});
    recovery = Recovery::LoggedLateQ;
    crcCase = CrcCase::Logged;
    firstCase = FirstCase::MissingBoth;
    disc = {};
    display.str("");
    Expect("Track 1 reconstruction coexists with the recorded 25-frame Track 4 CRC recovery",
        drive.ReadTOC(disc) && status("reconstructed") && disc.tracks[3].pregapLBA == 52280 &&
        display.str().find("Track  4: 0:25 ( 25 frames) [CRC-recovered]") != std::string::npos &&
        display.str().find("1 reconstructed | 1 Q-confirmed | 1 CRC-recovered") != std::string::npos);
    Expect("Track 1 cancellation restores speed without follow-up reads, a marker or a report",
        !run(FirstCase::Cancel) && g_interrupt.IsInterrupted() && speed == 0 && !readsAfterCancel &&
        !hiddenCalls && notices.str().empty() && disc.pregapDiagnostics.empty() &&
        disc.tracks[0].pregapLBA == 0 && disc.tracks[0].index01LBA == 32);
    reportRoot = logs.root;
}

static void TestLargeHistory(OpticalDrive& drive, DiscInfo& disc, std::ostringstream& display,
    const ScanLogFixture& logs) {
    reportRoot = logs.root / L"large history";
    std::vector<DWORD> positions{32}, lengths{32};
    for (DWORD i = 1; i < 42; ++i) {
        positions.push_back(3000 * i);
        lengths.push_back(10);
    }
    auto scan = [&](FirstCase mode) {
        Reset(positions, lengths);
        firstCase = mode;
        if (mode == FirstCase::RawOnly) initialFault = InitialFault::DelayedAudioBlocks;
        recovery = Recovery::Good;
        sampleSeed = 50;
        display.str("");
        disc = {};
        return drive.ReadTOC(disc) && logReadyBeforeHidden && speed == 0;
    };
    Expect("delayed audio blocks keep the complete large log and a single direct Track 1 mode",
        scan(FirstCase::RawOnly) && fs::file_size(ReportedLog()) > 4 * 1024 * 1024 &&
        disc.pregapDiagnostics.find("Rejected raw P-W at LBA") != std::string::npos &&
        disc.pregapDiagnostics.find(PregapHistory::Prefix) != std::string::npos &&
        display.str().find("Track  1: 0:32 ( 32 frames) [TOC only]") != std::string::npos);
    const auto large = ReportedLog();
    Expect("a different format can confirm Track 1 using a completed log over 4 MiB",
        scan(FirstCase::QOnly) && display.str().find("Track  1: 0:32 ( 32 frames) [Q-confirmed]") != std::string::npos &&
        disc.pregapDiagnostics.find("Prior Track 1 observation") != std::string::npos);
    if (fs::is_regular_file(large)) {
        fs::resize_file(large, fs::file_size(large) - 1);
        Expect("a truncated large log cannot corroborate the remaining single format",
            scan(FirstCase::QOnly) && display.str().find("Track  1: 0:32 ( 32 frames) [TOC only]") != std::string::npos);
    }
    reportRoot = logs.root;
}

static void PlayerAssessmentTests() {
    using namespace PlayerCompatibility;
    {
        struct Reader {
            bool change=false, mixedCountdown=false, flipPass=false, lastZero=false;
            int commands=0;
            bool GetModePage2A(std::vector<BYTE>& page) {page.resize(14);page[13]=16;return true;}
            bool ReadSectorsAudioOnly(DWORD,DWORD,BYTE*) {return true;}
            std::vector<ScsiDrive::QPosition> ReadPregapQBlock(DWORD at,DWORD,ScsiDrive::PregapRead,
                                                                ScsiDrive::PregapReadStats&) {
                ++commands;
                const int offset=lastZero || (mixedCountdown && at==999) || (flipPass && commands>4);
                return {{at,at<990 ? 1 : 2,at<990 || at>=1000 ? 1 : 0,0,
                         at<990 ? int(at) : at<1000 ? int(1000-at)-offset : int(change),true}};
            }
        } reader;
        DiscInfo disc;
        disc.mediaIdentity=MediaIdentity{1,1};
        disc.leadOutLBA=2000;
        disc.tracks.resize(2);
        disc.tracks[0].trackNumber=1;
        disc.tracks[0].endLBA=989;
        auto& t=disc.tracks[1];
        t.trackNumber=2;t.startLBA=t.index01LBA=1000;t.endLBA=1999;t.pregapLBA=990;
        auto run=[&](bool same,bool cancel){return BoundaryRescan::Run(reader,disc,{2},[&]{return same;},[&]{return cancel;});};
        const auto valid=run(true,false);
        Expect("focused rereads retain both sides and the final pause countdown without changing layout",
            valid && !valid->conflict && valid->text.find("4/4 addresses agree twice")!=std::string::npos &&
            reader.commands==8 && t.pregapLBA==990);
        reader.change=true;
        const auto conflict=run(true,false);
        Expect("a conflicting position holds writing, cancellation and swaps discard the result",
            conflict && conflict->conflict && !run(false,false) && !run(true,true) && reader.commands==16);
        reader={}; reader.lastZero=true;
        const auto zero=run(true,false);
        reader={}; reader.mixedCountdown=true;
        const auto mixed=run(true,false);
        reader={}; reader.flipPass=true;
        const auto flipped=run(true,false);
        Expect("zero and one countdown conventions are valid but cannot change within or between passes",
            zero && !zero->conflict && mixed && mixed->conflictingTracks==std::vector<int>{2} &&
            flipped && flipped->conflict);
        reader={};
        const auto swapped=BoundaryRescan::Run(reader,disc,{2},[&]{return reader.commands<4;},[]{return false;});
        Expect("media change between focused passes discards the first pass", !swapped && reader.commands==4);
        t.pregapStatus=PregapStatus::Verified;
        t.probeHistory.focusedConflict=true;
        const auto flagged=Inspect(disc);
        Expect("a focused conflict identifies the affected track and withholds copy timing",
            flagged.checkTracks==std::vector<int>{2} && flagged.conflicting &&
            Assess(flagged,25,true,{}).copy==Copy::Hold);
        DiscAdvice::Starts groups;
        groups.Add({3,DiscAdvice::Priority::Active,"shift",2,5,4});
        groups.Add({3,DiscAdvice::Priority::Active,"shift",4,8,5});
        Expect("overlapping observations count the same LBA once",groups.items.front().count==7);
        groups.Add({3,DiscAdvice::Priority::Active,"shift",7,12,2});
        Expect("sparse overlapping observations omit unknown totals",groups.items.front().Describe().find("positions")==std::string::npos);
        const auto html=ListeningChecklist::Page("<test>",{1,2},flagged.ListeningMap({1,2}),true,true,false,false);
        Expect("offline checklist preserves scope and escapes text",
            html.find("&lt;test&gt;")!=html.npos && html.find("selected>Recorded copy")!=html.npos &&
            html.find("Track 2</legend>")!=html.npos && html.find("scanned disc only")!=html.npos &&
            html.find("Verify uncertain timing")!=html.npos);
    }
    {
        auto changed=DiscAdvice::BurnMismatch;
        changed.matchedSource=true;
        changed.timingWarning=changed.confirmedTimingDifference=true;
        changed.starts.Add({2,DiscAdvice::Priority::Active,"recorded INDEX 01",101,101,1,1});
        const auto report=Report({},3,false,changed);
        Expect("confirmed post-burn timing mismatch preserves audio match on the recorded disc",
            report.find("MATCHED WRITE SOURCE")!=report.npos && report.find("Track seeking risk    HIGH")!=report.npos &&
            report.find("Tracks to test        2")!=report.npos && report.find("reference SUB")==report.npos);
        DiscAdvice::Starts missing;
        missing.MarkMissing(2);
        changed.starts.Merge(missing);
        const auto defect=Report({},3,false,changed);
        Expect("a missing recorded track replaces an earlier test and suppresses general playback prompts",
            changed.starts.Tracks().empty() && defect.find("Recording defect - Track 2")!=defect.npos &&
            defect.find("Tracks to test")==defect.npos && defect.find("regular CD player")==defect.npos);
        changed.starts.Add({3,DiscAdvice::Priority::Active,"recorded start differs"});
        const auto remaining=changed.starts.Tracks();
        const auto map=Layout{}.ListeningMap(remaining,changed.starts);
        const auto mixed=Report({},3,false,changed);
        const auto sheet=ListeningChecklist::Page(mixed,remaining,map,true,false,false,true);
        Expect("a selectable track after a missing one starts from stop in report and checklist",
            remaining==std::vector<int>{3} && map.size()==1 && map.at(3).fromStop &&
            mixed.find("Start Track 3 from stop")!=mixed.npos &&
            sheet.find("Start Track 3 from stop, then select Track 3")!=sheet.npos &&
            sheet.find("track-2")==sheet.npos && sheet.find("Play through from Track 2")==sheet.npos);
        auto audioOnly=DiscAdvice::AudioDisagreement;
        audioOnly.timingWarning=true;
        audioOnly.starts.Add({3,DiscAdvice::Priority::Recovered,"Recovered Q",123});
        Expect("audio differences alone cannot turn a recovered start into a confirmed shift",
            Assess({},3,false,audioOnly).risk==Risk::Moderate);
    }
    DiscInfo sample;
    sample.tracks.resize(2);
    sample.tracks[0].trackNumber = 1;
    sample.tracks[1].trackNumber = 2;
    sample.tracks[0].pregapStatus = PregapStatus::Verified;
    auto assess = [&](PregapStatus status) {
        sample.tracks[1].pregapStatus = status;
        return Assess(Inspect(sample), 25, true, std::nullopt);
    };
    for (auto status : {PregapStatus::Verified, PregapStatus::NoGap}) {
        const auto a = assess(status);
        Expect("verified audio boundaries and measured zeros have low seek risk",
            a.risk == Risk::Low && a.copy == Copy::Backup && !a.replace);
    }
    for (auto status : {PregapStatus::QConfirmed, PregapStatus::Reconstructed,
                        PregapStatus::Recovered, PregapStatus::CrcRecovered}) {
        const auto a = assess(status);
        Expect("a recovered boundary suggests testing and a generated playback image",
            a.risk == Risk::Moderate && a.copy == Copy::Playback && !a.replace &&
            Inspect(sample).checkTracks == std::vector<int>{2});
    }
    sample.tracks[0].pregapStatus = PregapStatus::CrcRecovered;
    Expect("two CRC repairs raise seek risk without inferring audio damage",
        assess(PregapStatus::CrcRecovered).risk == Risk::High && !Inspect(sample).probeFailed);
    Expect("unverified timing postpones writing even with multiple warnings",
        assess(PregapStatus::Unverified).copy == Copy::Hold && Inspect(sample).SensitiveTracks() == 2);
    sample.tracks[0].pregapStatus = PregapStatus::TocOnly;
    Expect("a TOC-only first track calls for a timing check",
        assess(PregapStatus::Verified).risk == Risk::Moderate &&
        Inspect(sample).checkTracks == std::vector<int>{1});
    sample.tracks[0].pregapStatus = PregapStatus::Verified;
    for (auto status : {PregapStatus::Unknown, PregapStatus::Conflicting, PregapStatus::Overlap}) {
        const auto a = assess(status);
        Expect("unresolved boundaries withhold the generated image and write",
            a.risk == Risk::High && a.copy == Copy::Hold && !a.replace);
    }
    Expect("missing timing does not become a verified zero",
        assess(PregapStatus::NotScanned).risk == Risk::NotAssessed);
    sample.tracks[1].pregapStatus = PregapStatus::Verified;
    sample.subchannelWarnings.emplace().tocQMismatch.push_back(2);
    Expect("independent TOC/Q warning survives a verified row",
        Assess(Inspect(sample),25,true,{}).risk == Risk::Moderate);
    sample.subchannelWarnings.reset();
    sample.tracks[1].hasPreemphasis = true;
    const auto layout = Inspect(sample);
    const auto failure = Assess(layout, 10, true, DiscAdvice::ReadFailures);
    std::ostringstream settings;
    PrintCopy(settings, layout, failure);
    Expect("audio problems have independent risk and strict extraction settings",
        failure.risk == Risk::Low && failure.replace && settings.str().find("Secure - Paranoid") != std::string::npos &&
        settings.str().find("decline SAO") != std::string::npos);
    sample.tracks[1].isAudio = false;
    Expect("mixed sessions cannot offer an audio-only playback image",
        Assess(Inspect(sample),25,true,{}).copy == Copy::Mixed);
    sample.sessionCount = 2;
    sample.tracks[1].session = 2;
    Expect("an enhanced disc copies the audio session only",
        Inspect(sample).firstSession && !Inspect(sample).mixed && Inspect(sample).audio == 1);
    DiscInfo album;
    album.tracks.resize(23);
    for (int i=0; i<23; ++i) {
        album.tracks[i].trackNumber=i+1;
        album.tracks[i].pregapStatus=PregapStatus::QConfirmed;
    }
    album.tracks[10].pregapStatus=PregapStatus::Unknown;
    album.tracks[21].pregapStatus=PregapStatus::Conflicting;
    const auto albumLayout=Inspect(album);
    std::ostringstream tracks;
    PrintTracks(tracks,albumLayout.checkTracks);
    Expect("every suspect track is shown, with late unresolved starts first and long lists wrapped",
        tracks.str()=="Tracks to test        11, 22, 1, 2, 3, 4, 5, 6, 7, 8,\n"
                      "                      9, 10, 12, 13, 14, 15, 16, 17, 18, 19,\n"
                      "                      20, 21, 23\n");
}

int main(int argc, char** argv) {
    // Feed the browser regression test a full-length production checklist.
    if (argc==2 && std::strcmp(argv[1],"--listening-checklist")==0) {
        DiscInfo disc;
        for (int n=1; n<=99; ++n) {
            auto& t=disc.tracks.emplace_back();
            t.trackNumber=n;
            t.pregapStatus=PregapStatus::Verified;
            t.probeHistory.advanced=true;
            t.startLBA=t.index01LBA=32+(n-1)*3000;
            t.pregapLBA=t.startLBA-32;
            if (n>1) t.qIndexes=QTrackIndexes{t.pregapLBA,t.startLBA};
        }
        const auto layout=PlayerCompatibility::Inspect(disc);
        std::cout << ListeningChecklist::Page("Simulated disc",layout.checkTracks,
            layout.ListeningMap(layout.checkTracks),false,false,false,false);
        return 0;
    }
    PlayerAssessmentTests();
    {
        using std::chrono::seconds;
        const std::chrono::steady_clock::time_point start{};
        PregapBudget blind(start), corroborating(start);
        Expect("inconclusive scans retain the original track timeout",
            !blind.Expired(start+seconds(14)) && blind.Expired(start+seconds(15)) && !blind.Extended());
        corroborating.ObserveBoundary();
        Expect("a candidate earns time for independent reads only when needed",
            !corroborating.Expired(start+seconds(14)) && !corroborating.Extended() &&
            !corroborating.Expired(start+seconds(15)) && corroborating.Extended());
        corroborating.ObserveBoundary();
        Expect("further boundary passes cannot restart the 30 second budget",
            !corroborating.Expired(start+seconds(29)) && corroborating.Expired(start+seconds(30)));
    }
    ScanLogFixture logs;
    std::ostringstream display;
    auto* previousOutput = std::cout.rdbuf(display.rdbuf());
    const std::vector<DWORD> supplied{0,145,118,143,140,135,208,172,212,205,183,200,0,107,132,120,212,120,213,198,235};
    std::vector<DWORD> positions;
    for (size_t i = 0; i < supplied.size(); ++i) positions.push_back(static_cast<DWORD>(i * 3000));
    Reset(positions, supplied);
    recovery = Recovery::Good;
    DiscInfo disc; OpticalDrive drive;
    Expect("supplied 21-track scan succeeds", drive.ReadTOC(disc));
    Expect("normal prescan stores all 21 real timing results for the player assessment",
        PlayerCompatibility::Inspect(disc).assessed == 21 &&
        PlayerCompatibility::Inspect(disc).checkTracks.empty());
    const auto firstLog = ReportedLog();
    const auto firstText = ReadLog(firstLog);
    Expect("one completed scan saves a readable log before hidden-track detection without copying",
        logReadyBeforeHidden && disc.readLog.empty() && logs.Count() == 1 &&
        firstLog.parent_path() == logs.root / L"PregapLogs" && firstLog.extension() == L".log" &&
        firstLog.filename().wstring().starts_with(L"Pregap_") &&
        firstText.find("# === Pregap scan ===") != std::string::npos &&
        firstText.find("TOC: 21 tracks") != std::string::npos &&
        firstText.find("1=0 2=3000") != std::string::npos && firstText.find("lead-out=63000") != std::string::npos);
    for (size_t i = 0; i < supplied.size(); ++i) {
        Expect("supplied track " + std::to_string(i + 1), disc.tracks[i].index01LBA - disc.tracks[i].pregapLBA == supplied[i]);
    }
    std::ofstream("pregap-supplied-display.txt") << display.str();
    std::ofstream("pregap-supplied-reads.txt") << singles << ' ' << voted << '\n';
    std::cerr << "Supplied disc: " << singles << " single reads, " << voted << " voted reads\n";
    Expect("clean scan records empty warning groups without a console or log warning",
        disc.subchannelWarnings && disc.subchannelWarnings->advancedRecovery.empty() &&
        disc.subchannelWarnings->crcRepair.empty() && disc.subchannelWarnings->tocQMismatch.empty() &&
        disc.subchannelWarnings->conflictingPregaps.empty() &&
        display.str().find("[WARN]") == std::string::npos && firstText.find("[WARN]") == std::string::npos);
    constexpr auto further = "Further testing recommended";
    constexpr auto replace = "Replacement disc recommended";
    auto testingOnly = [&] {
        const auto text = display.str();
        return text.find(further) != text.npos && text.find(further) == text.rfind(further) &&
            text.find(replace) == text.npos && disc.pregapDiagnostics.find(further) != text.npos &&
            ReadLog(ReportedLog()).find(further) != text.npos;
    };
    Expect("no action for verified pregaps and a confirmed zero",
        display.str().find(further) == std::string::npos && display.str().find(replace) == std::string::npos &&
        firstText.find(further) == std::string::npos && firstText.find(replace) == std::string::npos);
    Expect("original track display", display.str().find("  Track  2: 1:70 (145 frames) [verified]\n") != std::string::npos);
    Expect("first track status on the same row", display.str().find("  Track  1: 0:00 (  0 frames) [verified]\n") != std::string::npos);
    if (argc > 1) { std::cout.rdbuf(previousOutput); return failures ? 1 : 0; }
    Expect("coarse samples and voted blocks bound initial scan cost",
        singles <= 420 && initialBlocks > 0 && initialBlocks < 240);
    Expect("each adjacent track receives two independent boundary passes",
        blocks < 520 && slowdowns == 20 && edgeReads == 40);

    for (DWORD gap : {0u,1u,2u,3u,150u,151u,435u,449u,450u,451u,465u,600u,900u,1500u,2999u}) GapCase(gap);
    GapCase(150, Fault::FalseCoarse);
    GapCase(0, Fault::FalseCoarse);
    GapCase(0, Fault::Separated);
    GapCase(0, Fault::RetrySeparated);
    GapCase(150, Fault::InteriorMissing);
    GapCase(600, Fault::LongWindowMissing);
    GapCase(1500, Fault::LongWindowMissing);
    GapCase(1, Fault::ShortEndMissing, 0);
    GapCase(2, Fault::ShortBeforeMissing, 0);
    GapCase(2, Fault::ShortWrongBefore, 0);

    Reset({0,3000}, {0,150}, Fault::NoQ);
    disc = {}; Expect("unreadable Q scan completes", drive.ReadTOC(disc));
    Expect("trusted track 1 TOC remains zero when Q fails", disc.tracks[0].index01LBA == 0);
    auto laterReads = [](int rate) {
        return std::count_if(readsAtSpeed[rate].begin(), readsAtSpeed[rate].end(), [](DWORD at) { return at > 106; });
    };
    Expect("unreadable Track 1 is bounded and leaves the later track's original 40 probes intact",
        slowdowns == 2 && laterReads(2) == 16 && laterReads(4) == 14 && laterReads(8) == 10 &&
        blocks > 40 && blocks <= 120 && audioProbes == 8 && speed == 0);
    Expect("unknown is reported separately from zero", display.str().find("[unknown]") != std::string::npos);
    Expect("Copy Disc sees the unresolved boundary even though its extraction start equals the TOC",
        disc.tracks[1].pregapUnresolved && disc.tracks[1].pregapLBA == disc.tracks[1].startLBA);

    // Same pattern of failures as the 12-track report. The five previously
    // unknown durations are synthetic fixtures, not guesses about that CD.
    const std::vector<DWORD> twelve{32,7,21,25,2,40,73,45,0,37,95,1};
    positions.clear();
    for (size_t t = 0; t < twelve.size(); ++t) positions.push_back(t ? DWORD(t * 3000) : 32);
    Reset(positions, twelve, Fault::FiveFailures);
    recovery = Recovery::Good;
    display.str("");
    disc = {};
    Expect("12-track selective recovery plus six verifications",
        drive.ReadTOC(disc) && slowdowns == 11 && speed == 0 && audioProbes == 0);
    Expect("confirmed zero and successful recoveries remain usable in Copy Disc",
        disc.tracks.size() == twelve.size() && disc.tracks[8].qIndexes &&
        disc.tracks[8].qIndexes->index00LBA == disc.tracks[8].qIndexes->index01LBA &&
        std::none_of(disc.tracks.begin(), disc.tracks.end(), [](const auto& t) { return t.pregapUnresolved; }));
    {
        using namespace PlayerCompatibility;
        const auto layout=Inspect(disc);
        const auto report=Report(layout,34,true,DiscAdvice::Clean);
        const auto map=layout.ListeningMap(layout.checkTracks);
        const auto html=ListeningChecklist::Page(report,layout.checkTracks,map,false,false,false,false);
        std::vector<int> highlighted;
        for (auto& [n,mark] : map) if (mark.test) highlighted.push_back(n);
        Expect("track diagram uses every audio track but only highlights the five recovered starts",
            map.size()==twelve.size() && highlighted==layout.checkTracks &&
            html.find("<span>8</span><a href=\"#track-9\"")!=html.npos &&
            html.find("Zero gap confirmed after advanced recovery")!=html.npos &&
            html.find("21-frame pregap after advanced recovery")!=html.npos &&
            html.find("Play through from Track 8, then select Track 9")!=html.npos);
        auto mixedDisc=disc;
        mixedDisc.tracks[1].isAudio=false;
        const auto sparse=Inspect(mixedDisc);
        const auto subset=sparse.ListeningMap(sparse.checkTracks);
        Expect("diagram skips non-audio numbers and avoids suggesting a transition from a data track",
            !subset.contains(2) && subset.at(3).fromStop && !subset.at(12).fromStop);
        const auto mixedReport=Report(sparse,25,true,{});
        const auto mixedSheet=ListeningChecklist::Page(mixedReport,sparse.checkTracks,subset,false,false,false,false);
        Expect("mixed-mode playback instructions agree in text and HTML for both kinds of start",
            mixedReport.find("Start Track 3 from stop.")!=mixedReport.npos &&
            mixedReport.find("For the other listed tracks, play through from the preceding audio track.")!=mixedReport.npos &&
            mixedSheet.find("Start Track 3 from stop, then select Track 3")!=mixedSheet.npos &&
            mixedSheet.find("Play through from Track 4, then select Track 5")!=mixedSheet.npos &&
            mixedSheet.find("Play through from Track 2")==mixedSheet.npos);
        const auto copy=Layout{}.ListeningMap({9,3});
        Expect("post-burn diagram never invents unobserved tracks or gap lengths",
            copy.size()==2 && !copy.at(9).gap && !copy.at(3).fromStop && copy.at(9).test);
        Expect("clean scan needs no listening diagram",layout.ListeningMap({}).empty());
        Expect("verified audio and a genuine zero gap retain all five recovered stereo checks",
            layout.checkTracks==std::vector<int>{3,5,9,10,12} &&
            Assess(layout,25,true,{}).risk==Risk::Moderate &&
            report.find("VERIFIED (AccurateRip)")!=report.npos && report.find("confirmed zero pregap")!=report.npos &&
            report.find("regular CD player")!=report.npos && disc.pregapAdvice->clean);
    }
    for (size_t t = 0; t < twelve.size(); ++t) {
        const auto& tr = disc.tracks[t];
        Expect("contiguous image, unchanged INDEX 01 track " + std::to_string(t + 1),
            tr.startLBA == positions[t] && tr.index01LBA == positions[t] &&
            tr.pregapLBA == positions[t] - twelve[t] && (!t || disc.tracks[t - 1].endLBA + 1 == tr.pregapLBA));
    }
    Expect("successful recovery stays in diagnostics including a confirmed zero",
        disc.subchannelWarnings && disc.subchannelWarnings->advancedRecovery.empty() &&
        disc.subchannelWarnings->crcRepair.empty() && disc.subchannelWarnings->tocQMismatch.empty() &&
        display.str().find("[WARN]") == std::string::npos &&
        disc.pregapDiagnostics.find("Track  9: starting advanced pregap recovery") != std::string::npos);
    Expect("distinct verified and zero messages", display.str().find("[recovered]") == std::string::npos &&
        display.str().find("[confirmed no pregap]") != std::string::npos);
    {
        std::istringstream rows(display.str());
        int trackRows = 0;
        for (std::string row; std::getline(rows, row); )
            if (row.starts_with("  Track ")) ++trackRows;
        Expect("one result per track without counting verified boundaries as recovered",
            trackRows == 12 && display.str().find("TOC: 12 tracks\n") != std::string::npos);
        Expect("technical details are available only in the log",
            display.str().find("Q scan:") == std::string::npos &&
            display.str().find("requesting 2x") == std::string::npos &&
            display.str().find("calibration") == std::string::npos &&
            disc.pregapDiagnostics.find("boundary passes agree") != std::string::npos);
    }
    // Check the combined display, including a TOC-only first track and
    // unresolved markers beside verified results.
    const std::vector<DWORD> mixed{32,10,0,24,0,40,73,45,3,0,95,5};
    Reset(positions, mixed);
    recovery = Recovery::MixedReport;
    display.str("");
    disc = {};
    Expect("mixed results stay aligned and summarize unreadable boundaries", drive.ReadTOC(disc) &&
        display.str().find("Track  1: 0:32 ( 32 frames) [TOC only]") != std::string::npos &&
        display.str().find("Track  3: 0:00 (  0 frames) [unverified]") != std::string::npos &&
        display.str().find("Track  4: 0:24 ( 24 frames) [unverified]") != std::string::npos &&
        display.str().find("Track  5: --:--             [unknown]") != std::string::npos &&
        display.str().find("Track  7: 0:73 ( 73 frames) [unverified]") != std::string::npos &&
        display.str().find("Track  9: 0:03 (  3 frames) [verified]") != std::string::npos &&
        display.str().find("Track 10: --:--             [unknown]") != std::string::npos &&
        display.str().find("Track 12: 0:05 (  5 frames) [verified]") != std::string::npos &&
        display.str().find("TOC: 12 tracks | 3 unverified | 2 unknown (sampled audio OK)") != std::string::npos);
    Expect("only unresolved tracks appear in the mixed scan warning",
        disc.subchannelWarnings && disc.subchannelWarnings->advancedRecovery == std::vector<int>{5,10} &&
        display.str().find("Unresolved Q readings: 5,10") != std::string::npos);
    for (size_t t = 1; t < mixed.size(); ++t) {
        const auto& tr = disc.tracks[t];
        Expect("mixed scan preserves image boundary for track " + std::to_string(t + 1),
            tr.startLBA == positions[t] && tr.index01LBA == positions[t] &&
            tr.pregapLBA == positions[t] - mixed[t] && disc.tracks[t - 1].endLBA + 1 == tr.pregapLBA);
    }
    std::ofstream("pregap-mixed-display.txt") << display.str();
    const auto mixedLog = ReportedLog();
    const auto mixedText = ReadLog(mixedLog);
    Expect("one path line points to the mixed scan log and earlier scans survive",
        mixedLog != firstLog && logReadyBeforeHidden && ReadLog(firstLog) == firstText &&
        mixedText.find("3 unverified | 2 unknown") != std::string::npos);
    Expect("standalone log includes normal, verification and failed reconstruction evidence",
        mixedText.find("Track  3 normal scan at LBA 6000 measured 0 frames") != std::string::npos &&
        mixedText.find("Track  5: --:--") != std::string::npos &&
        mixedText.find("Track 10: --:--") != std::string::npos &&
        mixedText.find("Stopped at LBA") != std::string::npos &&
        mixedText.find("Reconstruction forward") != std::string::npos &&
        mixedText.find("Reconstruction backward") != std::string::npos &&
        mixedText.find("Sampled audio readable") != std::string::npos &&
        display.str().find("normal scan at LBA") == std::string::npos &&
        display.str().find("Reconstruction") == std::string::npos);
    // Same missing anchors with synthetic countdowns on tracks 5 and 10.
    // These durations are test data only. Other track statuses must survive.
    auto timed = mixed;
    timed[4] = 17;
    timed[9] = 6;
    Reset(positions, timed);
    recovery = Recovery::MixedTiming;
    display.str("");
    disc = {};
    Expect("reconstruct unknown gaps and verify measured gaps with independent formats", drive.ReadTOC(disc) &&
        display.str().find("Track  5: 0:17 ( 17 frames) [reconstructed]") != std::string::npos &&
        display.str().find("Track 10: 0:06 (  6 frames) [reconstructed]") != std::string::npos &&
        display.str().find("Track  1: 0:32 ( 32 frames) [Q-confirmed]") != std::string::npos &&
        display.str().find("TOC: 12 tracks | 2 reconstructed | 3 Q-confirmed | 1 unverified") != std::string::npos &&
        display.str().find("Reconstruction") == std::string::npos &&
        display.str().find("[unknown]") == std::string::npos && !audioProbes);
    for (size_t t = 1; t < timed.size(); ++t) {
        const auto& tr = disc.tracks[t];
        Expect("reconstructed image continuity for track " + std::to_string(t + 1),
            tr.startLBA == positions[t] && tr.index01LBA == positions[t] &&
            tr.pregapLBA == positions[t] - timed[t] && disc.tracks[t - 1].endLBA + 1 == tr.pregapLBA);
    }
    auto reconstruct = [&](DWORD duration, int offset, Recovery method) {
        Reset({0,3000}, {0,duration}, Fault::LaterQMissing);
        recovery = method;
        startOffset = offset;
        disc = {};
        display.str("");
        return drive.ReadTOC(disc) && speed == 0 && blocks <= 384 &&
            disc.tracks[1].startLBA == 3000 && disc.tracks[1].index01LBA == 3000 &&
            disc.tracks[0].endLBA + 1 == disc.tracks[1].pregapLBA;
    };
    // 2026-12-21 18:18 D: scan. No Q at the last previous-program address.
    const std::vector<DWORD> toc19{0,14836,27117,37468,49517,57928,70959,85332,96477,105816,
        117278,128701,139942,157739,168571,177674,187589,198176,206951};
    std::vector<DWORD> gaps19(toc19.size(),204);
    gaps19[0] = 0;
    Reset(toc19,gaps19);
    recovery = Recovery::Logged19;
    display.str("");
    disc = {};
    bool layout19 = drive.ReadTOC(disc) && disc.tracks.size() == toc19.size() && speed == 0;
    for (size_t i = 0; layout19 && i < toc19.size(); ++i) {
        const auto& track = disc.tracks[i];
        layout19 = !track.pregapUnresolved && track.startLBA == toc19[i] && track.index01LBA == toc19[i] &&
            track.pregapLBA == toc19[i] - gaps19[i] && (!i || (track.qIndexes &&
            track.qIndexes->index00LBA == track.pregapLBA && track.qIndexes->index01LBA == toc19[i] &&
            disc.tracks[i-1].endLBA == track.pregapLBA - 1));
    }
    Expect("19-track disc restores the 204-frame Track 13 gap without moving any TOC split",
        layout19 && display.str().find("Track 13: 2:54 (204 frames) [reconstructed]") != std::string::npos &&
        display.str().find("[WARN]") == std::string::npos);
    Expect("the 19-track log retains the missing address and both calibrated reconstruction passes",
        disc.pregapDiagnostics.find("Stopped at LBA 139737") != std::string::npos &&
        disc.pregapDiagnostics.find("594 positions, P-guided=0, edge LBA 139738") != std::string::npos &&
        disc.pregapDiagnostics.find("595 positions, P-guided=0, edge LBA 139738") != std::string::npos &&
        disc.pregapDiagnostics.find("one-frame P delay") != std::string::npos &&
        disc.pregapDiagnostics.find("Independent raw P-W") == std::string::npos);
    Expect("corroborated one-frame P delay verifies the directly read boundaries on Tracks 8, 14 and 19",
        display.str().find("Track  8: 2:54 (204 frames) [verified]") != std::string::npos &&
        display.str().find("Track 14: 2:54 (204 frames) [verified]") != std::string::npos &&
        display.str().find("Track 19: 2:54 (204 frames) [verified]") != std::string::npos &&
        display.str().find("TOC: 19 tracks | 1 reconstructed") != std::string::npos);
    Expect("19 tracks prioritize reconstruction and keep all advanced recoveries",
        PlayerCompatibility::Inspect(disc).checkTracks==std::vector<int>{13,8,14,19});
    for (auto method : {Recovery::LateDirect,Recovery::LateDirectBadRise,Recovery::LateDirectBadEnd}) {
        const bool matched = method == Recovery::LateDirect;
        Expect("both P transitions must match before upgrading a directly recovered Q edge " + std::to_string(int(method)),
            reconstruct(204,0,method) && disc.tracks[1].pregapLBA == 2796 &&
            display.str().find(matched ? "204 frames) [verified]" : "204 frames) [recovered]") != std::string::npos &&
            (disc.pregapDiagnostics.find("P corroborates INDEX 00 with one-frame delay") != std::string::npos) == matched);
        Expect("both supported and unsupported P recovery require listening",
            PlayerCompatibility::Inspect(disc).checkTracks==std::vector<int>{2} &&
            disc.tracks[1].probeHistory.pSupported==matched);
    }
    Expect("a different duration also reconstructs with matching Q clocks and a delayed P window",
        reconstruct(137,0,Recovery::LatePause) && disc.tracks[1].pregapLBA == 2863 &&
        display.str().find("[reconstructed]") != std::string::npos && !audioProbes);
    for (auto bad : {Recovery::LateRiseOnly, Recovery::LateFallOnly, Recovery::LateOneSpeed,
                     Recovery::LateBadTime, Recovery::LateTwoHoles, Recovery::LateNoGapStart, Recovery::LateOpposingQ}) {
        Expect("one delayed P edge or inadequate Q evidence cannot set a marker " + std::to_string(int(bad)),
            reconstruct(204,0,bad) && disc.tracks[1].pregapUnresolved && !disc.tracks[1].qIndexes &&
            disc.tracks[1].pregapLBA == 3000 && display.str().find("[unknown]") != std::string::npos);
    }
    Expect("cancelling delayed P confirmation leaves no marker and restores speed",
        !reconstruct(204,0,Recovery::LateCancel) && g_interrupt.IsInterrupted() && speed == 0 &&
        !readsAfterCancel && !disc.tracks[1].qIndexes && notices.str().empty());
    for (int offset : {-75, -3, 1, 75}) {
        Expect("nearby INDEX 01 preserves TOC at offset " + std::to_string(offset),
            reconstruct(90, offset, Recovery::Good) &&
            disc.tracks[1].pregapLBA == static_cast<DWORD>(2910 + offset) &&
            display.str().find("[reconstructed]") != std::string::npos &&
            disc.pregapDiagnostics.find("(direct)") != std::string::npos);
    }
    for (DWORD length : {0u, 1u, 2u, 17u, 150u, 450u}) {
        Expect("reconstruct missing start for length " + std::to_string(length),
            reconstruct(length, 0, Recovery::MissingAnchor) && disc.tracks[1].pregapLBA == 3000 - length &&
            display.str().find("[reconstructed]") != std::string::npos &&
            disc.pregapDiagnostics.find("Q INDEX 01 3000 (relative time)") != std::string::npos &&
            !audioProbes);
    }
    Expect("opposite physical sweeps at independent speed requests",
        readsAtSpeed[4].size() > 2 && readsAtSpeed[8].size() > 2 &&
        std::is_sorted(readsAtSpeed[4].begin(), readsAtSpeed[4].end()) &&
        std::is_sorted(readsAtSpeed[8].rbegin(), readsAtSpeed[8].rend()));
    Expect("countdown and elapsed clock bridge seven absent frames",
        reconstruct(31, 0, Recovery::TimeHole) && disc.tracks[1].pregapLBA == 2969 &&
        disc.pregapDiagnostics.find("Q INDEX 01 3000 (relative time)") != std::string::npos);
    Expect("P calibrated away from absent anchor guides shifted raw Q rereads",
        reconstruct(42, 0, Recovery::PauseDelayed) && disc.tracks[1].pregapLBA == 2958 &&
        correctedTailReads == 2 && disc.pregapDiagnostics.find("P-guided=1") != std::string::npos);
    Expect("unavailable 4x still permits independent 8x and 2x confirmation",
        reconstruct(23, 0, Recovery::No4x) && disc.tracks[1].pregapLBA == 2977 &&
        disc.pregapDiagnostics.find("backward (requested 8x)") != std::string::npos &&
        disc.pregapDiagnostics.find("forward (requested 2x)") != std::string::npos);
    Expect("a single contrary pass still requires three agreeing observations",
        reconstruct(11, 0, Recovery::UnconfirmedOutlier) && disc.tracks[1].pregapLBA == 2989 &&
        disc.pregapDiagnostics.find("(requested 2x)") != std::string::npos);
    Expect("earlier voted positions survive a missing INDEX 01 in the same block",
        reconstruct(14, 0, Recovery::PartialConflict) && disc.tracks[1].pregapLBA == 3000 &&
        display.str().find("[unknown]") != std::string::npos &&
        disc.pregapDiagnostics.find("Earlier Q votes disagree at LBA 2985") != std::string::npos);
    // Without a readable anchor, the local clock must have a clear
    // majority. One anomalous elapsed frame used to kill the entire scan.
    Expect("one bad elapsed frame no longer defeats a consistent local clock",
        reconstruct(14, 0, Recovery::BadElapsed) && disc.tracks[1].pregapLBA == 2986 &&
        display.str().find("[reconstructed]") != std::string::npos &&
        disc.pregapDiagnostics.find("elapsed 15/16 at 3000") != std::string::npos &&
        disc.pregapDiagnostics.find("local timing consensus") != std::string::npos);
    Expect("an isolated countdown outlier is tolerated at a missing start",
        reconstruct(24, 0, Recovery::NoisyCountdown) && disc.tracks[1].pregapLBA == 2976 &&
        disc.pregapDiagnostics.find("countdown 15/16 at 2999") != std::string::npos);
    Expect("bad clocks far from both sides of INDEX 01 do not veto local timing",
        reconstruct(90, 0, Recovery::DistantNoise) && disc.tracks[1].pregapLBA == 2910 &&
        disc.pregapDiagnostics.find("elapsed 16/16 at 3000, countdown 16/16 at 2999") != std::string::npos);
    Expect("split elapsed origins cannot fill a missing INDEX 01",
        reconstruct(14, 0, Recovery::SplitElapsed) && disc.tracks[1].pregapLBA == 3000 &&
        disc.pregapDiagnostics.find("Rejected: split elapsed time votes") != std::string::npos);
    Expect("direct labels on both transitions survive a frozen relative clock",
        reconstruct(9, 2, Recovery::FrozenClock) && disc.tracks[1].pregapLBA == 2993 &&
        display.str().find("[reconstructed]") != std::string::npos &&
        disc.pregapDiagnostics.find("direct track/index transition") != std::string::npos &&
        disc.pregapDiagnostics.find("3 independent read modes agree") != std::string::npos);
    using Form = ScsiDrive::PregapRead;
    Expect("all three formats scan independently even if raw returns data",
        sweepReads[Form::RawPW] >= 3 * 39 && sweepReads[Form::QOnly] == 39 &&
        sweepReads[Form::AudioQ] == 39);
    const auto modeLog = ReadLog(ReportedLog());
    Expect("the saved report alone includes per-frame Q and P evidence and mode results",
        modeLog.find("Independent raw P-W") != std::string::npos &&
        modeLog.find("Independent Q-only") != std::string::npos &&
        modeLog.find("Independent audio+Q") != std::string::npos &&
        modeLog.find("LBA 2993 track=2 index=0 relative=0f displacement=0 P=pause") != std::string::npos &&
        modeLog.find("LBA 3002 track=2 index=1 relative=0f displacement=0 P=program") != std::string::npos &&
        modeLog.find("P=n/a") != std::string::npos &&
        display.str().find("Independent") == std::string::npos &&
        display.str().find("relative=") == std::string::npos && display.str().find("LBA") == std::string::npos);
    Expect("formatted Q and audio+Q can agree when raw lacks a usable start",
        reconstruct(9, 2, Recovery::FormattedOnly) && disc.tracks[1].pregapLBA == 2993 &&
        disc.pregapDiagnostics.find("2 independent read modes agree") != std::string::npos &&
        disc.pregapDiagnostics.find("LBA 3002 Q=missing") != std::string::npos);
    Expect("one complete mode is insufficient for direct recovery",
        reconstruct(9, 2, Recovery::OneMode) && disc.tracks[1].pregapLBA == 3000 &&
        disc.pregapDiagnostics.find("Insufficient independent modes (1/2)") != std::string::npos);
    Expect("never pool complementary partial modes to create a complete edge",
        reconstruct(9, 2, Recovery::ModeHoles) && disc.tracks[1].pregapLBA == 3000 &&
        disc.pregapDiagnostics.find("Insufficient independent modes (0/2)") != std::string::npos);
    Expect("a disagreeing third mode vetoes two apparently good transitions",
        reconstruct(9, 2, Recovery::ModeSplit) && disc.tracks[1].pregapLBA == 3000 &&
        disc.pregapDiagnostics.find("independent boundaries disagree") != std::string::npos);
    Expect("contradictory independent boundaries warn even without an initial measurement",
        disc.subchannelWarnings && disc.subchannelWarnings->conflictingPregaps == std::vector<int>{2} &&
        disc.subchannelWarnings->advancedRecovery.empty() &&
        display.str().find("Subchannel anomalies | Conflicting pregaps: 2") != std::string::npos &&
        display.str().find("[WARN]") == display.str().rfind("[WARN]"));
    Expect("cancel while checking the third format without committing prior matches",
        !reconstruct(9, 2, Recovery::CancelMode) && g_interrupt.IsInterrupted() && speed == 0 &&
        !readsAfterCancel && !audioProbes && !hiddenCalls && notices.str().empty() &&
        disc.tracks[0].endLBA == 2999);
    // Use the reported TOC with synthetic shifts, labels and durations.
    // The original log contained no individual frames to replay.
    const std::vector<DWORD> reported{32,14937,29797,52305,63312,75240,87245,102692,117460,130967,146267,163202};
    const std::vector<DWORD> copiedGaps{32,10,2,25,3,40,72,45,3,3,95,5};
    Reset(reported,copiedGaps);
    recovery = Recovery::Good;
    display.str("");
    disc = {};
    Expect("all twelve copied pregaps verify, including the 95-frame Track 11",
        drive.ReadTOC(disc) && disc.tracks.size()==reported.size() &&
        display.str().find("Track 11: 1:20 ( 95 frames) [verified]")!=std::string::npos &&
        edgeReads == 22 && disc.tracks[10].pregapLBA==146172 &&
        disc.tracks[10].startLBA==146267 && disc.tracks[9].endLBA==146171);
    // December 21 D: log. Simulated read failures, real TOC and gap lengths.
    Reset(reported,copiedGaps);
    recovery = Recovery::CopiedDisc;
    initialFault = InitialFault::Stale;
    display.str("");
    disc = {};
    const bool completed = drive.ReadTOC(disc);
    const auto rescan = display.str();
    const auto saved = ReadLog(ReportedLog());
    bool layout = completed && disc.tracks.size() == reported.size();
    for (size_t i = 0; layout && i < reported.size(); ++i) {
        const auto& track = disc.tracks[i];
        std::ostringstream row;
        row << "Track " << std::setw(2) << i+1 << ": ";
        const auto begin = rescan.find(row.str());
        layout = begin != std::string::npos && track.startLBA == reported[i] &&
            track.pregapLBA == reported[i] - copiedGaps[i] && !track.pregapUnresolved &&
            (!i || (track.qIndexes && track.qIndexes->index00LBA == track.pregapLBA &&
                track.qIndexes->index01LBA == reported[i] && disc.tracks[i-1].endLBA + 1 == track.pregapLBA)) &&
            rescan.substr(begin,rescan.find('\n',begin)-begin).ends_with(i==4 ? "[reconstructed]" : "[verified]");
    }
    Expect("D: copy verifies eleven tracks, reconstructs Track 5 and preserves every boundary", layout);
    Expect("recorded disc retains all seven starts, reconstructed track first",
        PlayerCompatibility::Inspect(disc).checkTracks==std::vector<int>{5,2,3,9,10,11,12});
    Expect("confirmed recovery and agreeing sweeps produce no quality warning",
        rescan.find("TOC: 12 tracks | 1 reconstructed\n") != std::string::npos &&
        rescan.find("[WARN]") == std::string::npos && disc.subchannelWarnings &&
        disc.subchannelWarnings->advancedRecovery.empty() && saved.find("[WARN]") == std::string::npos);
    size_t attempts = 0;
    for (size_t pos = 0; (pos = saved.find("starting advanced pregap recovery",pos)) != std::string::npos; ++pos)
        ++attempts;
    Expect("copy diagnostic log retains rejected addresses, all seven retries and both Track 5 sweeps",
        attempts == 7 && saved.find("Rejected raw P-W at LBA 14487, Q reports 14484") != std::string::npos &&
        saved.find("Rejected raw P-W at LBA 63309") != std::string::npos &&
        rescan.find("Rejected ") == std::string::npos &&
        saved.find("Track 2 initial scan rejected") != std::string::npos &&
        saved.find("Track  5 normal scan at LBA 63312 incomplete") != std::string::npos &&
        saved.find("Q INDEX 01 63312 (direct)") != std::string::npos &&
        saved.find("Q INDEX 01 63312 (relative time)") != std::string::npos &&
        saved.find("2/2 boundary passes agree") != std::string::npos &&
        saved.find("P corroborates INDEX 00") != std::string::npos &&
        saved.find("Track 11: starting advanced pregap recovery") != std::string::npos &&
        rescan.find("advanced pregap recovery") == std::string::npos);
    for (auto mode : {Recovery::PNoise,Recovery::QOnly}) {
        Reset({0,3000},{0,10},Fault::LaterQMissing);
        recovery = mode;
        display.str("");
        disc = {};
        Expect("a recovered Q edge without a reliable P transition stays recovered " + std::to_string(int(mode)),
            drive.ReadTOC(disc) && disc.tracks[1].pregapLBA==2990 &&
            display.str().find("10 frames) [recovered]") != std::string::npos &&
            display.str().find("TOC: 2 tracks | 1 recovered") != std::string::npos &&
            display.str().find("[WARN]") == std::string::npos);
    }
    Reset(reported,copiedGaps);
    initialFault = InitialFault::StaleSingles;
    recovery = Recovery::Good;
    display.str("");
    disc = {};
    const bool copied = drive.ReadTOC(disc);
    bool verified = copied && disc.tracks.size() == reported.size() && disc.subchannelWarnings &&
        disc.subchannelWarnings->advancedRecovery.empty() &&
        disc.pregapDiagnostics.find("mismatched absolute addresses") != std::string::npos &&
        disc.pregapDiagnostics.find("Corrected initial estimate") == std::string::npos;
    for (size_t i = 0; verified && i < reported.size(); ++i) {
        const auto& t = disc.tracks[i];
        verified = t.startLBA == reported[i] && t.pregapLBA == reported[i] - copiedGaps[i] &&
            (!i || (t.qIndexes && t.qIndexes->index00LBA == t.pregapLBA &&
                t.qIndexes->index01LBA == t.startLBA && disc.tracks[i-1].endLBA+1 == t.pregapLBA));
    }
    Expect("aligned blocks rescue the 12-track scan when all singles lag three frames",
        verified && display.str().find("Track 11: 1:20 ( 95 frames) [verified]") != std::string::npos);
    Reset(reported,copiedGaps);
    initialFault = InitialFault::LoneVote;
    recovery = Recovery::RawDelayed;
    display.str("");
    disc = {};
    Expect("stale majority is discarded before the calibrated recovery pass",
        drive.ReadTOC(disc) && disc.tracks[1].pregapLBA==14927 &&
        disc.pregapDiagnostics.find("Track 2 initial scan rejected")!=std::string::npos &&
        disc.pregapDiagnostics.find("normal scan at LBA 14937 incomplete")!=std::string::npos &&
        display.str().find("10 frames) [verified]")!=std::string::npos &&
        disc.pregapDiagnostics.find("calibration (frames) raw=3")!=std::string::npos);
    // Replay the writer's actual program stream through the production scanner.
    wchar_t file[32768]{};
    const DWORD pathLength = GetEnvironmentVariableW(L"OPTISCAN_TEST_PREGAP_SUB",file,32768);
    if (pathLength && pathLength < 32768) {
        const std::vector<DWORD> cueGaps{32,10,0,25,0,40,73,45,3,0,95,5};
        Reset(reported,cueGaps);
        BurnFidelity::Image image;
        image.sectors=176830;
        for (size_t i=0; i<reported.size(); ++i)
            image.tracks.emplace_back(int(i+1),reported[i],reported[i]-cueGaps[i]);
        Expect("playback stream available for the original disc", image.Load(file,[]{return false;}));
        if (image.ready) {
            playbackImage = &image;
            display.str("");
            disc = {};
            const bool scanned = drive.ReadTOC(disc);
            playbackImage = nullptr;
            std::ofstream("playback-rescan.txt") << display.str();
            const DWORD capturedGaps[]{32,10,2,25,3,40,72,45,3,3,95,5};
            bool aligned = scanned && disc.tracks.size()==reported.size();
            for (size_t i=0; aligned && i<reported.size(); ++i) {
                const auto& t=disc.tracks[i];
                aligned = t.startLBA==reported[i] && t.index01LBA==reported[i] &&
                    t.pregapLBA==reported[i]-capturedGaps[i] && (!t.qIndexes ||
                    (t.qIndexes->index00LBA==t.pregapLBA && t.qIndexes->index01LBA==t.index01LBA));
            }
            Expect("playback stream rescans with all 12 CUE starts and recovered durations, no recovery warnings",
                aligned && display.str().find("[unknown]")==std::string::npos &&
                display.str().find("[unverified]")==std::string::npos &&
                display.str().find("[WARN]")==std::string::npos &&
                display.str().find("Track  1: 0:32 ( 32 frames) [verified]")!=std::string::npos &&
                display.str().find("Track  3: 0:02 (  2 frames) [verified]")!=std::string::npos);
        }
    }
    const std::vector<DWORD> simulated{32,10,8,24,19,40,73,45,3,11,95,5};
    Reset(reported, simulated, Fault::FiveFailures);
    recovery = Recovery::ReportedStarts;
    display.str("");
    disc = {};
    Expect("three unresolved tracks receive automatic mode comparison on the reported layout",
        drive.ReadTOC(disc) && display.str().find("TOC: 12 tracks | 3 reconstructed") != std::string::npos &&
        !audioProbes && speed == 0);
    for (size_t t = 1; t < reported.size(); ++t) {
        const DWORD shifted = t == 2 || t == 4 || t == 9 ? 1u : 0u;
        Expect("preserve TOC and continuity on reported layout track " + std::to_string(t + 1),
            disc.tracks[t].startLBA == reported[t] && disc.tracks[t].index01LBA == reported[t] &&
            disc.tracks[t].pregapLBA == reported[t] + shifted - simulated[t] &&
            disc.tracks[t-1].endLBA + 1 == disc.tracks[t].pregapLBA);
    }
    for (auto method : {Recovery::BadCountdown, Recovery::BadRelativeBCD,
                        Recovery::SpeedSplit, Recovery::Only8x, Recovery::EarlierConflict}) {
        Expect("reject unsupported reconstruction " + std::to_string(int(method)),
            reconstruct(14, 0, method) && disc.tracks[1].pregapLBA == 3000 &&
            display.str().find("[unknown]") != std::string::npos && audioProbes == 8);
    }
    for (int offset : {-76, 76}) {
        Expect("reject INDEX 01 outside tolerance " + std::to_string(offset),
            reconstruct(90, offset, Recovery::Good) && disc.tracks[1].pregapLBA == 3000 &&
            display.str().find("[unknown]") != std::string::npos);
    }
    // Reproduce the logged boundary records on the original TOC. The
    // remaining sectors are synthetic and no disc is needed for this test.
    Reset(reported, {32,10,0,24,3,40,73,45,3,3,95,5}, Fault::FiveFailures);
    recovery = Recovery::LoggedQ;
    display.str("");
    disc = {};
    Expect("TOC-aligned three-frame gaps from the drive log have compact Q-confirmed rows",
        drive.ReadTOC(disc) && speed == 0 && !audioProbes &&
        display.str().find("Track  5: 0:03 (  3 frames) [Q-confirmed]") != std::string::npos &&
        display.str().find("Track 10: 0:03 (  3 frames) [Q-confirmed]") != std::string::npos &&
        display.str().find("2 Q-confirmed") != std::string::npos &&
        display.str().find("Frozen") == std::string::npos && display.str().find("LBA") == std::string::npos);
    for (size_t i : {4u, 9u}) {
        const auto& t = disc.tracks[i];
        Expect("separate Q boundaries preserve TOC sectors on track " + std::to_string(i+1),
            t.qIndexes && t.qIndexes->index00LBA == reported[i] &&
            t.qIndexes->index01LBA == reported[i] + 3 && t.pregapLBA == reported[i] &&
            t.index01LBA == reported[i] && t.startLBA == reported[i] &&
            disc.tracks[i-1].endLBA == reported[i] - 1);
    }
    const auto loggedQ = ReadLog(ReportedLog());
    Expect("the automatic log records frozen clocks, holes and both Q addresses",
        loggedQ.find("Frozen zero countdown") != std::string::npos &&
        loggedQ.find("LBA 63313 Q=missing") != std::string::npos &&
        loggedQ.find("Q INDEX 00 LBA 63312, Q INDEX 01 LBA 63315") != std::string::npos &&
        loggedQ.find("Q INDEX 00 LBA 130967, Q INDEX 01 LBA 130970") != std::string::npos);
    // Combine the displaced Q starts, CRC-damaged packet and primary read failures
    // from the same disc. The catalog number at LBA 31 is valid metadata.
    Reset(reported, {32,10,0,24,3,40,73,45,3,3,95,5}, Fault::FiveFailures);
    recovery = Recovery::LoggedDisc;
    crcCase = CrcCase::Logged;
    firstCase = FirstCase::DiscMcn;
    display.str("");
    disc = {};
    Expect("the reported disc preserves CRC and TOC warnings after successful recovery",
        drive.ReadTOC(disc) && disc.subchannelWarnings &&
        disc.subchannelWarnings->advancedRecovery.empty() &&
        disc.subchannelWarnings->crcRepair == std::vector<int>{4} &&
        disc.subchannelWarnings->tocQMismatch == std::vector<int>{3,5,7,10} &&
        disc.tracks[3].pregapLBA == 52280 && disc.tracks[6].startLBA == 87245 &&
        display.str().find("[unknown]") == std::string::npos);
    const std::string warning = "[WARN] Subchannel anomalies"
        " | CRC repair: 4 | TOC/Q mismatch: 3,5,7,10\n";
    Expect("one compact warning reaches console and logs without raw sector detail",
        display.str().find(warning) != std::string::npos &&
        display.str().find("[WARN]") == display.str().rfind("[WARN]") &&
        display.str().find("LBA") == std::string::npos &&
        disc.pregapDiagnostics.find(warning) != std::string::npos &&
        ReadLog(ReportedLog()).find(warning) != std::string::npos);
    Expect("multiple anomalies produce a single testing recommendation in both reports", testingOnly());
    std::ofstream("pregap-warning-display.txt") << display.str();
    Expect("new TOC-only scan clears earlier Q indexes", drive.ReadTOC(disc, true) &&
        !disc.subchannelWarnings && !disc.tracks[4].qIndexes && !disc.tracks[9].qIndexes);
    for (auto bad : {Recovery::MissingAnchor, Recovery::FrozenClock, Recovery::AlignedSplit}) {
        Expect("TOC-aligned gap requires direct, consistent labels and elapsed time " + std::to_string(int(bad)),
            reconstruct(3, 3, bad) && display.str().find("[unknown]") != std::string::npos &&
            !disc.tracks[1].qIndexes);
    }
    // The disc had three more frames of track 2 beyond the track 3 TOC,
    // then two INDEX 00 frames with frozen clocks. Track 4 lacks LBA 52280.
    Reset({32,14937,29797,52305}, {32,10,0,24});
    recovery = Recovery::LoggedLateQ;
    display.str("");
    disc = {};
    Expect("logged track 3 replaces the unverified zero while track 4 keeps its uncertain edge",
        drive.ReadTOC(disc) && speed == 0 && !audioProbes &&
        display.str().find("Track  3: 0:02 (  2 frames) [Q-confirmed]") != std::string::npos &&
        display.str().find("Track  4: 0:24 ( 24 frames) [unverified]") != std::string::npos &&
        display.str().find("LBA") == std::string::npos && display.str().find("Independent") == std::string::npos);
    const auto& late = disc.tracks[2];
    Expect("late markers leave both adjacent image extents and the TOC start intact",
        late.qIndexes && late.qIndexes->index00LBA == 29800 && late.qIndexes->index01LBA == 29802 &&
        late.startLBA == 29797 && late.index01LBA == 29797 && late.pregapLBA == 29797 &&
        disc.tracks[1].endLBA == 29796 && late.endLBA == 52280);
    const auto lateLog = ReadLog(ReportedLog());
    Expect("observed Q marker addresses and corroboration stay in the diagnostic log",
        lateLog.find("normal scan at LBA 29797 measured 0 frames") != std::string::npos &&
        lateLog.find("3 independent read modes agree") != std::string::npos &&
        lateLog.find("Q INDEX 00 LBA 29800, Q INDEX 01 LBA 29802 (2 frames)") != std::string::npos &&
        lateLog.find("LBA 52280 Q=missing") != std::string::npos);
    Expect("unknown gap can also use two directly observed post-TOC markers",
        reconstruct(2, 3, Recovery::Good) && disc.tracks[1].pregapLBA == 3000 &&
        disc.tracks[1].qIndexes && disc.tracks[1].qIndexes->index00LBA == 3001 &&
        disc.tracks[1].qIndexes->index01LBA == 3003 &&
        display.str().find("0:02 (  2 frames) [Q-confirmed]") != std::string::npos);
    for (auto bad : {Recovery::MissingAnchor, Recovery::FrozenClock, Recovery::AlignedSplit,
                     Recovery::MissingBridge, Recovery::Only8x}) {
        Expect("late markers need direct consistent transitions in multiple modes " + std::to_string(int(bad)),
            reconstruct(2, 5, bad) && display.str().find("[unknown]") != std::string::npos &&
            !disc.tracks[1].qIndexes && disc.tracks[1].pregapLBA == 3000);
    }
    Expect("a shifted zero cannot create an artificial gap",
        reconstruct(0, -2, Recovery::Good) && display.str().find("[unknown]") != std::string::npos);
    Expect("cancel backward sweep without committing the first result",
        !reconstruct(7, 0, Recovery::CancelSweep) && g_interrupt.IsInterrupted() && speed == 0 &&
        !readsAfterCancel && !audioProbes && !hiddenCalls && disc.tracks[0].endLBA == 2999);
    // Normal scans may be plausible but displaced, including a false zero.
    auto verify = [&](DWORD actual, DWORD initial, Recovery method, bool noProbe = false) {
        Reset({0,3000}, {0,actual});
        skipInitialProbe = noProbe;
        initialGap = initial;
        recovery = method;
        disc = {};
        display.str("");
        const bool ok = drive.ReadTOC(disc);
        return ok && speed == 0 && disc.tracks[1].index01LBA == 3000 &&
            disc.tracks[1].startLBA == 3000 && disc.tracks[0].endLBA + 1 == disc.tracks[1].pregapLBA;
    };
    for (DWORD gap : {0u,1u,2u,3u,5u,7u,10u,14u,15u,16u,24u,25u,45u,73u,75u,76u,95u,150u,450u,600u}) {
        Expect("automatic verification " + std::to_string(gap), verify(gap, gap, Recovery::Good) &&
            slowdowns == 1 && edgeReads == 2 && disc.tracks[1].pregapLBA == 3000 - gap &&
            display.str().find(gap ? "[verified]" : "[confirmed no pregap]") != std::string::npos);
    }
    Expect("routine pregap verification does not produce warnings",
        display.str().find("[WARN]") == std::string::npos);
    Expect("long normal gap requires independent boundary passes", verify(76,76,Recovery::Good) &&
        slowdowns == 1 && edgeReads == 2 && disc.subchannelWarnings &&
        disc.subchannelWarnings->tocQMismatch.empty());
    for (int offset : {-10,10}) {
        Reset({0,3000},{0,DWORD(150+offset)});
        initialGap=150;
        startOffset=offset;
        recovery=Recovery::Good;
        disc={};
        Expect("long-gap anchor flags earlier and later Q without moving the TOC",
            drive.ReadTOC(disc) && disc.subchannelWarnings &&
            disc.subchannelWarnings->tocQMismatch==std::vector<int>{2} &&
            disc.tracks[1].startLBA==3000 && disc.tracks[1].pregapLBA==2850 &&
            disc.tracks[0].endLBA==2849 && slowdowns==1);
    }
    Expect("unavailable long anchor is logged without inventing a discrepancy",
        verify(150,150,Recovery::BadCRC) && disc.subchannelWarnings &&
        disc.subchannelWarnings->tocQMismatch.empty() &&
        disc.pregapDiagnostics.find("unchecked")!=std::string::npos &&
        display.str().find("150 frames) [unverified]")!=std::string::npos);
    Expect("long gap needs independent evidence even when the TOC anchor matches",
        verify(95,95,Recovery::MissingBoundary) && disc.tracks[1].pregapLBA == 2905 &&
        display.str().find("95 frames) [unverified]") != std::string::npos &&
        disc.pregapDiagnostics.find("TOC anchor 3000 Q indexes 0 -> 1") != std::string::npos);
    for (DWORD gap : {95u,300u}) {
        Reset({0,3000},{0,gap});
        initialFault = InitialFault::EmptyBlocks;
        recovery = Recovery::Good;
        disc = {};
        display.str("");
        Expect("full but empty Q blocks retain single-sector measurement " + std::to_string(gap),
            drive.ReadTOC(disc) && !disc.tracks[1].pregapUnresolved &&
            disc.tracks[1].pregapLBA == 3000-gap && disc.tracks[0].endLBA == 2999-gap &&
            disc.pregapDiagnostics.find("normal scan at LBA 3000 measured " + std::to_string(gap) +
                " frames") != std::string::npos &&
            display.str().find(gap == 95 ? "95 frames) [verified]" : "300 frames) [unverified]") != std::string::npos &&
            disc.subchannelWarnings && disc.subchannelWarnings->advancedRecovery.empty() && speed == 0);
    }
    for (auto inject : {InitialFault::QOnlyBlocks,InitialFault::MissingSlot}) {
        Reset({0,3000},{0,95});
        initialFault = inject;
        recovery = Recovery::Good;
        display.str("");
        disc = {};
        Expect(inject == InitialFault::QOnlyBlocks ? "formatted blocks replace unusable audio blocks" :
            "only the missing boundary slot needs single-sector votes",
            drive.ReadTOC(disc) && initialQOnlyBlocks > 0 && singles < 40 &&
            disc.pregapDiagnostics.find("normal scan at LBA 3000 measured 95 frames") != std::string::npos &&
            display.str().find("95 frames) [verified]") != std::string::npos);
    }
    Reset({0,3000},{0,95});
    initialFault = InitialFault::CancelFallback;
    recovery = Recovery::Good;
    disc = {};
    Expect("cancellation in alternate block mode stops before the next command",
        !drive.ReadTOC(disc) && g_interrupt.IsInterrupted() && !readsAfterCancel && !hiddenCalls && !speed);

    Reset({450,3000},{450,95});
    initialFault = InitialFault::FirstStale;
    recovery = Recovery::Good;
    display.str("");
    disc = {};
    Expect("a good raw anchor cannot survive missing address-checked Track 1 votes",
        drive.ReadTOC(disc) && !disc.track1PregapAnchor &&
        disc.pregapDiagnostics.find("TOC anchor 450 Q indexes 0 -> 1") != std::string::npos &&
        disc.pregapDiagnostics.find("First track Q verification: 0 matching passes") != std::string::npos &&
        display.str().find("450 frames) [TOC only]") != std::string::npos);
    for (auto inject : {InitialFault::Stale,InitialFault::Ahead,InitialFault::OneValid,
                        InitialFault::BadTime,InitialFault::SingleOnly,InitialFault::RawUnavailable,InitialFault::LoneVote}) {
        Reset({0,3000},{0,10});
        initialFault = inject;
        recovery = Recovery::Good;
        display.str("");
        disc = {};
        const bool singleRescue = inject==InitialFault::Ahead || inject==InitialFault::OneValid;
        const bool usable = singleRescue || inject==InitialFault::SingleOnly || inject==InitialFault::RawUnavailable;
        Expect("initial Q validation and fallback " + std::to_string(int(inject)),
            drive.ReadTOC(disc) && disc.tracks[1].pregapLBA == 2990 &&
            display.str().find("10 frames) [verified]") != std::string::npos &&
            disc.pregapDiagnostics.find(usable ? "normal scan at LBA 3000 measured 10 frames" :
                "normal scan at LBA 3000 incomplete") != std::string::npos &&
            ((usable && !singleRescue) || inject==InitialFault::BadTime ||
             disc.pregapDiagnostics.find("mismatched absolute addresses") != std::string::npos));
    }
    Reset({32,3000},{32,95});
    initialFault = InitialFault::FirstStale;
    recovery = Recovery::Good;
    display.str("");
    disc = {};
    Expect("stale Track 1 labels cannot win a vote, independent recovery remains available",
        drive.ReadTOC(disc) && display.str().find("32 frames) [Q-confirmed]") != std::string::npos &&
        disc.pregapDiagnostics.find("First track pass 1 LBA 31 Q unavailable") != std::string::npos);
    for (auto [actual, initial] : {std::pair{10u,7u}, {95u,92u}, {24u,25u}, {5u,0u}, {0u,3u}}) {
        const auto revision = "Corrected initial estimate from " + std::to_string(initial) +
            " to " + std::to_string(actual) + " frames.";
        Expect("show verified and log both measurements for " + std::to_string(initial) + " to " + std::to_string(actual),
            verify(actual,initial,Recovery::Good) && disc.tracks[1].pregapLBA == 3000 - actual &&
            display.str().find(" " + std::to_string(actual) + " frames) [verified]") != std::string::npos &&
            display.str().find("[corrected]") == std::string::npos &&
            display.str().find(revision) == std::string::npos &&
            disc.pregapDiagnostics.find(revision) != std::string::npos);
    }
    Expect("no verification evidence never certifies zero", verify(0,0,Recovery::None) &&
        display.str().find("Track  2: 0:00 (  0 frames) [unverified]") != std::string::npos &&
        display.str().find("[confirmed no pregap]") == std::string::npos);
    for (DWORD gap : {0u,1u,2u,24u,25u,73u,75u,95u,150u}) {
        Expect("missing Q next to measured gap " + std::to_string(gap),
            verify(gap,gap,Recovery::MissingBoundary) && disc.tracks[1].pregapLBA == 3000 - gap &&
            display.str().find("[unverified]") != std::string::npos &&
            disc.pregapDiagnostics.find("Retaining normal measurement") != std::string::npos);
        Expect("independent modes confirm the measurement after incomplete initial passes " + std::to_string(gap),
            verify(gap,gap,Recovery::IncompletePass) && disc.tracks[1].pregapLBA == 3000 - gap &&
            display.str().find("[Q-confirmed]") != std::string::npos && edgeReads >= 6 &&
            disc.tracks[1].qIndexes && disc.tracks[1].qIndexes->index01LBA == 3000 &&
            disc.tracks[1].qIndexes->index00LBA == 3000 - gap);
    }
    Expect("one outlier with no anchor cannot erase a measurement",
        verify(5,5,Recovery::AnchorOutlier) && disc.tracks[1].pregapLBA == 2995 &&
        display.str().find("[Q-confirmed]") != std::string::npos && readsAtSpeed.size() == 3 &&
        disc.pregapDiagnostics.find("Independent") != std::string::npos);
    Reset({0,3000}, {0,3});
    recovery = Recovery::FrozenPause;
    startOffset = 3;
    initialGap = 0;
    display.str("");
    disc = {};
    Expect("unverified zero is independently checked for a TOC-aligned Q gap",
        drive.ReadTOC(disc) && disc.tracks[1].pregapLBA == 3000 && disc.tracks[0].endLBA == 2999 &&
        disc.tracks[1].qIndexes && disc.tracks[1].qIndexes->index01LBA == 3003 &&
        display.str().find("0:03 (  3 frames) [Q-confirmed]") != std::string::npos &&
        disc.pregapDiagnostics.find("normal scan at LBA 3000 measured 0 frames") != std::string::npos);
    Expect("a displaced Q start alone warns even after routine verification",
        disc.subchannelWarnings && disc.subchannelWarnings->tocQMismatch == std::vector<int>{2} &&
        disc.subchannelWarnings->advancedRecovery.empty() &&
        display.str().find("[WARN] Subchannel anomalies | TOC/Q mismatch: 2") != std::string::npos);
    for (auto method : {Recovery::MissingAnchor, Recovery::MissingBoundary, Recovery::IncompletePass}) {
        for (auto [actual, initial] : {std::pair{5u,0u}, {3u,10u}}) {
            Expect("reject contrary Q despite incomplete verification " + std::to_string(int(method)) +
                " initial " + std::to_string(initial), verify(actual,initial,method) &&
                disc.tracks[1].pregapLBA == 3000 && disc.tracks[0].endLBA == 2999 &&
                display.str().find("--:--             [conflicting]") != std::string::npos &&
                disc.pregapDiagnostics.find("repeated contrary Q at LBA") != std::string::npos);
        }
    }
    // No usable 2x data. The later modes disagree on five vs six frames
    // but repeatedly refute both the ten-frame and zero-frame estimates.
    for (DWORD initial : {0u, 10u}) {
        Expect("independent sweeps veto a disproved fallback " + std::to_string(initial),
            verify(5,initial,Recovery::SpeedSplit) && !disc.tracks[1].qIndexes &&
            disc.tracks[1].pregapLBA == 3000 && disc.tracks[0].endLBA == 2999 &&
            display.str().find("--:--             [conflicting]") != std::string::npos &&
            display.str().find("contrary") == std::string::npos &&
            disc.pregapDiagnostics.find("independent boundaries disagree") != std::string::npos &&
            disc.pregapDiagnostics.find("repeated contrary Q at LBA") != std::string::npos);
    }
    Expect("partial formats can disprove the measurement without fabricating an edge",
        verify(5,10,Recovery::ModeHoles,true) && disc.tracks[1].pregapLBA == 3000 &&
        display.str().find("[conflicting]") != std::string::npos &&
        disc.pregapDiagnostics.find("Insufficient independent modes (0/2)") != std::string::npos);
    Expect("repeated contrary Q records survive a failed reconstruction in the warning list",
        disc.subchannelWarnings && disc.subchannelWarnings->conflictingPregaps == std::vector<int>{2} &&
        disc.subchannelWarnings->advancedRecovery.empty() && disc.subchannelWarnings->tocQMismatch.empty());
    Expect("one dissenting mode cannot discard the original measurement",
        verify(5,5,Recovery::SpeedSplit) && disc.tracks[1].pregapLBA == 2995 &&
        display.str().find("[unverified]") != std::string::npos);
    Expect("one readable mode and overlapping blocks cannot supply repeated contradictions",
        verify(5,10,Recovery::Only8x) && disc.tracks[1].pregapLBA == 2990 &&
        display.str().find("[unverified]") != std::string::npos);
    Expect("a confirmed replacement takes precedence over the disproved measurement",
        verify(5,10,Recovery::Good,true) && disc.tracks[1].pregapLBA == 2995 &&
        display.str().find("0:05 (  5 frames) [Q-confirmed]") != std::string::npos);
    Expect("unsupported extra reads preserve a bracketed normal boundary without certifying it",
        verify(10,10,Recovery::None) && disc.tracks[1].pregapLBA == 2990 &&
        display.str().find("Track  2: 0:10 ( 10 frames) [unverified]") != std::string::npos);
    Expect("invalid Q cannot displace an existing measurement",
        verify(7,7,Recovery::BadCRC) && disc.tracks[1].pregapLBA == 2993 &&
        display.str().find("[unverified]") != std::string::npos &&
        disc.pregapDiagnostics.find("P pause seen without reliable timing") != std::string::npos);
    Expect("one boundary outlier requires three agreeing passes", verify(7,7,Recovery::PassOutlier) &&
        edgeReads == 4 && disc.tracks[1].pregapLBA == 2993 &&
        disc.pregapDiagnostics.find("3/4 boundary passes agree") != std::string::npos);
    Expect("one resolved outlier does not trigger a conflict warning",
        disc.subchannelWarnings && disc.subchannelWarnings->conflictingPregaps.empty() &&
        display.str().find("[WARN]") == std::string::npos);
    Expect("repeated conflicting passes block fallback", verify(7,7,Recovery::PassSplit) &&
        display.str().find("[conflicting]") != std::string::npos && readsAtSpeed.size() == 1 &&
        disc.tracks[1].pregapLBA == 3000 && disc.pregapDiagnostics.find("conflicting boundary passes") != std::string::npos);
    Expect("rejected measurements warn on screen and in the diagnostic log",
        disc.subchannelWarnings && disc.subchannelWarnings->conflictingPregaps == std::vector<int>{2} &&
        display.str().find("[WARN] Subchannel anomalies | Conflicting pregaps: 2") != std::string::npos &&
        ReadLog(ReportedLog()).find("Conflicting pregaps: 2") != std::string::npos);
    Expect("conflicting pregaps need a rescan, never automatic replacement", testingOnly());
    Expect("the player assessment keeps the actual conflicting track",
        disc.tracks[1].pregapStatus == PregapStatus::Conflicting &&
        PlayerCompatibility::Inspect(disc).conflicting);
    Expect("cancel during independent confirmation", !verify(7,7,Recovery::CancelPass) &&
        !readsAfterCancel && !hiddenCalls && !audioProbes && speed == 0);
    Expect("narrow reads recover final 15 frames", verify(15,0,Recovery::TailOnly) &&
        disc.tracks[1].pregapLBA == 2985 && disc.pregapDiagnostics.find("tail retries=0") == std::string::npos);
    Expect("TOC calibration positions retries over a missing Q frame",
        verify(5,0,Recovery::CalibratedHole) && correctedTailReads >= 2 &&
        disc.tracks[1].pregapLBA == 2995 && disc.pregapDiagnostics.find("raw=3") != std::string::npos);
    Expect("P transition guides extra Q reads outside final 15 frames",
        verify(27,27,Recovery::PGuided) && disc.tracks[1].pregapLBA == 2973 &&
        disc.pregapDiagnostics.find("P corroborates INDEX 00") != std::string::npos &&
        disc.pregapDiagnostics.find("P-guided=0") == std::string::npos);
    Expect("P alone cannot certify a measured gap", verify(5,5,Recovery::POnly) &&
        disc.tracks[1].pregapLBA == 2995 && display.str().find("[unverified]") != std::string::npos &&
        disc.pregapDiagnostics.find("CRC=0") == std::string::npos);
    Expect("a retained unverified measurement prompts testing", testingOnly());
    Expect("the player assessment does not trust a retained unverified length",
        PlayerCompatibility::Inspect(disc).unverified == 1);
    Expect("noisy P does not override Q", verify(5,5,Recovery::PNoise) &&
        disc.tracks[1].pregapLBA == 2995 && disc.pregapDiagnostics.find("P corroborates") == std::string::npos);
    Expect("diagnose partial transfers", verify(5,5,Recovery::ShortTransfer) &&
        disc.pregapDiagnostics.find("Stopped at LBA 3000") != std::string::npos &&
        disc.pregapDiagnostics.find("short reads=16") != std::string::npos);
    Expect("partial transfers retain the measurement without repeating diagnostics",
        disc.tracks[1].pregapLBA == 2995 && display.str().find("[unverified]") != std::string::npos &&
        display.str().find("Stopped at LBA") == std::string::npos);
    Reset({0,3000}, {0,5}, Fault::LaterQMissing);
    recovery = Recovery::ShortTransfer;
    disc = {};
    display.str("");
    Expect("unknown result has no apparent duration and no repeated diagnostics", drive.ReadTOC(disc) &&
        display.str().find("Track  2: --:--") != std::string::npos &&
        display.str().find("1 unknown (sampled audio OK)") != std::string::npos &&
        display.str().find("Stopped at LBA") == std::string::npos);
    Expect("unknown timing with readable audio prompts testing", testingOnly());
    Expect("unsuccessful recovery also preserves the warning",
        disc.subchannelWarnings && disc.subchannelWarnings->advancedRecovery == std::vector<int>{2} &&
        display.str().find("[WARN] Subchannel anomalies") != std::string::npos);
    Reset({0,3000}, {0,0}, Fault::RetrySeparated);
    disc = {};
    display.str("");
    Expect("audio failure remains visible on unknown rows", drive.ReadTOC(disc) &&
        display.str().find("sampled audio unreadable") != std::string::npos &&
        display.str().find("sampled audio OK") == std::string::npos);
    Expect("a failed audio probe alone cannot establish repeated failures", testingOnly());
    Expect("an unknown boundary and failed audio probe remain separate",
        disc.tracks[1].pregapStatus == PregapStatus::Unknown && PlayerCompatibility::Inspect(disc).probeFailed);
    Expect("skipped scans clear the previous diagnostic log",
        drive.ReadTOC(disc, true) && disc.pregapDiagnostics.empty());
    for (auto method : {Recovery::RawDelayed, Recovery::QOnly, Recovery::AudioSingle,
                        Recovery::Transient, Recovery::MissingInterior, Recovery::Good}) {
        const DWORD gap = method == Recovery::Good ? 605 : (method == Recovery::AudioSingle ? 150 : 29);
        Reset({0,3000}, {0,gap}, Fault::LaterQMissing);
        recovery = method;
        disc = {};
        Expect("recovery method " + std::to_string(int(method)), drive.ReadTOC(disc) &&
            disc.tracks[1].pregapLBA == 3000 - gap && disc.tracks[0].endLBA == 2999 - gap && speed == 0);
    }
    for (auto bad : {Recovery::BadCRC, Recovery::BadBCD, Recovery::Stale, Recovery::MissingBoundary,
                     Recovery::ShortTransfer, Recovery::Conflict, Recovery::Reversal, Recovery::POnly}) {
        Reset({0,3000}, {0,12}, Fault::LaterQMissing);
        recovery = bad;
        display.str("");
        disc = {};
        Expect("inconclusive recovery " + std::to_string(int(bad)), drive.ReadTOC(disc) &&
            disc.tracks[1].pregapLBA == 3000 && disc.tracks[0].endLBA == 2999 &&
            display.str().find("[unknown]") != std::string::npos && speed == 0);
    }
    // A stray previous-track frame cannot establish a boundary, even at
    // the bottom of a block or when no earlier votes have been read yet.
    for (bool singlesOnly : {false, true}) {
        for (DWORD offset : {4u, 15u, 31u}) {
            Reset({0,3000}, {0,offset == 31 ? 45u : 29u}, Fault::LaterQMissing);
            recovery = Recovery::Reversal;
            singleOnly = singlesOnly;
            reversalOffset = offset;
            display.str("");
            disc = {};
            Expect(std::string(singlesOnly ? "single" : "block") + " rejects reversal at -" +
                std::to_string(offset), drive.ReadTOC(disc) && disc.tracks[1].pregapLBA == 3000 &&
                disc.tracks[0].endLBA == 2999 && display.str().find("[unknown]") != std::string::npos &&
                display.str().find("[recovered]") == std::string::npos && speed == 0);
        }
        for (DWORD gap : {0u, 1u, 14u, 30u}) {
            Reset({0,3000}, {0,gap}, Fault::LaterQMissing);
            recovery = Recovery::Good;
            singleOnly = singlesOnly;
            display.str("");
            disc = {};
            Expect(std::string(singlesOnly ? "single" : "block") + " confirms real gap " +
                std::to_string(gap), drive.ReadTOC(disc) && disc.tracks[1].pregapLBA == 3000 - gap &&
                disc.tracks[0].endLBA == 2999 - gap &&
                display.str().find(gap ? (singlesOnly ? "[recovered]" : "[verified]") : "[confirmed no pregap]") != std::string::npos);
        }
    }
    for (int delay : {3, -3, 4, -4}) {
        Reset({0,3000}, {0,29}, Fault::LaterQMissing);
        recovery = Recovery::AudioSingle;
        singleOnly = true;
        singleDelay = delay;
        disc = {};
        Expect("single-sector Q displacement " + std::to_string(delay), drive.ReadTOC(disc) &&
            disc.tracks[1].pregapLBA == 2971 && disc.tracks[1].index01LBA == 3000 &&
            disc.tracks[0].endLBA == 2970 && blocks < 100 && speed == 0);
    }
    Reset({0,3000}, {0,29}, Fault::LaterQMissing);
    recovery = Recovery::RawDelayed;
    singleOnly = true;
    disc = {};
    Expect("raw-only single-sector Q three frames late", drive.ReadTOC(disc) &&
        disc.tracks[1].pregapLBA == 2971 && disc.tracks[0].endLBA == 2970 && speed == 0);
    Reset({0,3000}, {0,150}, Fault::LaterQMissing);
    recovery = Recovery::AudioSingle;
    singleOnly = true;
    singleDelay = 3;
    disc = {};
    Expect("reuse learned delay within two-second command budget", drive.ReadTOC(disc) &&
        disc.tracks[1].pregapLBA == 2850 && blocks < 384 && speed == 0);
    Reset({0,3000}, {0,29}, Fault::LaterQMissing);
    recovery = Recovery::AudioSingle;
    singleOnly = true;
    singleDelay = 3;
    cancelRequest = 3003; // the first corrected single-sector request
    disc = {};
    Expect("cancel during displaced single-sector retry", !drive.ReadTOC(disc) &&
        !readsAfterCancel && !audioProbes && !hiddenCalls && speed == 0);
    Reset({0,3000}, {0,14}, Fault::LaterQMissing);
    recovery = Recovery::Good;
    singleOnly = true;
    cancelRequest = 2984; // second previous-track frame in the next block
    disc = {};
    Expect("cancel pending cross-block confirmation", !drive.ReadTOC(disc) &&
        !readsAfterCancel && !audioProbes && speed == 0 && disc.tracks[0].endLBA == 2999);
    Reset({0,3000}, {0,2999}, Fault::LaterQMissing);
    recovery = Recovery::Good;
    disc = {};
    Expect("TOC floor bounds the second confirmation", drive.ReadTOC(disc) &&
        disc.tracks[0].endLBA == 0 && disc.tracks[1].pregapLBA == 1 && speed == 0);

    Reset({0,3000}, {0,150}, Fault::RefinementMissing);
    display.str("");
    disc = {};
    Expect("failed repeat preserves verified fine boundary", drive.ReadTOC(disc) &&
        votedAt[2849] >= 4 && disc.tracks[1].pregapLBA == 2850 && disc.tracks[0].endLBA == 2849 &&
        disc.tracks[1].index01LBA == 3000 && display.str().find("[unknown]") == std::string::npos);
    for (auto problem : {Fault::ShortBeforeMissing, Fault::RefinementConflict}) {
        Reset({0,3000}, {0,150}, problem);
        display.str("");
        disc = {};
        Expect("missing or contradictory boundary stays uncertain " + std::to_string(int(problem)),
            drive.ReadTOC(disc) && slowdowns == 1 && disc.tracks[1].pregapLBA == 3000 &&
            disc.tracks[0].endLBA == 2999 && display.str().find("[unknown]") != std::string::npos);
    }
    Reset({0,3000}, {0,150}, Fault::RefinementConflict);
    recovery = Recovery::Good;
    disc = {};
    Expect("independent recovery resolves conflicting refinement", drive.ReadTOC(disc) &&
        slowdowns == 1 && disc.tracks[1].pregapLBA == 2850 && disc.tracks[0].endLBA == 2849);
    Reset({0,3000}, {0,600}, Fault::LaterQMissing);
    recovery = Recovery::AudioSingle;
    disc = {};
    Expect("command budget exhaustion never truncates a gap", drive.ReadTOC(disc) && blocks == 384 &&
        disc.tracks[1].pregapLBA == 3000 && disc.tracks[0].endLBA == 2999 && speed == 0);
    Reset({0,3000}, {0,1}, Fault::LastMissing);
    recovery = Recovery::Good;
    disc = {};
    Expect("one missing final Q read triggers recovery", drive.ReadTOC(disc) && disc.tracks[1].pregapLBA == 2999);
    // Give the normal label reader a missing boundary, then use the real
    // subchannel decoder to distinguish metadata from bad or missing packets.
    auto metadataScan = [&](BoundaryCode code, Fault missing, DWORD gap, bool unsupported = false) {
        Reset({0,3000}, {0,gap}, missing);
        recovery = Recovery::Good;
        boundaryCode = code;
        rejectQOnly = unsupported;
        display.str("");
        disc = {};
        return drive.ReadTOC(disc) && disc.subchannelWarnings && speed == 0 &&
            disc.tracks[1].startLBA == 3000 && disc.tracks[0].endLBA + 1 == disc.tracks[1].pregapLBA;
    };
    for (auto code : {BoundaryCode::Mcn, BoundaryCode::Isrc}) {
        Expect("validated metadata at INDEX 01 preserves a reconstructed two-frame gap without warning",
            metadataScan(code, Fault::ShortEndMissing, 2) && disc.tracks[1].pregapLBA == 2998 &&
            PlayerCompatibility::Inspect(disc).checkTracks.empty() &&
            display.str().find("[reconstructed]") != std::string::npos &&
            display.str().find("[WARN]") == std::string::npos &&
            disc.subchannelWarnings->advancedRecovery.empty() &&
            ReadLog(ReportedLog()).find("at LBA 3000 explains the missing position") != std::string::npos);
        Expect("valid boundary metadata survives unsupported Q-only commands " + std::to_string(int(code)),
            metadataScan(code, Fault::ShortEndMissing, 2, true) && disc.tracks[1].pregapLBA == 2998 &&
            display.str().find("[reconstructed]") != std::string::npos &&
            display.str().find("[WARN]") == std::string::npos &&
            disc.subchannelWarnings->advancedRecovery.empty() &&
            disc.pregapDiagnostics.find("at LBA 3000 explains the missing position") != std::string::npos &&
            disc.pregapDiagnostics.find("Rejected Q-only at LBA") != std::string::npos &&
            disc.pregapDiagnostics.find("Rejected Q reads: I/O=") != std::string::npos &&
            disc.pregapDiagnostics.find("Rejected Q reads: I/O=0,") == std::string::npos);
        Expect("metadata before a zero gap does not manufacture a marker or a quality warning",
            metadataScan(code, Fault::LastMissing, 0) && disc.tracks[1].pregapLBA == 3000 &&
            display.str().find("[unknown]") != std::string::npos &&
            display.str().find("[WARN]") == std::string::npos &&
            disc.subchannelWarnings->advancedRecovery.empty());
        Expect("metadata at the previous program frame is recognized at its own address",
            metadataScan(code, Fault::ShortBeforeMissing, 2) &&
            disc.pregapDiagnostics.find("at LBA 2997 explains the missing position") != std::string::npos &&
            display.str().find("[WARN]") == std::string::npos);
    }
    for (auto code : {BoundaryCode::BadCrc, BoundaryCode::OmittedCrc, BoundaryCode::BadEncoding,
                      BoundaryCode::WrongFrame, BoundaryCode::Split}) {
        Expect("unvalidated repeated boundary metadata retains its warning " + std::to_string(int(code)),
            metadataScan(code, Fault::ShortEndMissing, 2) &&
            disc.subchannelWarnings->advancedRecovery == std::vector<int>{2} &&
            display.str().find("[WARN] Subchannel anomalies | Unresolved Q readings: 2") != std::string::npos &&
            disc.pregapDiagnostics.find("Repeated metadata at LBA 3000") != std::string::npos);
    }
    Expect("persistent CRC damage beside valid metadata still warns independently",
        metadataScan(BoundaryCode::MixedError, Fault::ShortEndMissing, 2) &&
        disc.subchannelWarnings->advancedRecovery == std::vector<int>{2} &&
        display.str().find("[WARN] Subchannel anomalies | Unresolved Q readings: 2") != std::string::npos &&
        disc.pregapDiagnostics.find("at LBA 3000 explains the missing position") != std::string::npos &&
        disc.pregapDiagnostics.find("Repeated position errors near LBA 3000") != std::string::npos);
    Expect("a valid reread clears neighboring position damage without hiding the rejected packets",
        metadataScan(BoundaryCode::TransientError, Fault::ShortEndMissing, 2) &&
        disc.subchannelWarnings->advancedRecovery.empty() &&
        display.str().find("[WARN]") == std::string::npos &&
        disc.pregapDiagnostics.find("at LBA 3000 explains the missing position") != std::string::npos &&
        disc.pregapDiagnostics.find("Rejected raw P-W at LBA 3002") != std::string::npos);
    Expect("unsupported Q-only commands cannot excuse corrupt MCN packets",
        metadataScan(BoundaryCode::BadCrc, Fault::ShortEndMissing, 2, true) &&
        disc.subchannelWarnings->advancedRecovery == std::vector<int>{2} &&
        disc.pregapDiagnostics.find("Repeated metadata at LBA 3000") != std::string::npos);
    for (auto code : {BoundaryCode::OtherSlot, BoundaryCode::None}) {
        Expect("unrelated metadata does not flag a directly confirmed boundary " + std::to_string(int(code)),
            metadataScan(code, Fault::ShortEndMissing, 2) && disc.tracks[1].pregapLBA == 2998 &&
            disc.subchannelWarnings->advancedRecovery.empty() &&
            display.str().find("2 frames) [verified]") != std::string::npos &&
            display.str().find("[WARN]") == std::string::npos);
    }
    TestFocusedRecovery(drive, disc, display, logs);
    TestCrcRecovery(drive, disc, display, logs);
    TestFirstTrackRecovery(drive, disc, display, logs);
    TestLargeHistory(drive, disc, display, logs);
    const size_t beforeCancel = logs.Count();
    Reset({750,3000}, {750,5}, Fault::NoQ);
    recovery = Recovery::Cancel;
    disc = {};
    disc.subchannelWarnings.emplace().crcRepair.push_back(1);
    display.str("");
    Expect("cancel recovery immediately", !drive.ReadTOC(disc) && blocks == 1 && !readsAfterCancel &&
        speed == 0 && !hiddenCalls && !audioProbes);
    Expect("preserve first-track audio on Q failure", disc.tracks[0].pregapLBA == 0 && disc.tracks[0].index01LBA == 750);
    Expect("cancelled recovery clears old warnings without publishing partial warnings",
        !disc.subchannelWarnings && display.str().find("[WARN]") == std::string::npos);
    Expect("cancelled scans publish no recommendation",
        display.str().find(further) == std::string::npos && display.str().find(replace) == std::string::npos);
    Expect("cancelled recovery leaves no partial report", logs.Count() == beforeCancel && notices.str().empty());
    Reset({0,3000}, {0,35}, Fault::NoQ);
    disc = {};
    Expect("skip-pregap workflows stay fast", drive.ReadTOC(disc, true) && !slowdowns && !blocks);
    Expect("skipping the scan creates no file or notification", logs.Count() == beforeCancel && notices.str().empty());
    Reset({0,3000}, {0,0}, Fault::DataOnly);
    disc = {};
    Expect("data-only TOC produces no empty pregap log", drive.ReadTOC(disc) &&
        !disc.subchannelWarnings && disc.pregapDiagnostics.empty() && logs.Count() == beforeCancel && notices.str().empty());

    Reset({0,3000}, {0,10});
    recovery = Recovery::Good;
    reportRoot = logs.root / L"blocked";
    std::ofstream(reportRoot) << "blocking file";
    disc = {};
    display.str("");
    Expect("log write failure leaves the scan, diagnostics and existing files intact",
        drive.ReadTOC(disc) && disc.tracks[1].pregapLBA == 2990 &&
        disc.pregapDiagnostics.find("[verified]") != std::string::npos &&
        notices.str().empty() && display.str().find("Could not save the pregap log") != std::string::npos &&
        logs.Count() == beforeCancel && ReadLog(reportRoot) == "blocking file");
    reportRoot = logs.root;
    Reset({0,3000}, {0,150}, Fault::NoQ);
    disc = {};
    display.str("");
    {
        DiscAdvice::ConsoleSummary console(true);
        const bool ok = drive.ReadTOC(disc);
        const bool deferred = display.str().find(further) == std::string::npos;
        PrintDiscInfo(disc);
        Console::Success("Disc rescan complete.\n");
        console.Finish(ok, false, disc.pregapAdvice);
        const auto screen = display.str();
        const auto footer = screen.find("[OK] Disc rescan complete.\n\n=== Disc recommendation ===\nFurther testing recommended\n");
        Expect("rescan shows one recommendation below the track list and completion message",
            ok && deferred && footer != screen.npos && screen.find("=== Disc Info ===") < footer && testingOnly());
        Expect("console heading stays out of the saved pregap report",
            ReadLog(ReportedLog()).find("=== Disc recommendation ===") == screen.npos);
        Expect("skipping the next pregap scan clears the previous recommendation",
            drive.ReadTOC(disc, true) && !disc.pregapAdvice);
    }
    Reset({0,3000}, {0,10});
    recovery = Recovery::Good;
    disc = {};
    display.str("");
    {
        DiscAdvice::ConsoleSummary console(true);
        const bool ok = drive.ReadTOC(disc);
        console.Finish(ok, false, disc.pregapAdvice);
        Expect("clean rescan limits its conclusion to pregaps", ok &&
            display.str().ends_with("=== Disc recommendation ===\nNo action suggested by the pregap scan.\n"));
    }
    for (const auto missing : {Fault::FirstQMissing, Fault::FirstSeparated}) {
        Reset({0,3000}, {0,150}, missing);
        disc = {}; Expect("incomplete first-track Q scan completes", drive.ReadTOC(disc));
        Expect("missing first-track Q evidence never shifts the TOC origin", disc.tracks[0].index01LBA == 0);
    }
    Reset({750,3000}, {750,150}, Fault::FirstFalseCoarse);
    disc = {}; Expect("first-track false coarse hit scan completes", drive.ReadTOC(disc));
    Expect("first-track false coarse hit falls back to real gap", votedAt[750 - 145] > 0);

    Reset({0,3000}, {0,150});
    g_interrupt.SetInterrupted(true);
    disc = {}; Expect("already-cancelled scan returns failure", !drive.ReadTOC(disc));
    Expect("already-cancelled scan issues no Q reads", singles == 0 && voted == 0);
    for (const auto cancel : {Fault::CancelCoarse, Fault::CancelFine, Fault::CancelFirstRefinement}) {
        Reset(cancel == Fault::CancelFirstRefinement ? std::vector<DWORD>{750,3000} : std::vector<DWORD>{0,3000},
              cancel == Fault::CancelFirstRefinement ? std::vector<DWORD>{750,150} : std::vector<DWORD>{0,150}, cancel);
        disc = {};
        Expect("cancellation returns failure " + std::to_string(static_cast<int>(cancel)), !drive.ReadTOC(disc));
        Expect("cancelled scan does not inspect hidden audio", hiddenCalls == 0);
        Expect("cancelled scan issues no further Q reads", readsAfterCancel == 0);
        Expect("cancelled scan restores drive speed", speed == 0);
    }
    g_interrupt.SetInterrupted(false);
    std::cout.rdbuf(previousOutput);
    std::cerr << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
