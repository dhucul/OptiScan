#pragma once
#include "Constants.h"
#include <windows.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace DiscRot {
using AudioRanges = std::vector<std::pair<DWORD, DWORD>>;

struct Phase1SectorResult {
    bool readable = false;
    bool observedC2 = false;
    bool recoveredReadFailure = false;
    bool verificationReadFailure = false;
    bool transientC2 = false;
    bool differingAudio = false;
    int c2Errors = 0;

    bool HasUnrecoveredFailure() const { return !readable || verificationReadFailure; }
};

inline AudioRanges NormalizeAudioRanges(AudioRanges ranges) {
    std::sort(ranges.begin(), ranges.end());
    AudioRanges merged;
    for (const auto& range : ranges) {
        if (range.second < range.first) continue;
        if (!merged.empty() && std::uint64_t{range.first} <= std::uint64_t{merged.back().second} + 1)
            merged.back().second = (std::max)(merged.back().second, range.second);
        else merged.push_back(range);
    }
    return merged;
}

inline std::uint64_t EvictionSectors(int bufferSizeKB) {
    return bufferSizeKB > 0 ? std::uint64_t(bufferSizeKB) * 1024 / AUDIO_SECTOR_SIZE + 1 : 0;
}

// Half-open intervals from normalized audio ranges. Exclude the entire group
// and 75 sectors of possible read-ahead on either side, even across data gaps.
struct EvictionSpace {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
    std::uint64_t available = 0;
};

inline EvictionSpace OutsideAudio(DWORD first, DWORD last, const AudioRanges& ranges) {
    EvictionSpace space;
    const std::uint64_t excludedStart = first > 75 ? first - 75 : 0;
    const std::uint64_t excludedEnd = std::uint64_t{last} + 76;
    for (const auto& range : ranges) {
        const std::uint64_t begin = range.first, end = std::uint64_t{range.second} + 1;
        auto add = [&](std::uint64_t lo, std::uint64_t hi) {
            if (hi > lo) { space.spans.emplace_back(lo, hi); space.available += hi - lo; }
        };
        add(begin, (std::min)(end, excludedStart));
        add((std::max)(begin, excludedEnd), end);
    }
    return space;
}

// Read more unique audio bytes than the drive's reported buffer holds. A seek
// alone does not evict audio. Accurate Stream says nothing about caching.
template<class ReadBlock, class Cancelled>
bool ReadEvictionSpace(const EvictionSpace& space, std::uint64_t required,
    ReadBlock readBlock, Cancelled cancelled) {
    if (!required || space.available < required) return false;
    constexpr DWORD blockSize = 24;
    std::array<BYTE, blockSize * AUDIO_SECTOR_SIZE> discard{};
    std::uint64_t remaining = required;
    for (const auto& span : space.spans) {
        for (auto lba = span.first; lba < span.second && remaining > 0;) {
            if (cancelled()) return false;
            const DWORD count = static_cast<DWORD>(std::min<std::uint64_t>(blockSize,
                (std::min)(remaining, span.second - lba)));
            if (!readBlock(static_cast<DWORD>(lba), count, discard.data())) return false;
            remaining -= count;
            lba += count;
        }
        if (remaining == 0) return !cancelled();
    }
    return false;
}

template<class ReadBlock, class Cancelled>
bool EvictAudioCacheRange(DWORD first, DWORD last, const AudioRanges& ranges, int bufferSizeKB,
    ReadBlock readBlock, Cancelled cancelled) {
    if (bufferSizeKB <= 0 || last < first) return false;
    return ReadEvictionSpace(OutsideAudio(first, last, ranges), EvictionSectors(bufferSizeKB),
        readBlock, cancelled);
}

// Sorted, distinct targets. Keep full sector bytes in bounded groups and
// prepare once between sweeps. On short discs shrink the group *before* I/O.
// A failed command must never trigger a cascade of per-sector flush attempts.
inline constexpr size_t kMaxBatch = 256;
struct RereadBatch {
    size_t count;
    std::uint64_t required;
    EvictionSpace space;

    RereadBatch(const std::vector<DWORD>& sites, size_t begin, const AudioRanges& ranges, int bufferKB,
        size_t remaining = kMaxBatch)
        : count((std::min)({kMaxBatch, remaining, sites.size() - begin})), required(EvictionSectors(bufferKB)) {
        if (!required || count == 0) return;
        const size_t limit = count;
        const DWORD first = sites[begin];
        for (;;) {
            const DWORD last = sites[begin + count - 1];
            space = OutsideAudio(first, last, ranges);
            if (space.available >= required || count == 1) break;
            count /= 2;
        }
        if (space.available < required) {
            // Keep consecutive unverifiable sites together without skipping
            // a later site that has enough room for cache preparation.
            while (count < limit) {
                const DWORD next = sites[begin + count];
                if (OutsideAudio(next, next, ranges).available >= required) break;
                ++count;
            }
            return;
        }
        // Prefer the end of the preceding audio extent over repeatedly
        // seeking to LBA 0. Otherwise use the following extent or combine runs.
        const DWORD last = sites[begin + count - 1];
        for (auto [lo, hi] : space.spans) {
            if (hi - lo >= required && (hi + 75 == first || lo == std::uint64_t{last} + 76)) {
                const auto start = hi <= first ? hi - required : lo;
                space.spans = {{start, start + required}};
                space.available = required;
                return;
            }
        }
    }

