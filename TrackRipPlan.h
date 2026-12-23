#pragma once
#include "DiscTypes.h"
#include "SecureRipTypes.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace TrackRip {
using Pcm = std::array<BYTE, AUDIO_SECTOR_SIZE>;

// One output track. [first, end) is the exact set of physical sectors that
// contribute samples, including a partial sector shared with another track.
struct Slice {
    int number = 0;
    DWORD count = 0;
    DWORD first = 0, end = 0;
    uint64_t sourceByte = 0, leadingSilence = 0, audioBytes = 0;

    bool Affected(const std::vector<DWORD>& sortedErrors) const {
        auto it = std::lower_bound(sortedErrors.begin(), sortedErrors.end(), first);
        return it != sortedErrors.end() && *it < end;
    }

    bool Sector(const DiscInfo& read, DWORD index, Pcm& pcm) const {
        if (index >= count) return false;
        const uint64_t begin = uint64_t{index} * pcm.size();
        const uint64_t lo = (std::max)(begin, leadingSilence);
        const uint64_t hi = (std::min)(begin + pcm.size(), leadingSilence + audioBytes);
        pcm.fill(0);
        for (auto pos = lo; pos < hi;) {
            const auto offset = sourceByte + (pos - leadingSilence);
            const size_t sector = static_cast<size_t>(offset / pcm.size());
            const size_t skip = offset % pcm.size();
            const size_t n = (std::min)(size_t(hi - pos), pcm.size() - skip);
            if (sector >= read.rawSectors.size() || read.rawSectors[sector].size() < pcm.size())
                return false;
            std::memcpy(pcm.data() + (pos - begin), read.rawSectors[sector].data() + skip, n);
            pos += n;
        }
        return true;
    }
};

struct Plan {
    std::vector<TrackInfo> reads;
    std::vector<Slice> tracks;

    // Offset in stereo sample frames. Clip at genuine audio boundaries only.
    // Keep pregaps available as guard samples, never as extra output duration.
    bool Build(const DiscInfo& disc, const std::vector<int>& selected) {
        if (!disc.leadOutLBA || disc.leadOutLBA > 450000 || selected.empty()) return false;
        struct Run { DWORD first, end; };
        std::vector<Run> audio;
        DWORD previousEnd = 0;
        for (const auto& t : disc.tracks) {
            if (t.startLBA < previousEnd || t.endLBA < t.startLBA || t.endLBA >= disc.leadOutLBA)
                return false;
            if (t.isAudio && t.session == 1) {
                if (disc.audioLeadOutLBA && t.endLBA >= disc.audioLeadOutLBA) return false;
                DWORD first = t.pregapLBA >= previousEnd && t.pregapLBA <= t.startLBA
                    ? t.pregapLBA : t.startLBA;
                if (!audio.empty() && audio.back().end == first) audio.back().end = t.endLBA + 1;
                else audio.push_back({first, t.endLBA + 1});
            }
            previousEnd = t.endLBA + 1;
        }

        constexpr int64_t size = AUDIO_SECTOR_SIZE;
        uint64_t packed = 0;
        for (int index : selected) {
            const auto& t = disc.tracks.at(index);
            auto run = std::find_if(audio.begin(), audio.end(), [&](Run r) {
                return r.first <= t.startLBA && t.endLBA < r.end;
            });
            if (run == audio.end() || !t.isAudio || t.session != 1 || t.trackNumber < 1 ||
                t.trackNumber > 99 || (!tracks.empty() && t.trackNumber <= tracks.back().number))
                return false;
            Slice slice{t.trackNumber, t.endLBA - t.startLBA + 1};
            const int64_t start = size * t.startLBA + int64_t{disc.driveOffset} * 4;
            const auto lo = (std::max)(start, size * run->first);
            const auto hi = (std::min)(start + size * slice.count, size * run->end);
            if (lo >= hi) return false; // never certify an entirely synthetic track
            slice.first = static_cast<DWORD>(lo / size);
            slice.end = static_cast<DWORD>((hi + size - 1) / size);
            slice.leadingSilence = lo - start;
            slice.audioBytes = hi - lo;

            // Adjacent outputs can consume different halves of one sector.
            // Read it once, and attribute errors to both consumers.
            const DWORD next = reads.empty() ? 0 : reads.back().endLBA + 1;
            const DWORD firstNew = (std::max)(slice.first, next);
            slice.sourceByte = (packed - (firstNew - slice.first)) * size + lo % size;
            if (firstNew < slice.end) {
                TrackInfo range;
                range.trackNumber = t.trackNumber;
                range.startLBA = range.pregapLBA = firstNew;
                range.endLBA = slice.end - 1;
                reads.push_back(range);
                packed += slice.end - firstNew;
            }
            tracks.push_back(slice);
        }
        return !reads.empty();
    }

    uint64_t SpaceRequired(bool flac) const {
        uint64_t total = 1024 * 1024, peakScratch = 0;
        for (const auto& track : tracks) {
            const uint64_t wav = uint64_t{track.count} * AUDIO_SECTOR_SIZE + 44;
            total += wav + uint64_t{track.count} * 16; // manifest LBA lists
            if (flac) {
                total += wav / 16 + 65536; // allow incompressible frames and metadata
                peakScratch = (std::max)(peakScratch, 2 * wav); // source and decoded WAVs
            }
        }
        return total + peakScratch;
    }
};

inline std::vector<DWORD> ProblemSectors(const DiscInfo& read, const SecureRipResult& secure) {
    auto errors = read.badSectors;
    for (const auto& entry : secure.problemSectors) errors.push_back(entry.lba);
    std::sort(errors.begin(), errors.end());
    errors.erase(std::unique(errors.begin(), errors.end()), errors.end());
    return errors;
}
} // namespace TrackRip
