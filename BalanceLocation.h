#pragma once
#include <windows.h>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

namespace Diagnostics {
// Snapshot just the audio extents. A media-change abort clears the live TOC,
// but the evidence collected before the change still belongs to this disc.
class BalanceLocations {
    struct Span { DWORD first, start, last; int number; };
    std::vector<Span> tracks;

    struct Position { int track=0; std::string time; };
    Position Find(DWORD at, bool after=false) const {
        for (const auto& t:tracks) {
            if (at<t.first || at>t.last) continue;
            // INDEX 01 is the track's zero. CD audio uses 75 sectors per
            // second. Round the whole offset once, including in a pregap.
            const auto position=std::uint64_t{at}+after;
            const auto frames=position<t.start ? t.start-position : position-t.start;
            const auto ms=(frames*1000+37)/75;
            std::ostringstream time;
            if (position<t.start) time<<'-';
            time<<std::setfill('0')<<std::setw(2)<<ms/60000<<':'
                <<std::setw(2)<<ms/1000%60<<'.'<<std::setw(3)<<ms%1000;
            return {t.number,time.str()};
        }
        return {};
    }
public:
    BalanceLocations()=default;
    template<class Disc>
    explicit BalanceLocations(const Disc& disc) {
        for (const auto& t:disc.tracks) {
            if (!t.isAudio || t.trackNumber<=0 || t.startLBA>t.endLBA) continue;
            const DWORD first=t.trackNumber==1 ? 0 : t.pregapLBA;
            tracks.push_back({first,t.startLBA,t.endLBA,t.trackNumber});
        }
    }
    std::string operator()(DWORD at) const {
        auto text="LBA "+std::to_string(at);
        const auto p=Find(at);
        if (p.track) text+=" (Track "+std::to_string(p.track)+", "+p.time+
            (p.time.front()=='-' ? " pregap)" : ")");
        return text;
    }
    // Keep the exclusive end on the track containing the final sector,
    // including at a track boundary or lead-out.
    void PrintInterval(std::ostream& out,DWORD first,DWORD last) const {
        const auto begin=Find(first), end=Find(last,true);
        if (!begin.track || !end.track) {
            out << std::left << std::setw(22) << "Sector range" << "LBA " << first << " - " << last;
            return;
        }
        out << std::left << std::setw(22) << ("Track "+std::to_string(begin.track))
            << begin.time << " - ";
        if (end.track!=begin.track) out << "Track " << end.track << ' ';
        out << end.time;
        if (begin.time.front()=='-' || end.time.front()=='-') out << " (includes pregap)";
    }
    // Append fields so existing readers can keep their LBA and timing indices.
    void AppendCsv(std::ostream& out,DWORD at) const {
        const auto p=Find(at);
        out<<',';
        if (p.track) out<<p.track;
        out<<','<<p.time;
    }
};
}