    template<class ReadBlock, class Cancelled>
    bool Prepare(ReadBlock readBlock, Cancelled cancelled) const {
        return ReadEvictionSpace(space, required, readBlock, cancelled);
    }
};

template<class ReadBlock, class Cancelled>
bool EvictAudioCache(DWORD target, const AudioRanges& ranges, int bufferSizeKB,
    ReadBlock readBlock, Cancelled cancelled) {
    return EvictAudioCacheRange(target, target, ranges, bufferSizeKB, readBlock, cancelled);
}

// Process one contiguous audio window. Pioneer retries and C2 verification
// are separate sweeps so a recovered, C2-positive sector gets a fresh third
// read. Cancellation discards the unfinished window, including partial counts.
template<class ReadC2, class ReadBlock, class Cancelled>
std::vector<Phase1SectorResult> ReadPhase1Group(DWORD first, DWORD count, bool pioneer,
    const AudioRanges& ranges, int bufferKB, ReadC2 read, ReadBlock readBlock, Cancelled cancelled) {
    using Audio = std::array<BYTE, AUDIO_SECTOR_SIZE>;
    std::vector<Phase1SectorResult> rows(count);
    std::vector<Audio> reference(pioneer ? count : 0);
    Audio scratch{};
    auto primary = [&](DWORD at) {
        const auto i = at - first;
        auto& row = rows[i];
        row.readable = read(at, pioneer ? reference[i].data() : scratch.data(), row.c2Errors);
        if (!row.readable) row.c2Errors = 0;
        row.observedC2 = row.c2Errors > 0;
    };
    for (DWORD i = 0; i < count; ++i) {
        if (cancelled()) return {};
        primary(first + i);
        if (cancelled()) return {};
    }
    if (!pioneer) return rows;

    auto sweep = [&](bool verify) {
        std::vector<DWORD> sites;
        for (DWORD i = 0; i < count; ++i)
            if (verify ? rows[i].observedC2 : !rows[i].readable) sites.push_back(first + i);
        for (size_t begin = 0; begin < sites.size();) {
            const RereadBatch batch(sites, begin, ranges, bufferKB);
            const bool cleared = batch.Prepare(readBlock, cancelled);
            for (size_t j = 0; j < batch.count; ++j) {
                if (cancelled()) return false;
                const DWORD at = sites[begin + j];
                auto& row = rows[at - first];
                if (!verify) {
                    primary(at);
                    row.recoveredReadFailure = row.readable;
                }
                else {
                    int c2 = 0;
                    if (!read(at, scratch.data(), c2)) row.verificationReadFailure = true;
                    else {
                        row.differingAudio = reference[at - first] != scratch;
                        if (cleared && c2 == 0 && !row.differingAudio) {
                            row.c2Errors = 0;
                            row.transientC2 = true;
                        }
                        else row.c2Errors = (std::max)(row.c2Errors, c2);
                    }
                }
                if (cancelled()) return false;
            }
            begin += batch.count;
        }
        return true;
    };
    if (!sweep(false) || !sweep(true)) return {};
    return rows;
}

struct ConsistencyResult {
    bool readable = true;
    bool cacheCleared = false;
    int mismatches = 0;
};

template<class ReadSector, class Evict, class Cancelled>
ConsistencyResult CheckReadConsistency(DWORD lba, int passes,
    ReadSector readSector, Evict evict, Cancelled cancelled) {
    ConsistencyResult result;
    if (passes < 2 || cancelled()) return result;
    std::array<BYTE, AUDIO_SECTOR_SIZE> reference{}, compare{};
    if (!readSector(lba, reference.data())) { result.readable = false; return result; }
    result.cacheCleared = true;
    for (int pass = 1; pass < passes; ++pass) {
        if (cancelled()) { result.cacheCleared = false; return result; }
        // Always attempt eviction, including on Accurate Stream drives.
        const bool cleared = evict(lba);
        result.cacheCleared = result.cacheCleared && cleared;
        if (cancelled()) { result.cacheCleared = false; return result; }
        if (!readSector(lba, compare.data())) { result.readable = false; return result; }
        if (std::memcmp(reference.data(), compare.data(), reference.size()) != 0)
            ++result.mismatches;
    }
    return result;
}
} // namespace DiscRot
