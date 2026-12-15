#define NOMINMAX
#include "BurnFidelity.h"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>
#include <set>

namespace BurnFidelity {
Q Extract(const PW& raw) {
    Q q{};
    for (int bit = 0; bit < 96; ++bit)
        if (raw[bit] & 0x40) q[bit / 8] |= BYTE(0x80 >> (bit % 8));
    return q;
}

void Overlay(PW& raw, const Q& q) {
    for (int bit = 0; bit < 96; ++bit)
        raw[bit] = BYTE((raw[bit] & 0xbf) | ((q[bit / 8] & (0x80 >> (bit % 8))) ? 0x40 : 0));
}

bool Valid(const Q& q) {
    return (SubchannelCRC16(q.data(), 10) ^ 0xffff) == ((q[10] << 8) | q[11]);
}

static int Frames(const BYTE* p) {
    for (int i = 0; i < 3; ++i)
        if (p[i] >= 0xa0 || (p[i] & 15) > 9) return -1;
    if (p[1] >= 0x60 || p[2] >= 0x75) return -1;
    return BcdToBin(p[0]) * 4500 + BcdToBin(p[1]) * 75 + BcdToBin(p[2]);
}

static void Time(BYTE* p, DWORD frames) {
    p[0] = BinToBcd(BYTE(frames / 4500));
    p[1] = BinToBcd(BYTE(frames / 75 % 60));
    p[2] = BinToBcd(BYTE(frames % 75));
}

// Require a unique single-bit solution across the entire packet, CRC included.
// Independent intact packets must agree; a corrected record never vouches for another.
static std::optional<Q> Correct(const std::vector<PW>& sub, DWORD at) {
    auto q = Extract(sub[at]);
    std::optional<Q> candidate;
    for (int i = 0; i < 96; ++i) {
        BYTE mask = BYTE(0x80 >> (i % 8));
        q[i / 8] ^= mask;
        if (Valid(q)) {
            if (candidate) return {};
            candidate = q;
        }
        q[i / 8] ^= mask;
    }
    if (!candidate) return {};
    q = *candidate;
    const int adr = q[0] & 15;
    if (adr != 1 && adr != 2 && adr != 3) return {};
    if (adr != 1 && q[9] != BinToBcd(BYTE(at % 75))) return {};
    const int radius = adr == 1 ? 6 : 300;
    int votes = 0;
    for (int delta = -radius; delta <= radius; ++delta) {
        const int pos = int(at) + delta;
        if (!delta || pos < 0 || size_t(pos) >= sub.size()) continue;
        const auto other = Extract(sub[pos]);
        if (!Valid(other)) continue;
        if (adr == 1) {
            if (memcmp(q.data(), other.data(), 3) ||
                Frames(other.data() + 7) != pos + 150 ||
                Frames(other.data() + 3) != Frames(q.data() + 3) + (q[2] ? delta : -delta))
                continue;
        } else if (memcmp(q.data(), other.data(), 9) || other[9] != BinToBcd(BYTE(pos % 75))) continue;
        if (++votes == 2) return candidate;
    }
    return {};
}

bool Image::Load(const std::wstring& file, const std::function<bool()>& stopped) {
    approved = loadedAsSaved = ready = partial = playbackPlanned = false;
    reason = "missing or mis-sized SUB";
    if (file.empty() || !sectors || sectors > 443100) return false;
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    const auto bytes = std::streamoff(sectors) * SUBCHANNEL_SIZE;
    if (!in || in.tellg() != bytes) return false;
    sub.resize(sectors);
    if (!in.seekg(0).read(reinterpret_cast<char*>(sub.data()), bytes)) return false;
    return Analyze(stopped);
}

bool Image::Analyze(const std::function<bool()>& stopped) {
    approved = loadedAsSaved = ready = partial = playbackPlanned = false;
    repaired = 0;
    if (mode == BurnMode::RawAsSaved) return PrepareAsSaved(stopped);
    for (auto& t : tracks) {
        t.playbackEdge.reset();
        t.unconfirmedClock = false;
    }
    if (ValidateRaw(stopped)) {
        if (mode == BurnMode::Playback) PlanPlayback();
        ready = mode == BurnMode::Archival || Normalize(stopped);
        return ready;
    }
    // A broken packet cannot authorize raw recording. It also cannot erase
    // independent observations on the rest of an otherwise associated capture.
    if (!stopped() && sub.size() == sectors && sectors && sectors <= 443100 &&
        !tracks.empty() && tracks.size() <= 99) RecoverReferences(stopped);
    return false;
}

// The CRC alone does not establish that a packet is a usable position.
static bool AudioPositionAt(const Q& q, DWORD at) {
    return (q[0] & 0x4f) == 1 && !q[6] && Frames(q.data()+7) == int(at)+150 &&
        Frames(q.data()+3) >= 0 && q[1] && q[1] <= 0x99 && (q[1] & 15) <= 9 &&
        q[2] <= 0x99 && (q[2] & 15) <= 9;
}

// Read-only salvage. Never publish a tentative repair to the recording stream.
// Accept a local INDEX 01 only with a running elapsed clock. Walk backwards
// to an adjacent track transition to establish INDEX 00 independently.
void Image::RecoverReferences(const std::function<bool()>& stopped) {
    auto result = tracks;
    auto packet = [&](DWORD at) -> std::optional<Q> {
        if (at >= sectors) return {};
        auto q = Extract(sub[at]);
        if (!Valid(q)) {
            // As-saved recording sends the original bytes, even for repairable CRCs.
            if (mode == BurnMode::RawAsSaved) return {};
            auto fixed = Correct(sub, at);
            if (!fixed) return {};
            q = *fixed;
        }
        const int adr = q[0] & 15;
        if ((adr == 2 || adr == 3) && q[9] == BinToBcd(BYTE(at % 75))) return q;
        if (!AudioPositionAt(q, at)) return {};
        return q;
    };
    for (size_t i = 0; i < result.size(); ++i) {
        auto& t = result[i];
        t.exactEdge = t.knownStart = false;
        if (t.toc >= sectors || t.number < 1 || t.number > 99) continue;
        const auto track = BinToBcd(BYTE(t.number));
        const DWORD floor = i ? result[i-1].toc + 1 : 0;
        const DWORD first = std::max(floor, t.toc > 150 ? t.toc - 150 : 0ul);
        const DWORD last = std::min(sectors - 1, t.toc + 150);
        for (DWORD at = first; at <= last; ++at) {
            if (stopped()) return;
            auto q = packet(at);
            if (!q || ((*q)[0] & 15) != 1 || (*q)[1] != track || (*q)[2] != 1 ||
                Frames(q->data() + 3) != 0) continue;
            bool corroborated = false;
            for (DWORD step = 1; step <= 3; ++step) {
                auto after = packet(at + step);
                if (!after) break;
                if (((*after)[0] & 15) != 1) continue;
                corroborated = (*after)[1] == track && (*after)[2] == 1 &&
                    Frames(after->data() + 3) == int(step);
                break;
            }
            if (!corroborated) continue;
            if (t.knownStart) { t.knownStart = false; break; }
            t.knownStart = true;
            t.index01 = at;
        }
        if (!t.knownStart) continue;
        DWORD edge = t.index01;
        for (DWORD at = t.index01; ; ) {
            if (stopped()) return;
            if (!at) {
                t.exactEdge = !i && edge == 0;
                break;
            }
            auto prev = packet(--at);
            if (!prev) break;
            if (((*prev)[0] & 15) != 1) {
                if (at <= floor) break;
                continue;
            }
            if ((*prev)[1] != track) {
                t.exactEdge = i && BcdToBin((*prev)[1]) == tracks[i-1].number &&
                    (*prev)[2] >= 1 && edge == at + 1;
                break;
            }
            if ((*prev)[2] || at < floor) break;
            edge = at;
        }
        t.edge = edge;
    }
    tracks.swap(result);
    partial = true;
}

bool Image::LayoutFits() const {
    if (!sectors || sectors > 443100 || sub.size() != sectors || tracks.empty() || tracks.size() > 99)
        return false;
    for (size_t i = 0; i < tracks.size(); ++i) {
        const auto& t = tracks[i];
        if (t.number != int(i + 1) || t.toc >= sectors || t.cueEdge > t.toc ||
            (i && t.cueEdge <= tracks[i - 1].toc)) return false;
    }
    return true;
}

bool Image::PrepareAsSaved(const std::function<bool()>& stopped) {
    reason = "incompatible SUB layout";
    if (!LayoutFits()) return false;
    // Keep CUE geometry for the generated TOC. Only program positions in
    // their own CUE track may vote on that track's lead-in control flags.
    for (auto& t : tracks) t = Track(t.number, t.toc, t.cueEdge);
    std::vector<std::array<unsigned, 16>> votes(tracks.size());
    unsigned errors = 0;
    for (DWORD at = 0; at < sectors; ++at) {
        if (at % 1024 == 0 && stopped()) return false;
        const auto q = Extract(sub[at]);
        if (!Valid(q)) { ++errors; continue; }
        if (!AudioPositionAt(q, at) || !q[2]) continue;
        const size_t i = BcdToBin(q[1]) - 1;
        if (i >= tracks.size() || at < tracks[i].toc ||
            (i + 1 < tracks.size() && at >= tracks[i+1].cueEdge)) continue;
        ++votes[i][q[0] >> 4];
    }
    std::string uncertain;
    for (size_t i = 0; i < tracks.size(); ++i) {
        const auto& counts = votes[i];
        const auto best = std::max_element(counts.begin(), counts.end());
        unsigned total = 0;
        for (auto count : counts) total += count;
        if (*best >= 2 && *best > total / 2)
            tracks[i].control = BYTE(best - counts.begin());
        else
            uncertain += " T" + std::to_string(tracks[i].number);
    }
    // Derive the reference separately from the stream. Unknown boundaries
    // stay unknown and cannot be replaced with the CUE on a raw readback.
    RecoverReferences(stopped);
    if (!partial || stopped()) return false;
    reason = "Raw P-W as saved. Q CRC errors in the SUB: " + std::to_string(errors) + ".";
    if (!uncertain.empty()) reason += " Using default audio TOC flags for" + uncertain + ".";
    loadedAsSaved = true;
    return true;
}

bool Image::ConfirmAsSaved(const std::function<bool(const std::string&)>& confirm) {
    approved = false;
    if (mode != BurnMode::RawAsSaved || !loadedAsSaved || !confirm) return false;
    approved = confirm(reason + "\n\nWrite the saved program subchannels exactly as they are, "
        "including any errors or missing data? Track seeking or playback may be affected. "
        "This write cannot be certified as an archival copy.");
    return approved;
}

bool Image::ValidateRaw(const std::function<bool()>& stopped) {
    reason = "incompatible SUB layout";
    if (!LayoutFits()) return false;
    auto layout = tracks;
    for (auto& t : layout) {
        t.knownStart = true;
        t.edge = t.index01 = MAXDWORD;
    }
    std::vector<std::pair<DWORD, Q>> fixes;
    int current = 0, index = -1;
    DWORD previous = MAXDWORD;
    for (DWORD i = 0; i < sectors; ++i) {
        if ((i % 1024) == 0 && stopped()) return false;
        auto q = Extract(sub[i]);
        if (!Valid(q)) {
            const auto fix = Correct(sub, i);
            if (!fix || fixes.size() >= sectors / 50 + 1) {
                reason = "unconfirmed Q damage at LBA " + std::to_string(i);
                return false;
            }
            q = *fix;
            fixes.emplace_back(i, q);
        }
        const int adr = q[0] & 15;
        if (adr == 2 || adr == 3) {
            if (q[9] != BinToBcd(BYTE(i % 75))) return false;
            continue;
        }
        const int number = BcdToBin(q[1]), idx = BcdToBin(q[2]);
        const int relative = Frames(q.data() + 3);
        if (adr != 1 || (q[0] & 0x40) || !number || number > int(layout.size()) ||
            q[1] != BinToBcd(BYTE(number)) || idx > 99 || q[2] != BinToBcd(BYTE(idx)) ||
            q[6] || relative < 0 || Frames(q.data() + 7) != int(i) + 150) return false;
        auto& t = layout[number - 1];
        if (number != current) {
            if (number != current + 1 || idx > 1) return false;
            current = number;
            index = -1;
            t.control = q[0] >> 4;
            t.firstPosition = i;
            t.edge = i;
            t.exactEdge = i == 0 || (previous != MAXDWORD && previous + 1 == i);
        }
        if (idx < index) return false;
        if (idx == 1 && index != 1) {
            if (relative > int(i)) return false;
            t.index01 = i - relative;
            if (index == -1) t.edge = t.index01;
            // Align the SUB to this particular CUE, but keep small, real TOC/Q differences.
            if (std::abs(int(t.index01) - int(t.toc)) > 150 || t.index01 < t.edge ||
                (previous != MAXDWORD && t.index01 <= previous)) return false;
        }
        t.lastPosition = i;
        index = idx;
        previous = i;
    }
    if (previous == MAXDWORD || sectors - previous > 4) return false;
    for (const auto& t : layout) if (t.index01 == MAXDWORD) return false;
    for (const auto& [at, packet] : fixes) Overlay(sub[at], packet);
    repaired = unsigned(fixes.size());
    tracks.swap(layout);
    reason.clear();
    return true;
}

// Validate timing in the captured stream before synthesizing any clocks.
// A normal countdown ends at one or zero, consistently throughout the gap.
// Catalog and ISRC packets don't carry a relative clock.
static bool PlaybackClocksAgree(const std::vector<PW>& sub, const Track& t) {
    std::optional<int> convention;
    bool consistent = true, allZero = true, directLast = false;
    unsigned countdowns = 0;
    for (DWORD at = t.edge; at < t.index01; ++at) {
        const auto q = Extract(sub[at]);
        if ((q[0] & 15) != 1) continue;
        const int relative = Frames(q.data() + 3);
        const int delta = int(t.index01 - at) - relative;
        if (q[2] != 0 || q[1] != BinToBcd(BYTE(t.number))) return false;
        if ((delta != 0 && delta != 1) || (convention && *convention != delta))
            consistent = false;
        convention = delta;
        allZero &= relative == 0;
        directLast = at + 1 == t.index01;
        ++countdowns;
    }
    if (t.edge != t.index01 && !countdowns) return false;

    // A displaced short gap can have a frozen zero countdown. As in the
    // scanner, require both transitions and three direct elapsed clocks.
    const bool frozen = !consistent && allZero && countdowns >= 2 &&
        t.edge >= t.toc && directLast;
    if (!consistent && !frozen) return false;
    unsigned elapsed = 0;
    for (DWORD at = t.index01; at <= t.lastPosition && at <= t.index01 + 3; ++at) {
        const auto q = Extract(sub[at]);
        if ((q[0] & 15) != 1) {
            if (frozen && at < t.index01 + 3) return false;
            continue;
        }
        if (q[1] != BinToBcd(BYTE(t.number)) || !q[2] ||
            Frames(q.data() + 3) != int(at - t.index01)) return false;
        ++elapsed;
    }
    return elapsed >= (frozen ? 3u : 2u);
}

// Establish the playback layout independently of raw metadata placement.
// A raw-only failure must leave the validated SAO boundaries available.
void Image::PlanPlayback() {
    for (size_t i = 1; i < tracks.size(); ++i) {
        auto& t = tracks[i];
        if (!t.exactEdge || !t.knownStart) continue;
        const DWORD duration = t.index01 - t.edge;
        if (duration >= t.toc - tracks[i-1].toc) continue;
        if (!PlaybackClocksAgree(sub, t)) {
            t.unconfirmedClock = true;
            continue;
        }
        t.playbackEdge = t.toc - duration;
    }
    playbackPlanned = true;
}

Track Image::Expected(const Track& source, bool rawWritten) const {
    // SAO generates positions from the CUE. Unknowns in a partial SUB must
    // not suppress reads on either side of the recorded INDEX 00.
    if (rawWritten && (mode == BurnMode::Archival || mode == BurnMode::RawAsSaved)) return source;
    Track target = source;
    target.index01 = target.toc;
    if (mode == BurnMode::Playback && playbackPlanned && source.playbackEdge) target.cueEdge = *source.playbackEdge;
    target.edge = target.cueEdge;
    target.exactEdge = target.knownStart = true;
    return target;
}

// Only called on a complete, validated capture. Keep the measured tracks for
// discrepancy reports. Never change the BIN, CUE, SUB or the R-W bits at any LBA.
bool Image::Normalize(const std::function<bool()>& stopped) {
    auto layout = tracks;
    for (auto& t : layout) t = Expected(t);
    auto output = sub;
    struct Metadata {
        DWORD at;
        size_t owner;
        Q q;
        std::string boundaryIsrc; // populated only when both tracks are possible
    };
    std::vector<Metadata> move;
    // Only codes bracketed by positions from one track can vouch for
    // metadata at a transition. Resolve ambiguous records after both sides.
    std::vector<std::set<std::string>> trackCodes(tracks.size());
    const auto end = [&](size_t i) { return i + 1 < layout.size() ? layout[i+1].cueEdge : sectors; };
    size_t current = 0, captured = 0;
    BYTE programIndex = 1;
    for (DWORD at = 0; at < sectors; ++at) {
        if (!(at % 1024) && stopped()) return false;
        if (at == end(current)) {
            ++current;
            programIndex = 1;
        }
        if (captured + 1 < tracks.size() && at >= tracks[captured+1].firstPosition) ++captured;
        const auto& t = layout[current];
        const bool pause = at < t.toc;
        auto& raw = output[at];
        for (auto& symbol : raw) symbol = BYTE((symbol & 0x7f) | (pause ? 0x80 : 0));

        const auto original = Extract(sub[at]);
        const bool position = (original[0] & 15) == 1;
        const auto id = position ? std::nullopt : PregapCrc::DecodeQMetadata(original);
        if (id) {
            // Leave space for direct INDEX 00/01 reads, countdown and elapsed
            // clocks. ISRC belongs to the captured track even if its edge moves.
            // A disc-wide catalog packet can follow the next start. Reserve
            // the last quarter-second before INDEX 01 for position clocks,
            // including the previous program when the gap is very short.
            constexpr DWORD approach = (75 + 3) / 4;
            const bool catalog = (original[0] & 15) == 2;
            const bool between = !catalog && captured + 1 < tracks.size() &&
                at > tracks[captured].lastPosition;
            if (!catalog && !between && at > tracks[captured].firstPosition &&
                at < tracks[captured].lastPosition)
                trackCodes[captured].insert(*id);
            size_t owner = catalog ? current : captured;
            if (catalog && current+1 < tracks.size() && tracks[current+1].toc - at <= approach)
                owner = current+1;
            const bool nearStart = catalog && at < t.toc && t.toc - at <= approach;
            if (!between && owner == current && !nearStart && at >= t.cueEdge + 3 && at + 3 < end(current) &&
                (at + 3 < t.toc || at >= t.toc + 4)) continue;
            move.push_back({at, owner, original, between ? *id : std::string{}});
        }
        Q q{};
        const bool sameTrack = position && original[1] == BinToBcd(BYTE(t.number));
        q[0] = sameTrack ? original[0] : BYTE((t.control << 4) | 1);
        q[1] = BinToBcd(BYTE(t.number));
        // Replacing metadata or extending the end of a track must not
        // regress an already running INDEX 02 (or later) to INDEX 01.
        if (sameTrack && at > t.toc && original[2] > programIndex) programIndex = original[2];
        q[2] = pause ? 0 : programIndex;
        Time(q.data() + 3, pause ? t.toc - at : at - t.toc);
        Time(q.data() + 7, at + 150);
        SubchannelFillCRC(q.data());
        if (q != original) Overlay(raw, q);
    }
    // Only interior codes can identify an owner. Check all assignments for
    // conflicts before moving anything, without changing that evidence.
    auto assignedCodes = trackCodes;
    for (auto& item : move) {
        if (stopped()) return false;
        if (!item.boundaryIsrc.empty()) {
            const auto left = item.owner, right = left + 1;
            const auto& code = item.boundaryIsrc;
            const bool onLeft = trackCodes[left].contains(code);
            const bool onRight = trackCodes[right].contains(code);
            if (onLeft != onRight) {
                item.owner = onLeft ? left : right;
            } else {
                // A continuous elapsed clock can place the start under a
                // metadata packet. Otherwise require the CUE edge to fall
                // inside the hole, with no conflicting track identifier.
                const auto& next = tracks[right];
                if (item.at >= next.index01) item.owner = right;
                else if (next.cueEdge > tracks[left].lastPosition && next.cueEdge <= next.firstPosition)
                    item.owner = item.at < next.cueEdge ? left : right;
                else {
                    reason = "ambiguous ISRC track at LBA " + std::to_string(item.at);
                    return false;
                }
            }
            auto& ids = assignedCodes[item.owner];
            if (!ids.empty() && (ids.size() != 1 || !ids.contains(code))) {
                reason = "conflicting ISRC at LBA " + std::to_string(item.at);
                return false;
            }
            ids.insert(code);
        }
    }
    for (auto& item : move) {
        if (stopped()) return false;
        // Any stable program index can carry metadata. Leave three intact
        // positions on each side of every packet and track/index transition.
        const DWORD first = tracks[item.owner].toc + 4, limit = end(item.owner);
        auto place = [&](DWORD at) {
            if (at < first || at + 3 >= limit) return false;
            const auto q = Extract(output[at]);
            if ((q[0] & 15) != 1 || !q[2] || q[1] != BinToBcd(BYTE(tracks[item.owner].number)))
                return false;
            for (DWORD i = at - 3; i <= at + 3; ++i) {
                const auto neighbor = Extract(output[i]);
                if (neighbor[0] != q[0] || neighbor[1] != q[1] || neighbor[2] != q[2]) return false;
            }
            item.q[9] = BinToBcd(BYTE(at % 75));
            SubchannelFillCRC(item.q.data());
            Overlay(output[at], item.q);
            return true;
        };
        const DWORD origin = std::min(std::max(item.at, first), limit);
        bool placed = false;
        for (DWORD d = 0; d <= 150; ++d) {
            if (place(origin + d) || (d && d <= origin && place(origin - d))) {
                placed = true;
                break;
            }
        }
        if (!placed) {
            reason = "no safe position for SUB metadata";
            return false;
        }
    }
    if (stopped()) return false;
    sub.swap(output);
    return true;
}

bool AllowSAO(const Image& image, bool rawUnavailable, const ConfirmFallback& confirm) {
    if (image.mode == BurnMode::RawAsSaved && !image.CanWriteRaw()) return false;
    if (!rawUnavailable && (image.CanWriteRaw() || image.reason.empty())) return true;
    const auto reason = rawUnavailable ? "The recorder or medium cannot use raw P-W." : image.reason;
    std::string message = reason + "\n\nSAO lets the drive generate subchannels. "
        "Captured P-W, including CD+G, cannot be preserved.";
    if (image.mode != BurnMode::Playback)
        message += "\nThis will not be an archival copy. Archival verification cannot pass.";
    if (image.playbackPlanned) message += "\nOptiScan will use the playback pregaps.";
    else message += "\nOptiScan will use the CUE track layout.";
    message += "\n\nContinue with SAO instead?";
    return confirm && confirm(message);
}

std::string Image::Changes() const {
    std::ostringstream text;
    for (const auto& t : tracks) {
        if (t.edge == t.cueEdge && t.index01 == t.toc && t.exactEdge) continue;
        if (text.tellp() > 0) text << ", ";
        text << "T" << t.number << ' ';
        if (t.exactEdge) text << t.index01 - t.edge;
        else text << '?';
        text << "->" << t.toc - t.cueEdge;
        if (t.knownStart && t.index01 != t.toc) text << " (Q start " << std::showpos
            << int(t.toc) - int(t.index01) << std::noshowpos << ')';
    }
    return text.str();
}

// Full DAO-96 stream. The lead-in advertises CUE addresses, while the program
// area has independent subcode. Each TOC point occupies three consecutive frames.
PW Image::Subcode(DWORD sector) const {
    if (sector >= Program && sector < Program + sectors) return sub[sector - Program];
    PW raw{};
    Q q{};
    if (sector < LeadIn) {
        if (!cdText.empty()) memcpy(raw.data(), cdText.data() + (sector % (cdText.size() / 96)) * 96, 96);
        const auto point = sector / 3 % (tracks.size() + 3);
        const auto& t = point >= 3 ? tracks[point - 3] : point == 0 ? tracks.front() : tracks.back();
        q[0] = BYTE(1 | (t.control << 4));
        q[2] = point < 3 ? BYTE(0xa0 + point) : BinToBcd(BYTE(t.number));
        Time(q.data() + 3, 95 * 4500 + sector);
        if (point < 2) q[7] = BinToBcd(BYTE(t.number));
        else Time(q.data() + 7, 150 + (point == 2 ? sectors : t.toc));
    } else if (sector < Program) {
        raw.fill(0x80);
        q[0] = BYTE(1 | (tracks.front().control << 4));
        q[1] = 1;
        Time(q.data() + 3, Program - sector + Expected(tracks.front()).index01);
        Time(q.data() + 7, sector - LeadIn);
    } else {
        const DWORD elapsed = sector - Program - sectors;
        if (elapsed >= 150 && ((elapsed - 150) * 4 / 75) % 2 == 0) raw.fill(0x80);
        q[0] = BYTE(1 | (tracks.back().control << 4));
        q[1] = 0xaa;
        q[2] = 1;
        Time(q.data() + 3, elapsed);
        Time(q.data() + 7, sector - LeadIn);
    }
    SubchannelFillCRC(q.data());
    Overlay(raw, q);
    return raw;
}

bool SameTOC(const Image& image, const BYTE* data, size_t length, bool rawWritten) {
    const size_t need = 4 + 8 * (image.tracks.size() + 1);
    if (image.tracks.empty() || length < need || size_t(data[0] * 256 + data[1] + 2) != need ||
        data[2] != image.tracks.front().number || data[3] != image.tracks.back().number) return false;
    for (size_t i = 0; i <= image.tracks.size(); ++i) {
        const auto* desc = data + 4 + 8 * i;
        const bool last = i == image.tracks.size();
        const DWORD start = (DWORD(desc[4]) << 24) | (DWORD(desc[5]) << 16) | (DWORD(desc[6]) << 8) | desc[7];
        // Only a submitted raw image supplies a known lead-in control nibble.
        if (!last && rawWritten && image.CanWriteRaw() && (desc[1] & 15) != image.tracks[i].control)
            return false;
        if (desc[2] != (last ? 0xaa : image.tracks[i].number) ||
            (!last && (desc[1] & 4)) || start != (last ? image.sectors : image.tracks[i].toc)) return false;
    }
    return true;
}

// A validated catalog or ISRC packet has no position. Only bridge the last
// countdown frame when both earlier clocks agree with the exact gap edge.
static bool CountdownAcrossMetadata(int number, DWORD edge, DWORD start, const Lookup& read) {
    if (start < edge || start - edge < 3) return false;
    const auto zero = read(edge), a = read(start - 3), b = read(start - 2);
    const auto pause = [number](const auto& p) {
        return p && p->IsPosition() && p->track == number && !p->index;
    };
    return pause(zero) && pause(a) && pause(b) && (a->relative == 3 || a->relative == 2) &&
        b->relative == a->relative - 1 && zero->relative == int(start - edge) - (3 - a->relative);
}

Outcome Compare(const Track& t, const Lookup& read, int previousTrack) {
    if (previousTrack < 0) previousTrack = t.number - 1;
    if (!t.knownStart) return {Match::Unknown, Match::Unknown};
    const auto one = read(t.index01);
    const auto last = t.index01 ? read(t.index01 - 1) : std::nullopt;
    // A disputed or missing INDEX 01 cannot invalidate an earlier confirmed
    // start. Check the surrounding positions before deciding what is unknown.
    auto index = !one || !one->IsPosition() ? Match::Unknown :
        (one->track == t.number && one->index == 1 && one->relative == 0 ? Match::Same : Match::Different);
    if (last && last->IsPosition() && last->track == t.number && last->index >= 1) index = Match::Different;
    if (!t.exactEdge) return {Match::Unknown, index};
    const auto zero = t.edge < t.index01 ? read(t.edge) : one;
    const auto before = t.edge ? read(t.edge - 1) : std::nullopt;
    const bool endConfirmed = last && (last->IsPosition() || (last->IsMetadata() &&
        index == Match::Same && CountdownAcrossMetadata(t.number, t.edge, t.index01, read)));
    if ((before && before->IsPosition() && (before->track == t.number ||
            (previousTrack > 0 && (before->track != previousTrack || before->index < 1)))) ||
        (zero && zero->IsPosition() && (zero->track != t.number || zero->index != int(t.edge == t.index01))) ||
        (last && last->IsPosition() && t.edge < t.index01 && (last->track != t.number || last->index != 0)))
        return {Match::Different, index};
    if (!zero || !zero->IsPosition() || (t.edge && (!before || !before->IsPosition())) ||
        (t.index01 && !endConfirmed)) return {Match::Unknown, index};
    return {index, index};
}

// Check clocks against the CUE independently of the captured Q reference.
// A faithful archival burn can match that reference and still disagree here.
Match CheckTiming(const Track& t, DWORD end, const Lookup& read) {
    if (t.toc >= end || t.cueEdge > t.toc) return Match::Unknown;
    bool missing = false;
    int clocks = 0;
    for (DWORD at = t.toc; at < end && at - t.toc <= 2; ++at) {
        const auto p = read(at);
        if (!p || p->IsMetadata()) {
            if (at == t.toc) missing = true;
            continue;
        }
        const bool matches = p->track == t.number && p->index >= 1 &&
            (at != t.toc || p->index == 1) && p->relative == int(at - t.toc);
        if (!p->IsPosition()) {
            // Never count a lone retry as a clock. A contrary vote also
            // prevents the other two clocks from verifying this boundary.
            if (at == t.toc || p->evidence != QEvidence::UnconfirmedPosition || !matches) missing = true;
            continue;
        }
        if (!matches) return Match::Different;
        ++clocks;
    }
    if (t.cueEdge < t.toc) {
        // Some drives count the final gap frame as zero. Require the same
        // convention at both ends, so a frozen countdown cannot pass.
        std::optional<int> convention;
        for (DWORD at : {t.cueEdge, t.toc - 1}) {
            const auto p = read(at);
            if (at == t.toc - 1 && p && p->IsMetadata() &&
                CountdownAcrossMetadata(t.number, t.cueEdge, t.toc, read)) continue;
            if (!p || !p->IsPosition()) { missing = true; continue; }
            const int delta = int(t.toc - at) - p->relative;
            if (p->track != t.number || p->index != 0 || (delta != 0 && delta != 1) ||
                (convention && *convention != delta)) return Match::Different;
            convention = delta;
        }
    }
    return missing || clocks < 2 ? Match::Unknown : Match::Same;
}

// Compare the actual clocks at both the CUE and captured boundaries. A
// TOC/Q discrepancy is compatible with an archive only at the same addresses
// and with the same track, index and relative time as the validated SUB.
Match CheckCapturedTiming(const Image& image, const Track& t, const Lookup& read) {
    const bool saved = image.mode == BurnMode::RawAsSaved && image.partial;
    if ((!saved && (image.mode != BurnMode::Archival || !image.ready)) || image.sub.size() != image.sectors ||
        !t.knownStart || t.index01 >= image.sectors || t.toc >= image.sectors)
        return Match::Unknown;

    std::set<DWORD> positions;
    for (DWORD edge : {t.cueEdge, t.edge}) {
        if (edge) positions.insert(edge - 1);
        positions.insert(edge);
    }
    for (DWORD start : {t.toc, t.index01}) {
        if (start) positions.insert(start - 1);
        for (DWORD step = 0; step <= 2 && start + step < image.sectors; ++step)
            positions.insert(start + step);
    }
    // Compare() uses these countdown samples when a catalog or ISRC
    // packet replaces the final position. Check them against the SUB too.
    if (t.index01 >= 3 && t.index01 - 3 >= t.edge &&
        (Extract(image.sub[t.index01 - 1])[0] & 15) != 1) {
        positions.insert(t.index01 - 3);
        positions.insert(t.index01 - 2);
    }
    bool missing = false;
    for (DWORD at : positions) {
        if (at >= image.sectors) return Match::Unknown;
        const auto expected = Extract(image.sub[at]);
        if (saved && (!Valid(expected) || (!AudioPositionAt(expected, at) &&
            (expected[9] != BinToBcd(BYTE(at % 75)) || !PregapCrc::DecodeQMetadata(expected))))) {
            missing = true;
            continue;
        }
        const auto actual = read(at);
        if (!actual || actual->evidence == QEvidence::Conflict ||
            actual->evidence == QEvidence::UnconfirmedPosition) {
            missing = true;
            continue;
        }
        if (actual->evidence == QEvidence::MetadataMismatch) return Match::Different;
        if ((expected[0] & 15) != 1) {
            // BoundaryReader sets this only for an exact, CRC-checked raw
            // metadata match at this LBA. It is never a position vote.
            if (actual->evidence != QEvidence::MatchingMetadata) return Match::Different;
            continue;
        }
        if (!actual->IsPosition() || actual->control != (expected[0] >> 4) ||
            actual->track != BcdToBin(expected[1]) ||
            actual->index != BcdToBin(expected[2]) || actual->relative != Frames(expected.data() + 3))
            return Match::Different;
    }
    return missing ? Match::Unknown : Match::Same;
}

// IMAPI may seek or split a request anywhere, including inside the 96 subcode bytes.
bool Render(const Image& image, ULONGLONG offset, BYTE* dest, DWORD bytes, const Read& audio) {
    if (!image.CanWriteRaw() || offset > image.Bytes() || bytes > image.Bytes() - offset) return false;
    std::array<BYTE, Stride> block{};
    while (bytes) {
        const DWORD sector = DWORD(offset / Stride);
        const DWORD begin = DWORD(offset % Stride);
        const DWORD take = std::min(bytes, Stride - begin);
        if (sector >= Program && sector < Program + image.sectors) {
            if (!audio(sector - Program, 1, block.data())) return false;
        } else memset(block.data(), 0, AUDIO_SECTOR_SIZE);
        const auto pw = image.Subcode(sector);
        memcpy(block.data() + AUDIO_SECTOR_SIZE, pw.data(), pw.size());
        memcpy(dest, block.data() + begin, take);
        dest += take;
        bytes -= take;
        offset += take;
    }
    return true;
}

// Find a unique alignment on two separate audio windows. Silence, periodic
// signals and disagreeing windows must never select an arbitrary offset.
static std::optional<int> Alignment(DWORD sectors, const Read& source, const Read& disc,
    bool& uncertain) {
    if (sectors < 20) return 0;
    constexpr int width = AUDIO_SECTOR_SIZE;
    std::vector<BYTE> observed(13 * width), expected(width);
    std::optional<int> found;
    bool ambiguous = false;
    // Sparse programs can put every evenly spaced probe in silence. Try a
    // bounded set near both ends too. Never count the same sector twice.
    std::vector<DWORD> probes;
    for (DWORD attempt = 1; attempt <= 6; ++attempt)
        probes.push_back(6 + (sectors - 13) * attempt / 7);
    for (DWORD distance : {6ul, 22ul, 46ul, 81ul}) {
        if (distance + 6 >= sectors) break;
        probes.push_back(distance);
        probes.push_back(sectors - 1 - distance);
    }
    std::set<DWORD> sampled;
    for (const DWORD at : probes) {
        if (!sampled.insert(at).second) continue;
        if (!source(at, 1, expected.data()) || !disc(at - 6, 13, observed.data())) return {};
        std::optional<int> shift;
        for (int n = -3000; n <= 3000; ++n) {
            if (memcmp(expected.data(), observed.data() + 6 * width + 4 * n, width)) continue;
            if (shift) { ambiguous = true; shift.reset(); break; }
            shift = n;
        }
        if (!shift) continue;
        if (found) return *found == *shift ? found : std::nullopt;
        found = shift;
    }
    // Still compare every byte at zero. A mismatch alone cannot establish
    // corruption when the offset is ambiguous or has only one vote.
    uncertain = ambiguous || found.has_value();
    return 0;
}

Audio CompareAudio(DWORD sectors, const Read& source, const Read& disc,
    const ObserveAudio& observe, const RetryAudio& retry) {
    if (!sectors || sectors > 449849) return {};
    bool uncertain = false;
    const auto shift = Alignment(sectors, source, disc, uncertain);
    // The BIN comparison needs a common alignment. AccurateRip needs only
    // the actual disc, in order, even when probes disagree or the BIN fails.
    bool comparing = shift.has_value();
    if (!comparing && !observe) return {};
    constexpr int width = AUDIO_SECTOR_SIZE;
    constexpr DWORD batch = 24;
    std::vector<BYTE> actual(batch * width), expected((batch + 1) * width);
    const int bytes = int(sectors) * width;
    Audio result{Match::Unknown, shift.value_or(0)};
    unsigned retriesLeft = retry ? MaxAudioRetryBlocks : 0;
    const int offset = result.shift * 4;
    for (DWORD pos = 0; pos < sectors; pos += batch) {
        const DWORD count = std::min(batch, sectors - pos);
        if (!disc(pos, count, actual.data())) return result;
        const int base = int(pos) * width;
        const int from = std::max(0, base - offset);
        const int to = std::min(bytes, base + int(count) * width - offset);
        if (comparing && from < to) {
            const int first = from / width;
            if (!source(first, (to + width - 1) / width - first, expected.data())) {
                comparing = false;
            } else {
                const auto* a = actual.data() + (from + offset - base);
                const auto* b = expected.data() + from % width;
                auto difference = [&] {
                    const auto mismatch = std::mismatch(a, a + (to - from), b);
                    return DWORD((from + (mismatch.first - a)) / width);
                };
                if (memcmp(a, b, to - from)) {
                    const DWORD initial = difference();
                    bool confirmed = false;
                    if (retriesLeft) {
                        --retriesLeft;
                        confirmed = retry(pos, count, initial, actual.data());
                    }
                    // Keep the first difference, but still recover later transient
                    // reads before handing the sequential disc PCM to AccurateRip.
                    if (result.match != Match::Different && (!confirmed || memcmp(a, b, to - from))) {
                        if (uncertain) {
                            result.alignmentUncertain = true;
                            comparing = false;
                        } else {
                            result.match = Match::Different;
                            result.firstDifference = confirmed ? difference() : initial;
                        }
                    }
                    if (result.match == Match::Different && !retriesLeft) comparing = false;
                }
            }
        }
        // Publish each recorded block exactly once, after any confirmation.
        if (observe) observe(pos, count, actual.data());
        else if (!comparing) return result;
    }
    if (comparing && result.match != Match::Different) result.match = Match::Same;
    return result;
}
} // namespace BurnFidelity
