#pragma once
#include "Constants.h"
#include <array>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <utility>

namespace PregapCrc {
using Packet = std::array<BYTE, 12>;

inline bool Matches(const Packet& q) {
	const auto stored = static_cast<uint16_t>((q[10] << 8) | q[11]);
	const auto crc = SubchannelCRC16(q.data(), 10);
	return stored == crc || stored == (crc ^ 0xffff);
}

// Only position Q carries two MSF clocks. ADR 2/3 borrow those bytes
// for a catalog number or ISRC, with just an absolute frame in byte 9.
inline std::optional<std::string> DecodeQMetadata(const PregapCrc::Packet& q) {
	if (q[9] >= 0x75 || (q[9] & 15) > 9) return {};
	const bool isrc = (q[0] & 15) == 3;
	std::string code;
	if (isrc) {
		if ((q[4] & 3) || (q[8] & 15)) return {};
		const unsigned packed = (unsigned(q[1]) << 24) | (unsigned(q[2]) << 16) |
			(unsigned(q[3]) << 8) | q[4];
		for (int shift = 26; shift >= 2; shift -= 6) {
			const unsigned c = (packed >> shift) & 63;
			if (c >= 0x11 && c <= 0x2a) code += static_cast<char>('A' + c - 0x11);
			else if (c <= 9 && code.size() >= 2) code += static_cast<char>('0' + c);
			else return {};
		}
	} else if ((q[0] & 15) != 2 || (q[7] & 15) || q[8]) return {};
	const int offset = isrc ? 5 : 1;
	for (int i = 0; i < (isrc ? 7 : 13); ++i) {
		const int digit = (q[offset + i / 2] >> (i % 2 ? 0 : 4)) & 15;
		if (digit > 9) return {};
		code += static_cast<char>('0' + digit);
	}
	return code;
}

struct Repair {
	Packet packet;
	size_t byte;
	BYTE mask;
	int track, index, relative;
};

// Test the entire codeword before applying any position constraints. The
// desired address must never be used to choose between multiple repairs.
inline std::optional<Repair> UniqueRepair(const Packet& original, DWORD target) {
	if (Matches(original)) return {};
	Packet candidate = original;
	std::optional<Repair> match;
	for (size_t byte = 0; byte < candidate.size(); ++byte) {
		for (unsigned bit = 0; bit < 8; ++bit) {
			const BYTE mask = static_cast<BYTE>(1u << bit);
			candidate[byte] ^= mask;
			if (Matches(candidate)) {
				if (match) return {};
				match = Repair{candidate, byte, mask, 0, 0, 0};
			}
			candidate[byte] ^= mask;
		}
	}
	if (!match) return {};
	const auto& q = match->packet;
	// Only audio position records have the required layout. Both clocks
	// must be valid BCD, including the seconds and 75-frame limits.
	if ((q[0] & 0x4f) != 1 || !q[1] || q[6] != 0) return {};
	for (int i : {1, 2, 3, 4, 5, 7, 8, 9})
		if (q[i] >= 0xa0 || (q[i] & 15) > 9) return {};
	if (q[4] >= 0x60 || q[5] >= 0x75 || q[8] >= 0x60 || q[9] >= 0x75) return {};
	auto frames = [&](int at) {
		return BcdToBin(q[at]) * 4500 + BcdToBin(q[at + 1]) * 75 + BcdToBin(q[at + 2]);
	};
	const int absolute = frames(7);
	if (absolute < 150 || static_cast<DWORD>(absolute - 150) != target) return {};
	match->track = BcdToBin(q[1]);
	match->index = BcdToBin(q[2]);
	match->relative = frames(3);
	return match;
}

// Independent command layouts only. Repeated copies of the same buffer
// or differently damaged raw packets cannot manufacture a majority.
struct Consensus {
	std::optional<Packet> original;
	std::set<std::pair<DWORD, DWORD>> layouts;
	bool split = false;

	void Observe(const Packet& q, DWORD first, DWORD count) {
		if ((q[0] & 15) != 1 || Matches(q)) return;
		if (original && *original != q) { split = true; return; }
		original = q;
		layouts.emplace(first, count);
	}
	bool Ready() const { return original && !split && layouts.size() >= 3; }
};
} // namespace PregapCrc
