#define NOMINMAX
#include "BurnVerification.h"
#include <algorithm>
#include <cstdio>
#include <iostream>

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
    case Recording::Inconclusive: return "Disc recorded. Verification inconclusive.";
    case Recording::Simulated: return "Simulation completed. No data burned.";
    default: return "Disc recording failed.";
    }
}

std::string Describe(const Audio& audio) {
    std::ostringstream text;
    if (audio.match == Match::Different) {
        text << "Audio different";
        if (audio.firstDifference != MAXDWORD) text << " at source LBA " << audio.firstDifference;
    } else if (audio.match == Match::Unknown) text << "Audio incomplete";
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
    const auto text = std::string("# OptiScan burn verification\n# Completed (local): ") + stamp + "\n" + report;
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
