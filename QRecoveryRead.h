#pragma once
#include "BurnFidelity.h"
#include "ScsiDrive.h"
#include <algorithm>

namespace CopyQRecovery {
// The integrity scan and copy workflows must observe the same physical
// slot and raw CRC bytes, even when the packet does not carry a position.
inline std::optional<PregapCrc::Packet> ReadRaw(ScsiDrive& drive, const Target& t, unsigned pass) {
    // Change command boundaries across passes. Inspect the requested slot
    // even when the packet is catalog/ISRC rather than a position.
    if (t.audio && (pass == 1 || pass == 2)) {
        const DWORD radius = pass == 1 ? 1 : 3;
        const DWORD first = t.lba - std::min(radius, t.lba - t.first);
        const DWORD last = t.lba + std::min(radius, t.last - t.lba);
        ScsiDrive::PregapReadStats stats;
        stats.trace.requested = t.lba;
        drive.ReadPregapQBlock(first, last - first + 1, ScsiDrive::PregapRead::RawPW, stats);
        if (!stats.trace.present) return {};
        return stats.trace.bytes;
    }
    std::array<BYTE, AUDIO_SECTOR_SIZE> discard{};
    BurnFidelity::PW pw{};
    const bool ok = t.audio ? drive.ReadSector(t.lba, discard.data(), pw.data())
        : drive.ReadDataSectorWithSubchannel(t.lba, discard.data(), pw.data());
    if (!ok) return {};
    return BurnFidelity::Extract(pw);
}

inline std::optional<DWORD> ReadDiscEnd(ScsiDrive& drive, int lastTrack) {
    // Request only the lead-out descriptor, in absolute sector addresses.
    BYTE cdb[10] = {0x43, 0, 0, 0, 0, 0, 0xaa, 0, 12, 0};
    std::array<BYTE,12> toc{};
    DWORD transferred = 0;
    if (!drive.SendSCSIWithSense(cdb, 10, toc.data(), 12,
        nullptr, nullptr, nullptr, true, 10, &transferred) || transferred != toc.size()) return {};
    return DecodeLeadOut(toc, lastTrack);
}
}
