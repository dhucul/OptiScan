#define NOMINMAX
#include "CopyQRecovery.h"
#include "BurnFidelity.h"
#include "RecoveryCheckpoint.h"
#include <algorithm>
#include <ostream>

namespace CopyQRecovery {
namespace {
using PregapCrc::Packet;
constexpr std::array speeds{8, 4, 2, 1};

struct Pending {
    Target target;
    size_t index;
    std::array<Packet, speeds.size() - 1> votes{};
    unsigned count = 0;
};

// CRC alone cannot rule out a displaced packet. Position packets carry the
// full address. Catalog and ISRC packets carry only the frame within a second.
bool AtAddress(const Packet& q, DWORD lba) {
    if (!BurnFidelity::Valid(q)) return false;
    if ((q[0] & 15) != 1)
        return q[9] == BinToBcd(BYTE(lba % 75)) && PregapCrc::DecodeQMetadata(q).has_value();
    if (!q[1] || q[6] || q[4] >= 0x60 || q[5] >= 0x75 || q[8] >= 0x60 || q[9] >= 0x75)
        return false;
    for (int i : {1, 2, 3, 4, 5, 7, 8, 9})
        if (q[i] > 0x99 || (q[i] & 15) > 9) return false;
    const int frame = BcdToBin(q[7]) * 4500 + BcdToBin(q[8]) * 75 + BcdToBin(q[9]);
    return frame >= 150 && DWORD(frame - 150) == lba;
}
}

void MergeSubchannel(DWORD lba, BYTE* saved, const BYTE* fresh) {
    BurnFidelity::PW oldPW, newPW;
    std::copy_n(saved, oldPW.size(), oldPW.begin());
    std::copy_n(fresh, newPW.size(), newPW.begin());
    const auto previous = BurnFidelity::Extract(oldPW);
    if (AtAddress(previous, lba)) BurnFidelity::Overlay(newPW, previous);
    std::copy(newPW.begin(), newPW.end(), saved);
}

int RetrySpeed(WORD initialKBps, unsigned pass, int maxSpeed) {
    int ceiling = std::max(1, int(initialKBps / CD_SPEED_1X));
    if (maxSpeed > 0) ceiling = std::min(ceiling, maxSpeed);
    return std::min(ceiling, speeds.at(pass));
}

Status Check(DiscInfo& disc, Report& report, const Read& reread, const Stop& stopped,
    RecoveryCheckpoint* checkpoint) {
    report = {};
    if (!disc.includeSubchannel) return Status::Complete;
    std::vector<Pending> pending;
    for (const auto& t : disc.tracks) {
        if (disc.selectedSession > 0 && t.session != disc.selectedSession) continue;
        const DWORD first = disc.pregapMode == PregapMode::Skip ? t.startLBA : t.pregapLBA;
        if (t.endLBA < first) continue;
        for (DWORD lba = first;; ++lba) {
            if (stopped()) return Status::Cancelled;
            if (report.checked >= disc.rawSectors.size()) return Status::InvalidLayout;
            const auto& sector = disc.rawSectors[report.checked];
            if (sector.size() < RAW_SECTOR_SIZE) return Status::InvalidLayout;
            BurnFidelity::PW pw;
            std::copy_n(sector.data() + AUDIO_SECTOR_SIZE, pw.size(), pw.begin());
            // Raw P-W uses a complemented CRC. In particular, zero-filled
            // failed transfers must not be accepted as checksum-valid.
            if (!BurnFidelity::Valid(BurnFidelity::Extract(pw)))
                pending.push_back({{lba, first, t.endLBA, t.isAudio}, report.checked});
            ++report.checked;
            if (lba == t.endLBA) break;
        }
    }
    if (report.checked != disc.rawSectors.size()) return Status::InvalidLayout;

    // Sweep in disc order at each speed. The original bad packet never votes.
    for (unsigned pass = 0; pass < speeds.size() && !pending.empty(); ++pass) {
        size_t remaining = 0;
        for (auto& item : pending) {
            if (stopped()) return Status::Cancelled;
            const auto q = reread(item.target, pass);
            ++report.reads;
            if (stopped()) return Status::Cancelled;
            if (q && AtAddress(*q, item.target.lba)) {
                const auto end = item.votes.begin() + item.count;
                if (std::find(item.votes.begin(), end, *q) != end) {
                    auto* sub = disc.rawSectors[item.index].data() + AUDIO_SECTOR_SIZE;
                    BurnFidelity::PW pw;
                    std::copy_n(sub, pw.size(), pw.begin());
                    BurnFidelity::Overlay(pw, *q);
                    if (checkpoint) {
                        // The checkpoint uses pre-offset audio. Preserve its sector status,
                        // confidence and P/R-W availability, even on a partial rescue.
                        RecoveryCheckpointEntry entry;
                        std::vector<BYTE> stored;
                        if (!checkpoint->ReadSector(item.index, stored, entry) ||
                            entry.lba != item.target.lba || entry.isAudio != item.target.audio ||
                            stored != disc.rawSectors[item.index]) return Status::CheckpointError;
                        std::copy(pw.begin(), pw.end(), stored.begin() + AUDIO_SECTOR_SIZE);
                        if (!checkpoint->WriteSector(item.index, stored, entry) || !checkpoint->Flush())
                            return Status::CheckpointError;
                    }
                    std::copy(pw.begin(), pw.end(), sub);
                    report.recovered.push_back(item.target.lba);
                    continue;
                }
                if (item.count < item.votes.size()) item.votes[item.count++] = *q;
            }
            pending[remaining++] = item;
        }
        pending.resize(remaining);
    }
    for (const auto& item : pending) report.unresolved.push_back(item.target.lba);
    return Status::Complete;
}

void Report::PrintSummary(std::ostream& out) const {
    if (!checked) {
        out << "[SKIP] Q-channel integrity | CRC check skipped. No subchannels captured.\n";
        return;
    }
    out << (unresolved.empty() ? "[OK] " : "[WARN] ") << "Q-channel integrity | CRC | "
        << checked << " checked | " << recovered.size() + unresolved.size() << " errors found | "
        << recovered.size() << " recovered | " << unresolved.size() << " unresolved | "
        << reads << " rereads\n";
    if (unresolved.empty()) return;

    constexpr size_t limit = 12;
    out << "Unresolved LBAs: ";
    for (size_t i = 0; i < std::min(limit, unresolved.size()); ++i)
        out << (i ? ", " : "") << unresolved[i];
    if (unresolved.size() > limit)
        out << " and " << unresolved.size() - limit << " more (full list in the preservation manifest)";
    out << '\n';
}

void Report::Write(std::ostream& out) const {
    if (!checked) return;
    out << "# Q CRC: " << checked << " checked, " << recovered.size() + unresolved.size()
        << " invalid, " << reads << " rereads, " << recovered.size()
        << " recovered, " << unresolved.size() << " unresolved\n";
    for (const auto lba : recovered) out << "# Q CRC recovered LBA " << lba << '\n';
    for (const auto lba : unresolved) out << "# Q CRC unresolved LBA " << lba << '\n';
}
}
