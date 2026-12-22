#pragma once
#include "CDStructures.h"
#include "Constants.h"
#include "PregapCrc.h"

// Build one interleaved playback sector from the final BIN positions. The
// caller can append it to a capture or stream it to a separate SUB file.
inline void BuildPlaybackSubchannel(BYTE* raw, const TrackInfo& track, DWORD at,
    const std::string& catalog) {
    const bool pause = at < track.startLBA;
    const DWORD relative = pause ? track.startLBA - at : at - track.startLBA;
    const DWORD absolute = at + 150;
    PregapCrc::Packet q{};
    // Keep position packets across the whole countdown and both boundaries.
    if (!pause && relative >= 20 && track.endLBA - at >= 20) {
        if (at % 100 == 99 && catalog.size() == 13 && catalog.find_first_not_of("0123456789") == catalog.npos)
            EncodeMCN(q.data(), catalog.c_str(), BYTE(at % 75));
        else if (at % 100 == 49 && track.isrc.size() == 12) {
            EncodeISRC(q.data(), track.isrc.c_str(), BYTE(at % 75));
            if (PregapCrc::DecodeQMetadata(q) != track.isrc) q = {};
        }
    }
    if (!q[0]) {
        BuildPositionQ(q.data(), track.hasPreemphasis ? 1 : 0, BYTE(track.trackNumber), pause ? 0 : 1,
            BYTE(relative / 4500), BYTE(relative / 75 % 60), BYTE(relative % 75),
            BYTE(absolute / 4500), BYTE(absolute / 75 % 60), BYTE(absolute % 75));
    } else if (track.hasPreemphasis) {
        q[0] |= 0x10;
        SubchannelFillCRC(q.data());
    }
    BYTE packed[SUBCHANNEL_SIZE];
    BuildPackedSubchannel(packed, q.data(), pause);
    InterleaveSubchannel(packed, raw);
}
