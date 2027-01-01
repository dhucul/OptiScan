#define NOMINMAX
#include "BurnVerification.h"
#include "BuildInfo.h"
#include <algorithm>
#include <cstdio>
#include <iostream>
#include <tuple>

namespace BurnFidelity {
namespace {
// The existing AccurateRip API prints IDs and track CRCs to cout. Route just
// those calls to the report and restore the GUI sink even on allocation failure.
class CaptureDetails {
    std::ios::fmtflags flags = std::cout.flags();
    char fill = std::cout.fill();
    std::streambuf* previous;
public:
    explicit CaptureDetails(std::ostringstream& log) : previous(std::cout.rdbuf(log.rdbuf())) {}
    ~CaptureDetails() {
        std::cout.rdbuf(previous);
        std::cout.flags(flags);
        std::cout.fill(fill);
    }
};

enum class QPriority { Start, Boundary, Supporting, Elapsed };

// Use the selected layout, including playback gaps moved away from CUE
// positions and both sets of boundaries on an archival recording.
QPriority PriorityAt(const Image& image, DWORD at) {
    auto priority = QPriority::Supporting;
    for (const auto& source : image.tracks) {
        const auto t = image.Expected(source);
        if (at == t.index01 || at == t.toc) return QPriority::Start;
        if (at == t.edge || at == t.cueEdge || at + 1 == t.edge || at + 1 == t.cueEdge ||
            at + 1 == t.toc || at + 1 == t.index01) {
            priority = QPriority::Boundary;
        } else if (priority != QPriority::Boundary && image.mode == BurnMode::Playback &&
            at > t.toc && at - t.toc <= 2) {
            priority = QPriority::Elapsed;
        }
    }
    return priority;
}

std::string PacketLabel(const Q& q) {
    const auto adr = q[0] & 15;
    if (adr == 1) return "position";
    return std::string(adr == 2 ? "MCN " : "ISRC ") +
        PregapCrc::DecodeQMetadata(q).value_or("(undecodable)");
}

// Align an audio-only, contiguous cache in place, without a second disc-sized
// allocation. Only direct checksums may use this view. Never let a Frame450
// search shift a checksum window into the unobserved edge.
bool AlignForDirectCheck(DiscInfo& disc, int shift) {
    constexpr int frames = AUDIO_SECTOR_SIZE / 4;
    const auto missing = std::abs(shift);
    auto& sectors = disc.rawSectors;
    // AccurateRip excludes 5 sectors at the end and 5 sectors minus one
    // sample at track 1's start. An initial pregap is also outside the CRC.
    if (!shift || sectors.empty() || disc.tracks.empty() ||
        (shift > 0 && missing > 5 * frames) ||
        (shift < 0 && missing >= (5LL + disc.tracks.front().startLBA) * frames) ||
        size_t(missing) >= sectors.size() * frames) return false;
    const size_t whole = missing / frames, bytes = (missing % frames) * 4;
    // Copy toward the displaced edge last, so each source is still intact.
    for (size_t i = 0; i < sectors.size(); ++i) {
        const auto index = [&](size_t n) { return shift > 0 ? n : sectors.size() - n - 1; };
        auto* out = sectors[index(i)].data();
        if (i + whole >= sectors.size()) {
            memset(out, 0, AUDIO_SECTOR_SIZE);
            continue;
        }
        const auto* in = sectors[index(i + whole)].data();
        memmove(out + (shift < 0 ? bytes : 0), in + (shift > 0 ? bytes : 0), AUDIO_SECTOR_SIZE - bytes);
        if (!bytes) continue;
        auto* tail = out + (shift > 0 ? AUDIO_SECTOR_SIZE - bytes : 0);
        if (i + whole + 1 == sectors.size()) memset(tail, 0, bytes);
        else memcpy(tail, sectors[index(i + whole + 1)].data() +
            (shift < 0 ? AUDIO_SECTOR_SIZE - bytes : 0), bytes);
    }
    for (auto& record : disc.accurateRipPressings)
        for (auto& ref : record) ref.hasFrame450Checksum = false;
    return true;
}
}

RecordedTOC RecordedTOC::Parse(const Image& image, const BYTE* data, size_t length, bool rawWritten) {
    if (!data || length < 4 || image.tracks.empty()) return {};
    const int first = data[2], last = data[3];
    if (first < 1 || last < first || last > 99) return {};
    // Validate the drive's own track range, including exactly one lead-out.
    // A different track count can itself be a legitimate layout difference.
    const size_t declared = data[0] * 256u + data[1] + 2u;
    if (declared > length || declared != 4u + 8u * (last - first + 2)) return {};
    DWORD previous = 0;
    for (int track = first; track <= last + 1; ++track) {
        const BYTE* desc = data + 4 + 8 * (track - first);
        if ((desc[1] >> 4) != 1 || desc[2] != (track > last ? 0xaa : track)) return {};
        const DWORD start = (DWORD(desc[4]) << 24) | (DWORD(desc[5]) << 16) |
            (DWORD(desc[6]) << 8) | desc[7];
        if (start > 449849 || (track > first && start <= previous)) return {};
        previous = start;
    }
    if (SameTOC(image, data, declared, rawWritten)) return {Match::Same, {}};
    return {Match::Different, {data, data + declared}};
}

Recording EvaluateReadback(const Image& image, WriteDiscInternal::WriteMethod method, Match toc,
    const TrackReadback& checks, const Audio& audio) {
    using WriteDiscInternal::WriteMethod;
    if (image.mode == BurnMode::Archival && method == WriteMethod::SAO)
        return ArchivalSaoResult(toc, checks.gap, checks.index, checks.timing, checks.captured, audio);
    const bool raw = method == WriteMethod::RawPW;
    return ReadbackResult(image, raw, toc, checks.gap, checks.index,
        UsesCapturedQ(image.mode, raw) ? checks.captured : checks.timing, audio);
}

Recording IncompleteReadback(const Image& image, WriteDiscInternal::WriteMethod method, Match toc,
    const std::vector<TrackReadback>& checks, Match audio) {
    if (toc == Match::Different || audio == Match::Different) return Recording::Differences;
    // Apply the same reference as a completed pass. Only differences are final here.
    for (const auto& check : checks) {
        if (EvaluateReadback(image, method, toc, check, {}) == Recording::Differences)
            return Recording::Differences;
    }
    return Recording::Inconclusive;
}

// A verified SAO layout and an unverified original P-W capture can coexist.
// Never upgrade missing boundary evidence or hide a source contradiction.
Recording ArchivalSaoResult(Match toc, Match gaps, Match indexes, Match cueTiming,
    Match capturedTiming, const Audio& audio) {
    if (capturedTiming == Match::Different) return Recording::Differences;
    const auto layout = Verdict(toc, gaps, indexes, audio, true, cueTiming);
    if (layout == Recording::Verified || layout == Recording::VerifiedWithOffset)
        return Recording::SaoLayoutMatch;
    return layout;
}

TrackReadback CheckTrackQ(const Image& image, size_t i, Match toc, const Lookup& read,
    bool rawWritten) {
    const auto& track = image.tracks[i];
    const auto target = image.Expected(track, rawWritten);
    const auto end = i + 1 < image.tracks.size()
        ? image.Expected(image.tracks[i+1], rawWritten).cueEdge : image.sectors;
    const auto outcome = Compare(target, read, i ? image.tracks[i-1].number : 0);
    const auto timing = toc == Match::Same ? CheckTiming(target, end, read) : Match::Unknown;
    const auto captured = UsesCapturedQ(image.mode, rawWritten)
        ? CheckCapturedTiming(image, track, read) : Match::Unknown;
    TrackReadback result{outcome.gap, outcome.index, timing, captured};
    // Firmware may put a catalog/ISRC at the last LBA of the previous
    // program. Check both sides, but never claim a directly observed edge.
    if (i && target.edge >= 3 && target.exactEdge && outcome.gap == Match::Unknown &&
        outcome.index == Match::Same && timing == Match::Same && target.index01 == target.toc &&
        target.edge == target.cueEdge) {
        const auto slot = read(target.edge - 1);
        const auto& prev = image.tracks[i-1];
        if (slot && slot->evidence == QEvidence::GeneratedMetadata && target.edge - 3 >= prev.toc) {
            const auto a = read(target.edge - 3), b = read(target.edge - 2);
            result.bracketed = a && b && a->IsPosition() && b->IsPosition() &&
                a->track == prev.number && b->track == prev.number && a->index >= 1 &&
                b->index == a->index && a->relative == int(target.edge - 3 - prev.toc) &&
                b->relative == a->relative + 1;
        }
    }
    return result;
}

std::string UnconfirmedPregaps(const Image& image, const std::vector<TrackReadback>& checks,
    bool rawWritten) {
    std::ostringstream message;
    for (size_t i = 0; i < checks.size() && i < image.tracks.size(); ++i) {
        if (checks[i].gap != Match::Unknown) continue;
        const auto& track = image.tracks[i];
        const auto target = image.Expected(track, rawWritten);
        if (message.tellp() > 0) message << ", ";
        message << "T" << track.number << " (CUE " << track.toc - track.cueEdge;
        if (target.knownStart && target.exactEdge && target.index01 - target.edge != track.toc - track.cueEdge)
            message << ", expected " << target.index01 - target.edge;
        message << " frames";
        if (checks[i].bracketed) message << ", adjacent clocks agree";
        message << ")";
    }
    return message.str();
}

void TrackReadback::Update(const TrackReadback& next) {
    bracketed = next.bracketed;
    if (gap != Match::Different) gap = next.gap;
    if (index != Match::Different) index = next.index;
    if (timing != Match::Different) timing = next.timing;
    if (captured != Match::Different) captured = next.captured;
}

std::optional<Point> ReadbackRetries::Position(const Image& image, DWORD at, const Query& query) {
    unresolved.erase(at);
    return Probe(image, at, query, false, {});
}

bool ReadbackRetries::RecheckMissing(const Image& image, Samples& samples, const Query& query) {
    // A low LBA must not give an optional clock precedence over a missing
    // start. Within each class prefer samples that need just one more vote.
    std::vector<std::tuple<QPriority, bool, DWORD>> pending;
    for (const auto& [at, prior] : unresolved)
        pending.emplace_back(PriorityAt(image, at), !prior, at);
    std::sort(pending.begin(), pending.end());

    bool changed = false;
    for (const auto& [priority, needsTwo, at] : pending) {
        if (qCommands >= MaxQCommands) break;
        auto it = samples.find(at);
        if (it == samples.end() ||
            (it->second && it->second->evidence != QEvidence::UnconfirmedPosition)) continue;
        log << "Q LBA " << at << " after audio readback | "
            << (needsTwo ? "no prior vote" : "one prior vote") << '\n';
        const auto next = Probe(image, at, query, true, unresolved.at(at));
        if (next != it->second) {
            it->second = next;
            changed = true;
        }
    }
    unresolved.clear();
    return changed;
}

std::optional<Point> ReadbackRetries::Probe(const Image& image, DWORD at, const Query& query,
    bool afterAudio, std::optional<Point> vote) {
    if (at >= image.sectors) return {};
    const auto conflict = Point::Marker(QEvidence::Conflict);
    using Windows = std::array<std::pair<DWORD, DWORD>, 3>;
    constexpr Windows wide{{{8, 24}, {12, 21}, {6, 17}}};
    constexpr Windows focused{{{0, 1}, {1, 5}, {7, 8}}};
    constexpr std::array modes{Mode::RawPW, Mode::QOnly, Mode::AudioQ};
    unsigned limit = MaxQCommands;
    // A command counts at most once, even if the drive returns duplicate LBAs.
    // Use the Q clock for the address, never the slot in the transfer.
    auto window = [&](DWORD before, DWORD length, bool retry) -> std::optional<Point> {
        const DWORD first = at > before ? at - before : 0;
        const DWORD count = std::min(length, image.sectors - first);
        for (auto mode : modes) {
            if (retry && qCommands >= limit) break;
            if (retry) ++qCommands;
            ScsiDrive::PregapReadStats stats;
            stats.trace.requested = at;
            std::optional<Point> found;
            const auto positions = query(first, count, mode, stats, retry);
            const auto& q = stats.trace.bytes;
            if (mode == Mode::RawPW && stats.trace.present &&
                ((q[0] & 15) == 2 || (q[0] & 15) == 3) && Valid(q) &&
                q[9] == BinToBcd(BYTE(at % 75))) {
                const bool hasSource = (image.ready || image.partial) && at < image.sub.size();
                const auto expected = hasSource ? Extract(image.sub[at]) : Q{};
                if (hasSource && q == expected) {
                    found = Point::Marker(QEvidence::MatchingMetadata, q);
                } else if (hasSource && ((image.mode == BurnMode::Archival && image.ready) ||
                    (image.mode == BurnMode::RawAsSaved && !driveGenerated && Valid(expected)))) {
                    // Neither a displaced position in this command nor a later
                    // matching packet can erase a difference in the raw slot.
                    log << "Q LBA " << at << " metadata mismatch | expected " << PacketLabel(expected)
                        << " | observed " << PacketLabel(q) << (retry ? " on retry\n" : "\n");
                    return Point::Marker(QEvidence::MetadataMismatch, q);
                } else if (driveGenerated && PregapCrc::DecodeQMetadata(q)) {
                    found = Point::Marker(QEvidence::GeneratedMetadata, q);
                }
            }
            for (const auto& p : positions) {
                if (p.lba != at || !p.crcChecked || p.relativeFrames < 0) continue;
                const Point position{p.track, p.index, p.relativeFrames, QEvidence::Position, p.control};
                if (found && *found != position) return conflict;
                found = position;
            }
            if (found) return found;
            if (retry) {
                const char* form = mode == Mode::RawPW ? "raw" : mode == Mode::QOnly ? "Q-only" : "audio+Q";
                log << "  Q LBA " << at << " | " << form << " " << first << "-" << first+count-1
                    << " | no usable vote, requested slot " << stats.trace.result << '\n';
            }
        }
        return {};
    };

    if (!afterAudio) {
        const auto direct = window(4, 9, false);
        if (direct) {
            if (*direct == conflict) log << "Q LBA " << at << " conflicting Q in one command\n";
            return direct;
        }
        // Preserve room for a later boundary to try all wide and focused
        // reads. The post-audio pass can spend any unused reserve.
        if (PriorityAt(image, at) == QPriority::Elapsed) {
            constexpr unsigned reserve = unsigned((wide.size() + focused.size()) * modes.size());
            static_assert(reserve < MaxQCommands);
            limit -= reserve;
        }
    }
    const unsigned initial = qCommands;
    // Once the drive has read the audio, isolate the target and try it near
    // the beginning and end of short transfers. All attempts share one cap.
    for (auto [before, length] : (afterAudio ? focused : wide)) {
        if (qCommands >= limit) break;
        const auto next = window(before, length, true);
        if (!next) continue;
        if (next->evidence == QEvidence::MetadataMismatch) return next;
        if (*next == conflict || (vote && *vote != *next)) {
            log << "Q LBA " << at << " conflicting Q after " << qCommands-initial << " retry commands\n";
            return conflict;
        }
        if (vote) {
            ++qRecovered;
            log << "Q LBA " << at << " no initial position | two checks agree after "
                << qCommands-initial << " retry commands\n";
            return vote;
        }
        vote = next;
        log << "Q LBA " << at << " first vote ";
        if (vote->IsPosition()) log << vote->track << ' ' << vote->index << ' ' << vote->relative;
        else log << (vote->evidence == QEvidence::GeneratedMetadata ? "drive metadata" : "matching metadata");
        log << '\n';
    }
    if (!afterAudio) unresolved[at] = vote;
    log << "Q LBA " << at << " no initial position | insufficient evidence after "
        << qCommands-initial << " retry commands\n";
    // The pending vote above remains comparable with a later raw observation.
    // Expose a tentative position to the verifier even if the budget ran out.
    if (vote && vote->IsPosition()) {
        vote->evidence = QEvidence::UnconfirmedPosition;
        return vote;
    }
    return {};
}

bool ReadbackRetries::Confirm(DWORD sectors, DWORD first, DWORD count, DWORD different,
    BYTE* block, const Reread& reread) {
    if (!count || count > 24 || first >= sectors || count > sectors-first || audioBlocks >= MaxAudioRetryBlocks)
        return false;
    ++audioBlocks;
    log << "Initial audio difference at source LBA " << different << " | disc LBAs "
        << first << "-" << first+count-1 << '\n';
    // First reread in one transfer (up to 27 sectors), then split a wider
    // window into smaller commands. Compare complete disc blocks, including
    // any samples excluded from the offset-adjusted local comparison.
    const size_t bytes = size_t(count) * AUDIO_SECTOR_SIZE;
    std::vector<BYTE> buffer((count + 8) * AUDIO_SECTOR_SIZE), candidate(bytes);
    for (unsigned pass = 0; pass < 2; ++pass) {
        const DWORD prefix = std::min(first, pass ? 4ul : 1ul);
        const DWORD start = first - prefix;
        const DWORD end = std::min(sectors, first + count + (pass ? 4ul : 2ul));
        const DWORD limit = pass ? 16 : 27;
        for (DWORD pos = start; pos < end; pos += limit) {
            if (!reread(pass, pos, std::min(limit, end-pos),
                buffer.data() + size_t(pos-start) * AUDIO_SECTOR_SIZE)) {
                log << "  Reread " << pass+1 << " failed at disc LBA " << pos << '\n';
                return false;
            }
        }
        const BYTE* data = buffer.data() + size_t(prefix) * AUDIO_SECTOR_SIZE;
        log << "  Reread " << pass+1 << " LBAs " << start << "-" << end-1
            << (memcmp(data, block, bytes) ? " differs from initial read\n" : " repeats initial read\n");
        if (!pass) memcpy(candidate.data(), data, bytes);
        else if (memcmp(candidate.data(), data, bytes)) {
            log << "  Rereads disagree. Keeping the initial difference.\n";
            return false;
        }
    }
    memcpy(block, candidate.data(), bytes);
    log << "  Two rereads agree. Rechecking disc audio against the BIN.\n";
    return true;
}

ObserveAudio BurnAccurateRip::Prepare(const Image& image, Match toc, Fetch lookup) {
    if (toc != Match::Same || !image.sectors || image.tracks.empty()) {
        log << "AccurateRip skipped. Recorded TOC was not confirmed.\n";
        return {};
    }
    try {
        disc.leadOutLBA = image.sectors;
        // No audio is omitted. Each CRC extends to the next TOC INDEX 01,
        // independently of the pregap split and the chosen Q timing.
        for (const auto& t : image.tracks) {
            if (!disc.tracks.empty()) disc.tracks.back().endLBA = t.toc - 1;
            TrackInfo track;
            track.trackNumber = t.number;
            track.startLBA = track.index01LBA = t.toc;
            track.pregapLBA = disc.tracks.empty() ? 0 : t.toc;
            track.endLBA = image.sectors - 1;
            disc.tracks.push_back(track);
        }
        CaptureDetails capture(log);
        if (!lookup(disc, disc.accurateRipPressings) || disc.accurateRipPressings.empty()) {
            status = disc.accurateRipLookupAttempted ? Database::NoRecords : Database::Unavailable;
            return {};
        }
        disc.rawSectors.reserve(image.sectors);
        status = Database::Inconclusive;
        return [this](DWORD at, DWORD count, const BYTE* pcm) { Capture(at, count, pcm); };
    } catch (const std::bad_alloc&) {
        log << "AccurateRip lookup or cache allocation failed.\n";
        status = Database::Unavailable;
        return {};
    }
}

void BurnAccurateRip::Capture(DWORD first, DWORD count, const BYTE* data) {
    if (status != Database::Inconclusive) return;
    if (first != disc.rawSectors.size() || count > disc.leadOutLBA - first || !data) {
        log << "Noncontiguous AccurateRip readback.\n";
        status = Database::Unavailable;
        return;
    }
    try {
        for (DWORD i = 0; i < count; ++i, data += AUDIO_SECTOR_SIZE)
            disc.rawSectors.emplace_back(data, data + AUDIO_SECTOR_SIZE);
    } catch (const std::bad_alloc&) {
        disc.rawSectors.clear();
        status = Database::Unavailable;
        log << "Insufficient memory for AccurateRip readback.\n";
    }
}

Database BurnAccurateRip::Finish(const Audio& audio) {
    if (status != Database::Inconclusive) return status;
    if (disc.rawSectors.size() != disc.leadOutLBA) {
        log << "AccurateRip incomplete. Read " << disc.rawSectors.size() << " of "
            << disc.leadOutLBA << " sectors.\n";
        return status;
    }
    try {
        CaptureDetails capture(log);
        using Result = AccurateRipVerificationResult;
        // Give the standard shared-offset search the complete, unmodified
        // recording first. A pressing may lack Frame450 probes, so also try
        // the measured offset when the entire checksum range was observed.
        auto result = AccurateRip::VerifyCRCs(disc, disc.accurateRipPressings);
        if (result != Result::Verified && audio.shift && AlignForDirectCheck(disc, audio.shift)) {
            log << "Retry at measured readback offset " << audio.shift << " samples.\n";
            const auto aligned = AccurateRip::VerifyCRCs(disc, disc.accurateRipPressings);
            if (aligned == Result::Verified) result = aligned;
        }
        if (result == Result::Verified) status = Database::Verified;
        if (result == Result::Mismatch) status = Database::Mismatch;
    } catch (const std::bad_alloc&) {
        log << "Insufficient memory for AccurateRip checksums.\n";
    }
    return status;
}

const char* Describe(Database result) {
    switch (result) {
    case Database::Verified: return "verified";
    case Database::Mismatch: return "mismatch";
    case Database::NoRecords: return "no records";
    case Database::Unavailable: return "unavailable";
    case Database::Skipped: return "skipped";
    default: return "inconclusive";
    }
}

const char* Describe(Recording result) {
    switch (result) {
    case Recording::Verified: return "Disc recorded and verified.";
    case Recording::VerifiedWithOffset: return "Disc recorded. Layout and overlapping audio verified.";
    case Recording::ReferenceMismatch: return "Disc recorded. AccurateRip mismatch.";
    case Recording::Differences: return "Disc recorded with readback differences.";
    case Recording::SaoLayoutMatch:
        return "Disc recorded. CUE layout and compared audio match. SAO regenerated subchannels, so archival P-W preservation is unverified.";
    case Recording::Inconclusive: return "Disc recorded. Verification inconclusive.";
    case Recording::FinalizationUnconfirmed:
        return "Recording submitted. Finalization unconfirmed. Check the disc before retrying.";
    case Recording::Simulated: return "Simulation completed. No data burned.";
    case Recording::EraseCancelled: return "Erase cancelled before submission. Writing stopped.";
    case Recording::ErasePending: return "Erase unconfirmed. The drive may still be busy. Writing stopped.";
    case Recording::EraseCleanupFailed: return "Erase verified. Drive cleanup failed. Writing stopped.";
    default: return "Disc recording failed.";
    }
}

std::string Describe(const Audio& audio) {
    std::ostringstream text;
    if (audio.match == Match::Different) {
        text << "Audio different";
        if (audio.firstDifference != MAXDWORD) text << " at source LBA " << audio.firstDifference;
    } else if (audio.alignmentUncertain) text << "Audio inconclusive (alignment uncertain)";
    else if (audio.match == Match::Unknown) text << "Audio incomplete";
    else text << (audio.shift ? "Audio verified with offset" : "Audio match");
    if (audio.shift) {
        text << " (" << std::showpos << audio.shift << std::noshowpos
            << " samples, " << (audio.shift > 0 ? "last " : "first ")
            << std::abs(audio.shift) << " source samples unchecked)";
    }
    return text.str();
}

std::filesystem::path SaveBurnLog(const std::filesystem::path& root, const std::string& report) {
    namespace fs = std::filesystem;
    const auto directory = root / L"BurnLogs";
    std::error_code ec;
    fs::create_directories(directory, ec);
    if (ec) return {};
    SYSTEMTIME now{};
    GetLocalTime(&now);
    char stamp[32]{};
    std::snprintf(stamp, sizeof(stamp), "%04d-%02d-%02d_%02d-%02d-%02d-%03d",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    const auto text = std::string("# OptiScan burn verification\n# Completed (local): ") + stamp + "\n"
        + BuildInfo::Current().log + report;
    if (text.size() > MAXDWORD) return {};
    for (int i = 0; i < 100; ++i) {
        const auto file = directory / (std::string("Burn_") + stamp +
            (i ? "_" + std::to_string(i) : "") + ".log");
        const auto handle = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_EXISTS) continue;
            return {};
        }
        DWORD written = 0;
        const bool saved = WriteFile(handle, text.data(), DWORD(text.size()), &written, nullptr)
            && written == text.size();
        if (CloseHandle(handle) && saved) return file;
        DeleteFileW(file.c_str());
        return {};
    }
    return {};
}
}
