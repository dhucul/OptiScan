#define NOMINMAX
#include "BurnFidelity.h"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>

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
    ready = false;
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
    partial = false;
    if (ValidateRaw(stopped)) return true;
    // A broken packet cannot authorize raw recording. It also cannot erase
    // independent observations on the rest of an otherwise associated capture.
    if (!stopped() && sub.size() == sectors && sectors && sectors <= 443100 &&
        !tracks.empty() && tracks.size() <= 99) RecoverReferences(stopped);
    return false;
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
            auto fixed = Correct(sub, at);
            if (!fixed) return {};
            q = *fixed;
        }
        const int adr = q[0] & 15;
        if ((adr == 2 || adr == 3) && q[9] == BinToBcd(BYTE(at % 75))) return q;
        if ((q[0] & 0x4f) != 1 || q[6] || Frames(q.data() + 7) != int(at) + 150 ||
            Frames(q.data() + 3) < 0 || !q[1] || q[1] > 0x99 || (q[1] & 15) > 9 ||
            q[2] > 0x99 || (q[2] & 15) > 9) return {};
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

bool Image::ValidateRaw(const std::function<bool()>& stopped) {
    ready = false;
    repaired = 0;
    reason = "incompatible SUB layout";
    if (!sectors || sectors > 443100 || sub.size() != sectors || tracks.empty() || tracks.size() > 99)
        return false;
    auto layout = tracks;
    for (size_t i = 0; i < layout.size(); ++i) {
        auto& t = layout[i];
        if (t.number != int(i + 1) || t.toc >= sectors || t.cueEdge > t.toc ||
            (i && t.cueEdge <= layout[i - 1].toc)) return false;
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
        index = idx;
        previous = i;
    }
    if (previous == MAXDWORD || sectors - previous > 4) return false;
    for (const auto& t : layout) if (t.index01 == MAXDWORD) return false;
    for (const auto& [at, packet] : fixes) Overlay(sub[at], packet);
    repaired = unsigned(fixes.size());
    tracks.swap(layout);
    reason.clear();
    ready = true;
    return true;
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
        Time(q.data() + 3, Program - sector + tracks.front().index01);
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

bool SameTOC(const Image& image, const BYTE* data, size_t length) {
    const size_t need = 4 + 8 * (image.tracks.size() + 1);
    if (image.tracks.empty() || length < need || size_t(data[0] * 256 + data[1] + 2) != need ||
        data[2] != image.tracks.front().number || data[3] != image.tracks.back().number) return false;
    for (size_t i = 0; i <= image.tracks.size(); ++i) {
        const auto* desc = data + 4 + 8 * i;
        const bool last = i == image.tracks.size();
        const DWORD start = (DWORD(desc[4]) << 24) | (DWORD(desc[5]) << 16) | (DWORD(desc[6]) << 8) | desc[7];
        if (desc[2] != (last ? 0xaa : image.tracks[i].number) ||
            (!last && (desc[1] & 4)) || start != (last ? image.sectors : image.tracks[i].toc)) return false;
    }
    return true;
}

Outcome Compare(const Track& t, const Lookup& read) {
    if (!t.knownStart) return {Match::Unknown, Match::Unknown};
    const auto one = read(t.index01);
    const auto last = t.index01 ? read(t.index01 - 1) : std::nullopt;
    if (one && one->sameMetadata) return {Match::Unknown, Match::Unknown};
    auto index = !one ? Match::Unknown :
        (one->track == t.number && one->index == 1 && one->relative == 0 ? Match::Same : Match::Different);
    if (last && last->track == t.number && last->index >= 1) index = Match::Different;
    if (!t.exactEdge) return {Match::Unknown, index};
    const auto zero = t.edge < t.index01 ? read(t.edge) : one;
    const auto before = t.edge ? read(t.edge - 1) : std::nullopt;
    if ((before && before->sameMetadata) || (zero && zero->sameMetadata))
        return {Match::Unknown, index};
    bool endConfirmed = last.has_value();
    if (last && last->sameMetadata) {
        // A matching catalog/ISRC frame can replace the last countdown position.
        // Check the two preceding clocks and the elapsed clock across the gap.
        endConfirmed = false;
        if (t.index01 >= t.edge + 3 && index == Match::Same) {
            const auto a = read(t.index01 - 3), b = read(t.index01 - 2);
            endConfirmed = a && b && a->track == t.number && b->track == t.number &&
                !a->index && !b->index && a->relative == 3 && b->relative == 2;
        }
    }
    if ((before && before->track == t.number) ||
        (zero && (zero->track != t.number || zero->index != int(t.edge == t.index01))) ||
        (last && !last->sameMetadata && t.edge < t.index01 && (last->track != t.number || last->index != 0)))
        return {Match::Different, index};
    if (!zero || (t.edge && !before) || (t.index01 && !endConfirmed)) return {Match::Unknown, index};
    return {index, index};
}

// IMAPI may seek or split a request anywhere, including inside the 96 subcode bytes.
bool Render(const Image& image, ULONGLONG offset, BYTE* dest, DWORD bytes, const Read& audio) {
    if (!image.ready || offset > image.Bytes() || bytes > image.Bytes() - offset) return false;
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
static std::optional<int> Alignment(DWORD sectors, const Read& source, const Read& disc) {
    if (sectors < 20) return 0;
    constexpr int width = AUDIO_SECTOR_SIZE;
    std::vector<BYTE> observed(13 * width), expected(width);
    std::optional<int> found;
    for (DWORD attempt = 1; attempt <= 6; ++attempt) {
        const DWORD at = 6 + (sectors - 13) * attempt / 7;
        if (!source(at, 1, expected.data()) || !disc(at - 6, 13, observed.data())) return {};
        std::optional<int> shift;
        for (int n = -3000; n <= 3000; ++n) {
            if (memcmp(expected.data(), observed.data() + 6 * width + 4 * n, width)) continue;
            if (shift) { shift.reset(); break; }
            shift = n;
        }
        if (!shift) continue;
        if (found) return *found == *shift ? found : std::nullopt;
        found = shift;
    }
    return 0;
}

Audio CompareAudio(DWORD sectors, const Read& source, const Read& disc) {
    if (!sectors || sectors > 449849) return {};
    const auto shift = Alignment(sectors, source, disc);
    if (!shift) return {};
    constexpr int width = AUDIO_SECTOR_SIZE;
    constexpr DWORD batch = 24;
    std::vector<BYTE> actual(batch * width), expected((batch + 1) * width);
    const int bytes = int(sectors) * width;
    const int offset = *shift * 4;
    for (DWORD pos = 0; pos < sectors; pos += batch) {
        const DWORD count = std::min(batch, sectors - pos);
        if (!disc(pos, count, actual.data())) return {};
        const int base = int(pos) * width;
        const int from = std::max(0, base - offset);
        const int to = std::min(bytes, base + int(count) * width - offset);
        if (from >= to) continue;
        const int first = from / width;
        if (!source(first, (to + width - 1) / width - first, expected.data())) return {};
        const auto* a = actual.data() + (from + offset - base);
        const auto* b = expected.data() + from % width;
        if (memcmp(a, b, to - from)) {
            auto difference = std::mismatch(a, a + (to - from), b);
            return {Match::Different, *shift, DWORD((from + (difference.first - a)) / width)};
        }
    }
    return {Match::Same, *shift};
}
} // namespace BurnFidelity
