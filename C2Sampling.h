#pragma once
#include "DiscTypes.h"
#include "DiscRotReadConsistency.h"
#include <algorithm>

namespace C2Sampling {
using DiscRot::AudioRanges;

// Restrict probes, preparation and both passes to known program audio.
// Validate the original track boundaries before filtering by session.
inline bool Programs(const DiscInfo& disc, AudioRanges& ranges) {
	if (!disc.leadOutLBA || disc.leadOutLBA > 450000 || disc.selectedSession < 0) return false;
	DWORD next = 0;
	int previous = 0;
	for (const auto& t : disc.tracks) {
		const DWORD first = !t.isAudio ? t.startLBA : t.trackNumber == 1 ? 0 : t.pregapLBA;
		if (t.trackNumber <= previous || t.trackNumber > 99 || first < next ||
			t.startLBA > t.endLBA || t.endLBA >= disc.leadOutLBA) return false;
		next = t.endLBA + 1;
		previous = t.trackNumber;
		if (!t.isAudio) continue;
		if (t.pregapLBA > t.startLBA ||
			(t.session == 1 && disc.audioLeadOutLBA && t.endLBA >= disc.audioLeadOutLBA)) return false;
		DWORD start = std::max(t.startLBA, t.index01LBA);
		if (t.qIndexes) {
			start = t.qIndexes->index01LBA;
			if (t.qIndexes->index00LBA < first || t.qIndexes->index00LBA > start) return false;
		}
		if (start > t.endLBA) return false;
		if (!disc.selectedSession || t.session == disc.selectedSession)
			ranges.emplace_back(start, t.endLBA);
	}
	return true;
}

// Exclude every target and its read-ahead guard, even across a track
// boundary. The sites and normalized audio ranges are sorted by LBA.
template<class Sites, class Address>
DiscRot::EvictionSpace OutsideTargets(const AudioRanges& audio, const Sites& rows, Address address) {
	DiscRot::EvictionSpace space;
	auto add = [&](DWORD first, DWORD end) {
		if (first >= end) return;
		space.spans.emplace_back(first, end);
		space.available += end - first;
	};
	for (auto [lo, hi] : audio) {
		for (const auto& row : rows) {
			const DWORD at = address(row);
			if (at + 75 < lo) continue;
			if (at > hi + 75) break;
			if (at > 75) add(lo, at - 75);
			lo = std::max(lo, at + 76);
		}
		add(lo, hi + 1);
	}
	return space;
}

inline bool Flagged(const BYTE* bitmap, int index) {
	return (bitmap[index >> 3] & (0x80 >> (index & 7))) != 0;
}
} // namespace C2Sampling
