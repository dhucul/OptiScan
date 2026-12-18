#pragma once
#include "CopyQRecovery.h"
#include "ScsiDrive.h"
#include <array>
#include <map>
#include <span>
#include <string>
#include <vector>

namespace LeadArea {
enum class TocState { Matched, Unsupported, ReadFailure, Invalid };

struct TocResult {
	TocState state;
	std::string detail;
};

// MMC READ TOC format 2 contains the drive's decoded Q records. Addresses
// and track numbers are binary, not the BCD bytes of a raw subchannel read.
// Check these against the prescan without running TOC repair or changing it.
inline TocResult CheckFullToc(std::span<const BYTE> data, const DiscInfo& disc) {
	auto invalid = [](const std::string& detail) { return TocResult{TocState::Invalid, detail}; };
	if (data.size() < 4) return invalid("Short Full TOC header");
	const size_t length = (size_t(data[0]) << 8) + data[1] + 2;
	if (length > data.size() || length <= 4 || (length - 4) % 11)
		return invalid("Truncated or malformed Full TOC descriptors");
	if (disc.tracks.empty() || data[2] != 1 || data[3] != disc.sessionCount || data[3] > 99 || !data[3])
		return invalid("Session range differs from the scanned layout");

	struct Session {
		int first = 0, last = 0;
		DWORD end = 0;
		bool hasData = false;
	};
	std::vector<Session> sessions(data[3] + 1);
	std::map<int, const TrackInfo*> tracks;
	int previousSession = 0, previousTrack = 0;
	for (const auto& t : disc.tracks) {
		if (t.session < 1 || t.session > data[3] || t.session < previousSession ||
			t.trackNumber < 1 || t.trackNumber > 99 || (previousTrack && t.trackNumber != previousTrack + 1))
			return invalid("Invalid track or session sequence");
		auto& session = sessions[t.session];
		if (!session.first) session.first = t.trackNumber;
		session.last = t.trackNumber;
		session.hasData |= !t.isAudio;
		session.end = t.endLBA + 1;
		tracks.emplace(t.trackNumber, &t);
		previousSession = t.session;
		previousTrack = t.trackNumber;
	}

	// Preserve distinct session markers. Mode 5 (e.g. B0) does not describe
	// INDEX 01 and cannot supply missing track or A0/A1/A2 entries.
	std::map<std::pair<int,int>, std::array<BYTE,4>> records;
	for (size_t off = 4; off < length; off += 11) {
		const auto p = data.subspan(off, 11);
		if ((p[1] >> 4) != 1) continue;
		const int session = p[0], point = p[3];
		if (!session || session > data[3] || p[2] != 0 || p[7] != 0)
			return invalid("Invalid lead-in position descriptor");
		const std::array<BYTE,4> value{p[1], p[8], p[9], p[10]};
		const auto [it, inserted] = records.emplace(std::make_pair(session, point), value);
		if (!inserted && it->second != value) return invalid("Conflicting duplicate lead-in entries");

		const auto& expected = sessions[session];
		if (point == 0xa0 || point == 0xa1) {
			// A0 PSEC is the session disc type. Audio-only sessions always
			// use zero, even on an enhanced CD with a later data session.
			if (point == 0xa0 && p[9] != 0 &&
				(!expected.hasData || (p[9] != 0x10 && p[9] != 0x20)))
				return invalid("Invalid A0 disc type in session " + std::to_string(session));
			if (p[8] != (point == 0xa0 ? expected.first : expected.last) ||
				p[10] != 0 || (point == 0xa1 && p[9] != 0))
				return invalid("First or last track mismatch in session " + std::to_string(session));
			continue;
		}
		const int frames = (p[8] * 60 + p[9]) * 75 + p[10];
		if (p[8] > 99 || p[9] >= 60 || p[10] >= 75 || frames < 150)
			return invalid("Invalid MSF position in session " + std::to_string(session));
		const DWORD lba = static_cast<DWORD>(frames - 150);
		if (point == 0xa2) {
			if (lba != expected.end || (session == data[3] && lba != disc.leadOutLBA) ||
				(session == 1 && data[3] > 1 && disc.audioLeadOutLBA && lba != disc.audioLeadOutLBA))
				return invalid("Lead-out A2 mismatch in session " + std::to_string(session) +
					" at LBA " + std::to_string(lba));
		} else {
			const auto track = tracks.find(point);
			if (track == tracks.end() || track->second->session != session ||
				track->second->startLBA != lba || track->second->isAudio != ((p[1] & 4) == 0))
				return invalid("Track " + std::to_string(point) + " differs from the scanned layout");
			if (track->second->isAudio && track->second->hasPreemphasis != ((p[1] & 1) != 0))
				return invalid("Pre-emphasis mismatch on track " + std::to_string(point));
		}
	}
	for (int s = 1; s <= data[3]; ++s) {
		if (!sessions[s].first || !records.contains({s,0xa0}) ||
			!records.contains({s,0xa1}) || !records.contains({s,0xa2}))
			return invalid("Missing A0/A1/A2 or tracks in session " + std::to_string(s));
	}
	for (const auto& t : disc.tracks)
		if (!records.contains({t.session, t.trackNumber}))
			return invalid("Missing track " + std::to_string(t.trackNumber));
	return {TocState::Matched, std::to_string(disc.tracks.size()) +
		(disc.tracks.size() == 1 ? " track in " : " tracks in ") +
		std::to_string(disc.sessionCount) + (disc.sessionCount == 1 ? " session" : " sessions")};
}

inline TocResult ReadFullToc(ScsiDrive& drive, const DiscInfo& disc) {
	// Request all complete sessions. Use the declared length only inside
	// the actual transfer, never zero-filled bytes after a short response.
	std::vector<BYTE> buffer(16384);
	BYTE cdb[10] = {0x43, 0, 2, 0, 0, 0, 0, BYTE(buffer.size() >> 8), BYTE(buffer.size()), 0};
	BYTE key = 0, asc = 0, ascq = 0;
	DWORD got = 0;
	if (!drive.SendSCSIWithSense(cdb, 10, buffer.data(), static_cast<DWORD>(buffer.size()),
		&key, &asc, &ascq, true, 10, &got)) {
		if (key == 5 && (asc == 0x20 || asc == 0x24))
			return {TocState::Unsupported, "Drive rejected Full TOC (format 2)"};
		return {TocState::ReadFailure, "Full TOC read failed"};
	}
	if (got > buffer.size()) return {TocState::Invalid, "Impossible Full TOC transfer length"};
	return CheckFullToc(std::span<const BYTE>(buffer.data(), got), disc);
}

// A rejected Full TOC must not turn the end of the last audio track into a
// guessed lead-out. Confirm the disc's last session independently with AA.
inline TocResult CheckDiscEnd(ScsiDrive& drive, const DiscInfo& disc) {
	BYTE cdb[10] = {0x43, 0, 0, 0, 0, 0, 0xaa, 0, 12, 0};
	std::array<BYTE,12> toc{};
	BYTE key = 0, asc = 0, ascq = 0;
	DWORD got = 0;
	if (!drive.SendSCSIWithSense(cdb, 10, toc.data(), 12, &key, &asc, &ascq, true, 10, &got)) {
		if (key == 5 && (asc == 0x20 || asc == 0x24))
			return {TocState::Unsupported, "Drive rejected the lead-out descriptor"};
		return {TocState::ReadFailure, "Lead-out descriptor read failed"};
	}
	const auto end = CopyQRecovery::DecodeLeadOut(toc, disc.tracks.back().trackNumber);
	if (got != toc.size() || !end || toc[2] != disc.tracks.front().trackNumber ||
		*end != disc.leadOutLBA || *end != disc.tracks.back().endLBA + 1)
		return {TocState::Invalid, "Lead-out descriptor is incomplete or differs from the scanned layout"};
	return {TocState::Matched, "Lead-out confirmed by track AA"};
}
} // namespace LeadArea
