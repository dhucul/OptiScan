#define NOMINMAX
#include "CopyQRecovery.h"
#include "BurnFidelity.h"
#include "RecoveryCheckpoint.h"
#include <bit>
#include <algorithm>
#include <ostream>

namespace CopyQRecovery {
namespace {
using PregapCrc::Packet;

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

struct TrackEvidence {
    const TrackInfo& track;
    DWORD edge, index01;
    BurnFidelity::PregapCountdown countdown;
    std::optional<DWORD> programStart; // start derived from the first intact elapsed position
    BurnFidelity::SubindexEvidence subindexes;
    TrackEvidence* previous = nullptr;
    const TrackEvidence* next = nullptr;
    DWORD firstLba = 0;
    size_t firstSlot = 0;

    TrackEvidence(const DiscInfo& disc, const TrackInfo& t)
        : track(t), edge(t.qIndexes ? t.qIndexes->index00LBA : t.pregapLBA),
          index01(t.qIndexes ? t.qIndexes->index01LBA : (t.index01LBA ? t.index01LBA : t.startLBA)) {
        // A long-gap scan can report a TOC discrepancy without resolving
        // the Q transition. The default TOC address is then not an anchor.
        if (!t.qIndexes) {
            if (disc.tocRepaired && !disc.tocLBAsRecovered) countdown.conflicting = true;
            if (disc.subchannelWarnings) {
                const auto& mismatches = disc.subchannelWarnings->tocQMismatch;
                if (std::find(mismatches.begin(), mismatches.end(), t.trackNumber) != mismatches.end())
                    countdown.conflicting = true;
            }
        }
    }
    void Observe(DWORD at, const Packet& q);
};

struct Pending {
    Target target;
    size_t index;
    TrackEvidence* evidence;
    Packet original;
    unsigned identical = 0;
    bool conflict = false;
    std::vector<Packet> votes;
    size_t freshStart = 0;
    bool overflow = false;
    CheckpointQRepair previous = CheckpointQRepair::None;
    bool confirmed = false;
};

// Shared positional checks read either a captured image or a compact
// diagnostic buffer. Only the image path can touch PCM/P-W or checkpoints.
struct Capture {
    const DiscInfo& disc;
    std::vector<std::vector<BYTE>>* sectors;
    std::vector<ScanSector>* scan;
    size_t Size() const { return scan ? scan->size() : sectors->size(); }
    Packet ReadQ(size_t slot) const {
        if (scan) return (*scan)[slot].packet;
        BurnFidelity::PW pw;
        std::copy_n((*sectors)[slot].data() + AUDIO_SECTOR_SIZE, pw.size(), pw.begin());
        return BurnFidelity::Extract(pw);
    }
};

int Relative(const Packet& q) {
    return BcdToBin(q[3]) * 4500 + BcdToBin(q[4]) * 75 + BcdToBin(q[5]);
}

// Called for CRC-valid captures and address-checked rereads, including
// unconfirmed votes. Invalid originals and missing reads cannot set a clock.
void TrackEvidence::Observe(DWORD at, const Packet& q) {
    if (at > index01 || (q[0] & 15) != 1) return;
    // A displaced, gapless Q start can also leave a captured prefix.
    // Positions belonging to the preceding track remain legitimate there.
    if (edge >= index01 || at < edge) {
        if (at < index01 && q[1] == BinToBcd(BYTE(track.trackNumber)) && q[2])
            countdown.conflicting = true;
        return;
    }
    if (!AtAddress(q, at) || q[1] != BinToBcd(BYTE(track.trackNumber)) || (q[0] & 0x40)) {
        countdown.conflicting = true;
    } else if (at == index01) {
        if (q[2] != 1 || Relative(q) != 0) countdown.conflicting = true;
    } else if (q[2] != 0) {
        countdown.conflicting = true;
    } else {
        countdown.Observe(at, Relative(q));
    }
}

const Pending* PendingAt(const std::vector<Pending>& pending, size_t index) {
    const auto pos = std::lower_bound(pending.begin(), pending.end(), index,
        [](const Pending& p, size_t slot) { return p.index < slot; });
    return pos != pending.end() && pos->index == index ? &*pos : nullptr;
}

// Both ends of the independently scanned gap must still fit the capture.
// The previous program can straddle the TOC-based split between track files.
bool ConfirmEdge(const Capture& capture, const std::vector<bool>& intact,
    const std::vector<Pending>& pending, const Pending& item, bool first) {
    const auto& disc = capture.disc;
    const auto& evidence = *item.evidence;
    const auto& track = evidence.track;
    if (!track.qIndexes || evidence.edge < item.target.first) return false;
    if (disc.subchannelWarnings) {
        const auto& conflicts = disc.subchannelWarnings->conflictingPregaps;
        if (std::find(conflicts.begin(), conflicts.end(), track.trackNumber) != conflicts.end()) return false;
    }
    BurnFidelity::PregapEdgeClocks clocks{item.original, evidence.edge, evidence.index01, {}};
    DWORD floor = item.target.first;
    if (&track != disc.tracks.data() && (&track - 1)->session == track.session) {
        const auto& previous = *(&track - 1);
        if (!floor || previous.endLBA != floor - 1 || previous.trackNumber != track.trackNumber - 1 ||
            !previous.isAudio) return false;
        floor = disc.pregapMode == PregapMode::Skip ? previous.startLBA : previous.pregapLBA;
        if (floor > previous.endLBA) return false;
        const auto* prior = evidence.previous;
        if (!prior || &prior->track != &previous) return false;
        clocks.previousStart = previous.qIndexes ? previous.qIndexes->index01LBA :
            prior->programStart.value_or(prior->index01);
        if (!BurnFidelity::PlausibleStart(*clocks.previousStart, 0, previous.startLBA)) return false;
    } else if (evidence.edge != floor) {
        return false; // captured prefix without a previous track to verify it against
    }
    return clocks.Check(first, track.endLBA, [&](DWORD at) {
        if (at < floor) return true; // skipped material cannot supply evidence
        const auto slot = int64_t(item.index) + at - item.target.lba;
        if (slot < 0 || size_t(slot) >= intact.size()) return false;
        const auto index = size_t(slot);
        if (!intact[index]) {
            const auto* other = PendingAt(pending, index);
            if (!other || other->target.lba != at) return false;
            if (other->overflow) return false;
            for (const auto& vote : other->votes)
                if (!clocks.Observe(at, vote, false)) return false;
        }
        const auto packet = capture.ReadQ(index);
        if (!intact[index] && !BurnFidelity::Valid(packet)) return true;
        return clocks.Observe(at, packet, intact[index]);
    });
}

bool ProgramLayout(const DiscInfo& disc, const TrackEvidence& e, BurnFidelity::ProgramSpan& span) {
    const auto& t = e.track;
    if (!t.isAudio || t.trackNumber < 1 || t.trackNumber > 99 || e.edge > e.index01 ||
        e.edge < t.pregapLBA || e.index01 > t.endLBA || e.index01 < e.firstLba ||
        !BurnFidelity::PlausibleStart(e.index01, 0, t.startLBA) ||
        (e.programStart && *e.programStart != e.index01)) return false;
    if (disc.subchannelWarnings) {
        auto listed = [&](const auto& list) {
            return std::find(list.begin(), list.end(), t.trackNumber) != list.end();
        };
        if (listed(disc.subchannelWarnings->conflictingPregaps) ||
            (!t.qIndexes && listed(disc.subchannelWarnings->tocQMismatch))) return false;
    }
    // A shifted Q transition can put this track's final positions in the
    // next TOC extent. Only a contiguous, captured extent can extend it.
    DWORD end = t.endLBA + 1;
    if (e.next && e.next->track.session == t.session && e.next->firstLba == end &&
        e.next->track.qIndexes) end = e.next->edge;
    if (end <= e.index01) return false;
    span = {t.trackNumber, e.edge, e.index01, end, &e.countdown};
    return true;
}

bool ConfirmProgram(const Capture& capture, const std::vector<bool>& intact,
    const std::vector<Pending>& pending, const Pending& item, const Packet& corrected,
    const ReadLeadOut& leadOut, const Stop& stopped, ProgramEdge& result) {
    const auto& disc = capture.disc;
    const auto at = item.target.lba;
    auto* owner = item.evidence;
    if (at < owner->edge) owner = owner->previous;
    BurnFidelity::ProgramSpan span{}, other{};
    if (!owner || (disc.tocRepaired && !disc.tocLBAsRecovered) ||
        !ProgramLayout(disc, *owner, span)) return false;
    const auto visit = [&](DWORD pos, const BurnFidelity::ObservePosition& observe) {
        if (!(pos % 1024) && stopped()) return false;
        // Map by physical address. Never walk across a skipped pregap,
        // a selection boundary or a hole between sessions.
        const auto* region = owner;
        if (pos < region->firstLba) region = owner->previous;
        else if (pos > region->track.endLBA) region = owner->next;
        if (!region || region->track.session != owner->track.session ||
            pos < region->firstLba || pos > region->track.endLBA) return false;
        const auto slot = region->firstSlot + (pos - region->firstLba);
        if (slot >= intact.size()) return false;
        if (!intact[slot]) {
            const auto* p = PendingAt(pending, slot);
            if (!p || p->target.lba != pos) return false;
            if (p->overflow) return false;
            for (const auto& vote : p->votes)
                if (!observe(vote, false)) return false;
        }
        const auto q = capture.ReadQ(slot);
        if (!intact[slot] && !BurnFidelity::Valid(q)) return true;
        return AtAddress(q, pos) && observe(q, intact[slot]);
    };
    if (corrected[2] > 1) {
        // The program scan starts at INDEX 01. Earlier positions in its
        // captured pregap can already disprove that transition.
        if (owner->countdown.conflicting) return false;
        if (at > owner->track.endLBA && (!owner->next || !ProgramLayout(disc, *owner->next, other)))
            return false;
        return owner->subindexes.Agrees(corrected, at, span, visit);
    }

    const bool leading = at == span.start;
    if (!leading && at != span.end - 1) return false;
    const auto* adjacent = leading ? owner->previous : owner->next;
    const bool outside = leading ? span.edge != 0 :
        (&owner->track != &disc.tracks.back());
    if (outside) {
        if (!adjacent || adjacent->track.session != owner->track.session ||
            !ProgramLayout(disc, *adjacent, other) ||
            (leading ? other.end != span.edge : other.edge != at + 1)) return false;
    }
    if (!BurnFidelity::ProgramEdgeAgrees(corrected, at, span, outside ? &other : nullptr, visit))
        return false;
    result = {at, span.start, span.number};
    if (!leading && !outside) {
        if (!leadOut || disc.leadOutLBA != span.end || leadOut() != span.end) return false;
        result.leadOut = span.end;
    }
    return true;
}

bool ReconstructCRC(const Capture& capture, const std::vector<bool>& intact,
    const std::vector<Pending>& pending, const Pending& item, Packet& corrected,
    const ReadLeadOut& leadOut, const Stop& stopped, ProgramEdge& program) {
    const auto& disc = capture.disc;
    const auto& evidence = *item.evidence;
    const auto& track = evidence.track;
    const DWORD at = item.target.lba;
    const auto& q = item.original;
    // Require the same complete invalid packet on at least three rereads.
    // Never interpolate across a track or index transition.
    // A checkpoint CRC repair already passed the reread threshold. Its
    // original packet must still pass every position and neighborhood check.
    if ((item.previous == CheckpointQRepair::None && (item.conflict || item.identical < 3)) ||
        !track.isAudio || track.trackNumber < 1 || track.trackNumber > 99 ||
        (q[0] & 0x4f) != 1 || at < item.target.first || at > track.endLBA) return false;
    // AtAddress checks the reserved zero, canonical BCD and absolute time.
    // The comparisons below account for the remaining payload bytes (control,
    // ADR, track, index and relative time). Only the CRC may change.
    corrected = q;
    SubchannelFillCRC(corrected.data());
    if (!AtAddress(corrected, at)) return false;

    if (q[2] > 1 || (q[2] == 1 && (at == evidence.index01 || at == track.endLBA || at < evidence.edge)))
        return ConfirmProgram(capture, intact, pending, item, corrected, leadOut, stopped, program);
    if (q[1] != BinToBcd(BYTE(track.trackNumber)) || at == track.endLBA) return false;
    const int clock = Relative(q);
    // Choose the physical interval before trusting the failing index byte.
    // A confirmed Q gap can be entirely before or after the TOC start.
    const auto index01 = evidence.index01;
    if (track.qIndexes && (evidence.edge < track.pregapLBA || evidence.edge > index01 ||
        index01 > track.endLBA || !BurnFidelity::PlausibleStart(index01, 0, track.startLBA))) return false;
    const bool pregap = at < index01;
    const DWORD first = std::max(item.target.first, pregap ? evidence.edge : index01);
    const DWORD last = pregap ? index01 - 1 : track.endLBA;
    if (q[2] != (pregap ? 0 : 1) || at < first || at > last) return false;
    if ((at == first || at == last) &&
        (!pregap || last - first < 2 || !ConfirmEdge(capture, intact, pending, item, at == first))) return false;
    if (pregap) {
        if (index01 > track.endLBA || !BurnFidelity::PlausibleStart(index01, 0, track.startLBA) ||
            !evidence.countdown.Fits(at, clock, index01)) return false;
    } else {
        if (!BurnFidelity::PlausibleStart(at, clock, track.startLBA) ||
            (track.qIndexes && DWORD(clock) != at - index01)) return false;
        if (&track != disc.tracks.data()) {
            const auto& previous = *(&track - 1);
            if (previous.session == track.session && at - DWORD(clock) <= previous.startLBA) return false;
        }
    }
    for (int direction : {-1, 1}) {
        int votes = 0;
        for (int step = 1; step <= BurnFidelity::QWindowRadius; ++step) {
            const int delta = direction * step;
            const auto address = int64_t(at) + delta;
            if (address < first || address > last) break;
            const size_t index = size_t(int64_t(item.index) + delta);
            // Even an unconfirmed address-valid read can contradict this
            // timeline. It can never supply a supporting vote.
            if (!intact[index]) {
                if (const auto* other = PendingAt(pending, index)) {
                    if (other->overflow) return false;
                    for (const auto& vote : other->votes)
                        if (!BurnFidelity::PositionAgrees(q, vote, delta)) return false;
                }
            }
            const auto neighbor = capture.ReadQ(index);
            // An unresolved packet gives no evidence. A recovered position can
            // contradict the proposed clock but cannot supply a supporting vote.
            if (!intact[index] && !BurnFidelity::Valid(neighbor)) continue;
            if (!AtAddress(neighbor, DWORD(address))) return false;
            if ((neighbor[0] & 15) != 1) continue; // valid MCN/ISRC carries no track clock
            if (!BurnFidelity::PositionAgrees(q, neighbor, delta)) return false;
            if (intact[index]) ++votes;
        }
        if (votes < BurnFidelity::RequiredPositionVotes(at, first, last, direction)) return false;
    }

    return true;
}

// Checkpoints already store both packets. Derive the classification the same
// way after a resume, without changing the on-disk repair method.
bool MultiBitCRC(const Packet& original, const Packet& corrected) {
    const unsigned delta = ((original[10] ^ corrected[10]) << 8) | (original[11] ^ corrected[11]);
    return std::popcount(delta) > 1;
}

// Save distinct position evidence as it arrives, even before a second
// matching read or cancellation. An old observation can veto, never vote.
bool RememberPosition(RecoveryCheckpoint& checkpoint, const DiscInfo& disc,
    Pending& item, const Packet& q) {
    if (!checkpoint.HasSector(item.index)) return true;
    if (const auto* prior = checkpoint.QEvidenceAt(item.index)) {
        if (prior->qOverflow || std::find(prior->qVotes.begin(), prior->qVotes.end(), q) != prior->qVotes.end())
            return true;
    }
    RecoveryCheckpointEntry entry;
    std::vector<BYTE> stored;
    if (!checkpoint.ReadSector(item.index, stored, entry) || stored != disc.rawSectors[item.index] ||
        entry.lba != item.target.lba || entry.track != item.evidence->track.trackNumber ||
        entry.isAudio != item.target.audio) return false;
    if (entry.qVotes.size() < entry.MaxQVotes) entry.qVotes.push_back(q);
    else {
        entry.qOverflow = item.overflow = true;
        if (item.target.lba < item.evidence->index01) item.evidence->countdown.conflicting = true;
    }
    return checkpoint.WriteSector(item.index, stored, entry) && checkpoint.Flush();
}

bool SavePacket(const Capture& capture, const Pending& item, const Packet& packet,
    CheckpointQRepair method, RecoveryCheckpoint* checkpoint, Report& report) {
    if (capture.scan) {
        (*capture.scan)[item.index].packet = packet;
    } else {
        auto& sector = (*capture.sectors)[item.index];
        auto* sub = sector.data() + AUDIO_SECTOR_SIZE;
        BurnFidelity::PW pw;
        std::copy_n(sub, pw.size(), pw.begin());
        BurnFidelity::Overlay(pw, packet);
        if (checkpoint) {
            RecoveryCheckpointEntry entry;
            std::vector<BYTE> stored;
            if (!checkpoint->ReadSector(item.index, stored, entry) ||
                entry.lba != item.target.lba || entry.isAudio != item.target.audio ||
                stored != sector) return false;
            if (entry.track != item.evidence->track.trackNumber) return false;
            entry.originalQ = method == CheckpointQRepair::None ? Packet{} : item.original;
            entry.qRepair = method;
            // The confirmed packet is already represented by the saved sector.
            if (method == CheckpointQRepair::Reread && !entry.qOverflow)
                std::erase(entry.qVotes, packet);
            std::copy(pw.begin(), pw.end(), stored.begin() + AUDIO_SECTOR_SIZE);
            if (!checkpoint->WriteSector(item.index, stored, entry) || !checkpoint->Flush()) return false;
        }
        std::copy(pw.begin(), pw.end(), sub);
    }
    if (method == CheckpointQRepair::None) return true; // Original restored.
    report.recovered.push_back(item.target.lba);
    if (method == CheckpointQRepair::CrcOnly) {
        report.crcOnly.push_back(item.target.lba);
        if (MultiBitCRC(item.original, packet)) report.multiBit.push_back(item.target.lba);
        if (packet[2] == 0) report.pregap.push_back(item.target.lba);
    }
    return true;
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

std::optional<DWORD> DecodeLeadOut(const std::array<BYTE,12>& toc, int lastTrack) {
    if (toc[0] || toc[1] != 10 || !toc[2] || toc[2] > toc[3] || toc[3] != lastTrack ||
        lastTrack > 99 || (toc[5] >> 4) != 1 || toc[6] != 0xaa) return {};
    const DWORD lba = (DWORD(toc[8]) << 24) | (DWORD(toc[9]) << 16) | (DWORD(toc[10]) << 8) | toc[11];
    if (!lba || lba > 449850) return {};
    return lba;
}

static Status CheckCapture(const Capture& capture, Report& report, const Read& reread, const Stop& stopped,
    RecoveryCheckpoint* checkpoint, const ReadLeadOut& leadOut, const AcceptPair& accept = {},
    bool includeData = false) {
    const auto& disc = capture.disc;
    report = {};
    if (!disc.includeSubchannel) return Status::Complete;
    std::vector<Pending> pending;
    // One accumulator per selected track. Pending entries keep pointers into
    // this reserved buffer through all rereads and checkpoint revalidation.
    std::vector<TrackEvidence> evidence;
    evidence.reserve(disc.tracks.size());
    std::vector<bool> intact(capture.Size());
    for (const auto& t : disc.tracks) {
        if (capture.scan && !includeData && !t.isAudio) continue;
        if (disc.selectedSession > 0 && t.session != disc.selectedSession) continue;
        const DWORD first = disc.pregapMode == PregapMode::Skip ? t.startLBA : t.pregapLBA;
        if (t.endLBA < first) continue;
        auto* previous = evidence.empty() ? nullptr : &evidence.back();
        auto& positions = evidence.emplace_back(disc, t);
        positions.previous = previous;
        if (previous) previous->next = &positions;
        positions.firstLba = first;
        positions.firstSlot = report.checked;
        for (DWORD lba = first;; ++lba) {
            if (stopped()) return Status::Cancelled;
            if (report.checked >= capture.Size()) return Status::InvalidLayout;
            if (!capture.scan && disc.rawSectors[report.checked].size() < RAW_SECTOR_SIZE)
                return Status::InvalidLayout;
            const auto* sample = capture.scan ? &(*capture.scan)[report.checked] : nullptr;
            if (sample && sample->omitted) {
                // Keep physical offsets intact across holes in a quick scan.
                ++report.checked;
                if (lba == t.endLBA) break;
                continue;
            }
            const auto packet = capture.ReadQ(report.checked);
            const auto* prior = checkpoint ? checkpoint->QRepairAt(report.checked) : nullptr;
            const auto* saved = checkpoint ? checkpoint->QEvidenceAt(report.checked) : nullptr;
            if (prior || saved) {
                // Address and CRC alone cannot identify the packet from the
                // checkpoint. Check the persisted payload before using its history.
                std::vector<BYTE> stored;
                RecoveryCheckpointEntry entry;
                if (!checkpoint->ReadSector(report.checked, stored, entry) || stored != disc.rawSectors[report.checked] ||
                    entry.lba != lba || entry.track != t.trackNumber || entry.isAudio != t.isAudio)
                    return Status::CheckpointError;
            }
            if (prior) {
                if (!AtAddress(packet, lba)) return Status::CheckpointError;
                report.originals.push_back({lba, prior->originalQ});
                if (prior->qRepair == CheckpointQRepair::CrcOnly &&
                    (BurnFidelity::Valid(prior->originalQ) ||
                     !std::equal(packet.begin(), packet.begin() + 10, prior->originalQ.begin())))
                    return Status::CheckpointError;
                pending.push_back({{lba, first, t.endLBA, t.isAudio}, report.checked, &positions, prior->originalQ});
                pending.back().previous = prior->qRepair;
            } else if (!BurnFidelity::Valid(packet) || (sample && sample->retry)) {
                report.originals.push_back({lba, packet});
                pending.push_back({{lba, first, t.endLBA, t.isAudio}, report.checked, &positions, packet});
                if (sample && sample->retry) {
                    // No majority or unusable position. Only a fresh matching
                    // pair may replace it. Retain contradictory positions.
                    auto& item = pending.back();
                    item.conflict = true;
                    auto retain = [&](const Packet& q) {
                        if (!AtAddress(q, lba)) return;
                        item.votes.push_back(q);
                        positions.Observe(lba, q);
                    };
                    retain(packet);
                    if (sample->boundaryRead) retain(*sample->boundaryRead);
                    item.freshStart = item.votes.size();
                }
            } else if (saved) {
                // A later P-W rescue can fill a previously missing sector.
                // Keep its earlier contradictory reads in the timeline.
                pending.push_back({{lba, first, t.endLBA, t.isAudio}, report.checked, &positions, packet});
                pending.back().confirmed = true;
                positions.Observe(lba, packet);
            } else {
                intact[report.checked] = true;
                if (!positions.programStart && (packet[0] & 0x4f) == 1 && packet[2] == 1 &&
                    packet[1] == BinToBcd(BYTE(t.trackNumber)) && AtAddress(packet, lba) &&
                    BurnFidelity::PlausibleStart(lba, Relative(packet), t.startLBA))
                    positions.programStart = lba - DWORD(Relative(packet));
            }
            if (saved) {
                auto& item = pending.back();
                item.votes = saved->qVotes;
                item.freshStart = item.votes.size();
                item.conflict = true;
                item.overflow = saved->qOverflow;
                if (item.overflow && lba < positions.index01)
                    positions.countdown.conflicting = true;
                for (const auto& vote : item.votes) {
                    if ((vote[0] & 15) != 1 || !AtAddress(vote, lba)) return Status::CheckpointError;
                    positions.Observe(lba, vote);
                }
            }
            if (intact[report.checked] || prior) positions.Observe(lba, packet);
            ++report.checked;
            if (lba == t.endLBA) break;
        }
    }
    if (report.checked != capture.Size()) return Status::InvalidLayout;

    // Sweep in disc order for each reread strategy. The original bad packet never votes.
    for (unsigned pass = 0; pass < PassCount && !pending.empty(); ++pass) {
        // Keep the ordered evidence for all four passes, including votes
        // that disagreed with an eventual pair of matching rereads.
        for (auto& item : pending) {
            if (item.confirmed || item.previous != CheckpointQRepair::None) continue;
            if (stopped()) return Status::Cancelled;
            const auto q = reread(item.target, pass);
            ++report.reads;
            if (stopped()) return Status::Cancelled;
            if (q) {
                if (*q == item.original) ++item.identical;
                else item.conflict = true;
            }
            if (q && AtAddress(*q, item.target.lba)) {
                item.evidence->Observe(item.target.lba, *q);
                const auto end = item.votes.end();
                if (std::find(item.votes.begin() + item.freshStart, end, *q) != end &&
                    (!accept || accept(item.index, *q))) {
                    if (!SavePacket(capture, item, *q, CheckpointQRepair::Reread, checkpoint, report))
                        return Status::CheckpointError;
                    item.confirmed = true;
                    continue;
                }
                if (checkpoint && ((*q)[0] & 15) == 1 && !RememberPosition(*checkpoint, disc, item, *q))
                    return Status::CheckpointError;
                item.votes.push_back(*q);
            }
        }
    }
    for (const auto& item : pending) {
        if (stopped()) return Status::Cancelled;
        if (item.confirmed) continue;
        const auto lba = item.target.lba;
        Packet corrected{};
        ProgramEdge program{};
        if (item.previous == CheckpointQRepair::Reread) {
            report.resumed.push_back(lba);
        } else if (ReconstructCRC(capture, intact, pending, item, corrected, leadOut, stopped, program)) {
            if (stopped()) return Status::Cancelled;
            if (item.previous == CheckpointQRepair::CrcOnly) {
                report.resumed.push_back(lba);
                report.resumedCrcOnly.push_back(lba);
                if (MultiBitCRC(item.original, corrected)) report.resumedMultiBit.push_back(lba);
                if (corrected[2] == 0) report.resumedPregap.push_back(lba);
            } else {
                if (!SavePacket(capture, item, corrected, CheckpointQRepair::CrcOnly, checkpoint, report))
                    return Status::CheckpointError;
            }
            if (corrected[2] > 1) report.subindexes.push_back(lba);
            if (program.track) report.programEdges.push_back(program);
        } else {
            if (stopped()) return Status::Cancelled;
            if (item.previous == CheckpointQRepair::CrcOnly &&
                !SavePacket(capture, item, item.original, CheckpointQRepair::None, checkpoint, report))
                return Status::CheckpointError;
            // Do not let a one-bit writer correction undo a contrary read
            // or a failed subindex validation, including a revoked inference.
            const bool subindex = (item.original[0] & 15) == 1 && item.original[2] > 1;
            if (item.conflict || (subindex && (item.identical >= 3 || item.previous == CheckpointQRepair::CrcOnly)))
                report.vetoed.push_back(lba);
            report.unresolved.push_back(lba);
        }
    }
    return Status::Complete;
}

Status Check(DiscInfo& disc, Report& report, const Read& reread, const Stop& stopped,
    RecoveryCheckpoint* checkpoint, const ReadLeadOut& leadOut) {
    return CheckCapture({disc, &disc.rawSectors, nullptr}, report, reread, stopped, checkpoint, leadOut);
}

Status CheckScan(const DiscInfo& layout, std::vector<ScanSector>& samples, Report& report,
    const Read& reread, const Stop& stopped, const ReadLeadOut& leadOut, const AcceptPair& accept,
    bool includeData) {
    return CheckCapture({layout, nullptr, &samples}, report, reread, stopped, nullptr, leadOut, accept, includeData);
}

void Report::PrintCaptureQuality(std::ostream& out,const char* prefix) const {
    if (!audioChecked) return;
    out<<prefix<<"Captured audio Q | Validated coverage "<<validatedAudio<<" / "<<audioChecked
       <<" (inferred CRCs excluded) | Tracks lacking timing "<<missingClocks
       <<'\n'<<prefix<<"Initial timing/layout errors "<<timingErrors<<" | Displaced "<<displaced
       <<" | Displaced recovered by rereads "<<recoveredDisplaced<<'\n';
}

void Report::PrintSummary(std::ostream& out) const {
    if (!checked) {
        out << "[SKIP] Q-channel integrity | CRC check skipped. No subchannels captured.\n";
        return;
    }
    PrintCaptureQuality(out);
    out << (unresolved.empty() && !missingClocks ? "[OK] " : "[WARN] ")
        << (audioChecked ? "Q-channel integrity | CRC and timing | " : "Q-channel integrity | CRC | ")
        << checked << " checked | " << recovered.size() + unresolved.size() << " errors found | "
        << recovered.size() << " recovered | " << unresolved.size() << " unresolved | "
        << reads << " rereads\n";
    // The manifest indexes repairs by both location and bit count. Display
    // mutually exclusive totals, keeping all INDEX 00 repairs in one group.
    const auto programMulti = [](const auto& multi, const auto& gaps) -> size_t {
        // The CRC repair lists are populated in physical disc order.
        return multi.size() - std::count_if(gaps.begin(), gaps.end(), [&](DWORD lba) {
            return std::binary_search(multi.begin(), multi.end(), lba);
        });
    };
    if (!recovered.empty()) {
        const auto multi = programMulti(multiBit, pregap);
        out << "  Recovered by reread: " << recovered.size() - crcOnly.size()
            << " | Single-bit CRC repairs: " << crcOnly.size() - pregap.size() - multi
            << " | Multi-bit CRC reconstructions (inferred): " << multi
            << " | Pregap CRC reconstructions (inferred): " << pregap.size() << '\n';
    }
    if (!resumed.empty()) {
        const auto multi = programMulti(resumedMultiBit, resumedPregap);
        out << "  Earlier checkpoint repairs: " << resumed.size()
            << " (single-bit CRC: " << resumedCrcOnly.size() - resumedPregap.size() - multi
            << ", multi-bit CRC inferred: " << multi
            << ", pregap CRC inferred: " << resumedPregap.size() << ")\n";
    }
    if (!programEdges.empty())
        out << "  Inferred audio track endpoints (included in CRC totals): " << programEdges.size() << '\n';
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
    if (!originalPW.empty()) out<<"# Original P-W saved in .original.sub in captured sector order.\n";
    PrintCaptureQuality(out,"# ");
    out << (audioChecked ? "# Q CRC and timing: " : "# Q CRC: ") << checked << " checked, " << recovered.size() + unresolved.size()
        << " invalid, " << reads << " rereads, " << recovered.size()
        << " recovered, " << unresolved.size() << " unresolved\n";
    for (const auto& speed : passSpeeds) out << "# Q CRC recovery " << speed << '\n';
    const auto label=timingErrors ? "# Q" : "# Q CRC";
    for (const auto lba : recovered) out << label << " recovered LBA " << lba << '\n';
    for (const auto lba : crcOnly) out << "# Q CRC-only repair LBA " << lba << '\n';
    for (const auto lba : multiBit) out << "# Q multi-bit CRC reconstructed (inferred) LBA " << lba << '\n';
    for (const auto lba : pregap) out << "# Q pregap CRC reconstructed (inferred) LBA " << lba << '\n';
    for (const auto lba : resumed) out << "# Q CRC previously recovered LBA " << lba << '\n';
    for (const auto lba : resumedCrcOnly) out << "# Q CRC-only previous repair LBA " << lba << '\n';
    for (const auto lba : resumedMultiBit) out << "# Q previous multi-bit CRC reconstruction (inferred) LBA " << lba << '\n';
    for (const auto lba : resumedPregap) out << "# Q previous pregap CRC reconstruction (inferred) LBA " << lba << '\n';
    for (const auto& edge : programEdges)
        out << "# Q audio track " << edge.track << (edge.lba == edge.start ? " first" : " last")
            << " sector CRC reconstructed (inferred) LBA " << edge.lba << '\n';
    for (const auto lba : unresolved) out << label << " unresolved LBA " << lba << '\n';
}
}
