#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <sstream>
#include <iomanip>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The iHAS124 F uses a different DF 08 layout. Never infer it from length
// or a plausible MSF triplet. The axis names and units are uncalibrated.
namespace Cl99Servo {
using Byte = std::uint8_t;
using Bytes = std::span<const Byte>;

inline bool IsIhas124F(std::string_view model) {
    // INQUIRY pads the middle of the name with spaces.
    if (model.size()<9 || model.substr(0,7)!="iHAS124" || model.back()!='F') return false;
    const auto gap=model.substr(7,model.size()-8);
    return gap.find_first_not_of(' ')==std::string_view::npos;
}

struct Reading25 { Byte s75, s24; };
struct Reply {
    Reading25 reading;
    std::array<Byte,2> opaque;

    std::string RawHex() const {
        std::ostringstream hex;
        hex << std::hex << std::uppercase << std::setfill('0');
        for (auto b : {reading.s75,reading.s24,opaque[0],opaque[1]})
            hex << std::setw(2) << int(b);
        return hex.str();
    }
};
// CL9P route 22 exposes monitor 6C when the middle slot and mux match.
// These are two separate controller windows, both in whole counts.
struct Signal6C {
    int level = -1;     // mode 89, signed midpoint offset + 512
    int span = -1;      // mode 88, independent range
    std::array<unsigned,3> gains{};
    bool Valid() const {
        return level>=0 && level<1024 && span>=0 && span<1024 &&
            std::all_of(gains.begin(),gains.end(),[](unsigned gain){return gain<=0xfff;});
    }
};

// A short span reading near the start of a Q interval. The position
// reports bracket this reading separately from the longer FE/TE command.
struct SpanPoint {
    std::uint32_t start=0, sectors=0, before=0, after=0, badCrc=0;
    Byte track=0, endTrack=0;
    std::array<unsigned,3> gains{};
    int span=-1, baseline=-1, threshold=-1;
    bool onAudio=false, positioned=false, flagged=false, startsRun=false;
    bool Elevated() const { return threshold>0 && span>=threshold; }
};

// A Q read names a host interval. The two READ SUB-CHANNEL positions
// describe drive state around the command, never a servo sample address.
struct Window {
    std::uint32_t start=0, sectors=0, qMatches=0, firstQ=0, lastQ=0;
    std::uint32_t before=0, after=0, elapsedMs=0;
    Byte beforeTrack=0, afterTrack=0;
    Reply reply{};
    Signal6C signal;
    std::vector<SpanPoint> points;
    bool ForwardMotion() const {
        // The first span ends just before the longer FE/TE measurement.
        return !points.empty() && points.front().onAudio &&
            points.front().after>=before && after>points.front().after;
    }
    bool Boundary(std::uint32_t end) const {
        return afterTrack==0xaa || after>end;
    }
};

// Short route 23/22 readings have a different scale from DF 08 02.
// Each visit must fit between the same two whole-second boundaries.
enum Monitor : unsigned { FocusSpan, TrackingSpan, SignalSpan, SignalLevel, MonitorCount };
inline constexpr unsigned Visits=3;
struct MonitorSample {
    int value=-1;
    std::uint32_t before=0, after=0;
};

// One nominal audio second, corrected for the iHAS124 F's +6 stereo
// frame offset. Keep only the longest run of exact two-channel zeros.
struct SilenceWindow {
    static constexpr unsigned perSector=588, perSecond=75*perSector, shift=6;
    unsigned paired=0, run=0, start=0, longest=0;
    void Add(unsigned sector,Bytes pcm) {
        // A hole must not splice two short runs into apparent silence.
        if (sector!=paired || sector>75 || pcm.size()!=4*perSector) return;
        ++paired;
        const auto end=sector==75 ? shift : perSector;
        for (unsigned i=sector ? 0 : shift;i<end;++i) {
            const auto* sample=pcm.data()+4*i;
            if (sample[0] || sample[1] || sample[2] || sample[3]) run=0;
            else if (++run>longest) {
                longest=run;
                start=sector*perSector+i+1-shift-run;
            }
        }
    }
};
struct RescanSecond {
    std::uint32_t lba=0;
    bool flagged=false;
    std::array<std::array<MonitorSample,Visits>,MonitorCount> channels{};
    SilenceWindow silence;
};
struct Rescan {
    std::vector<RescanSecond> seconds;
};

struct Sweep {
    std::vector<std::pair<std::uint32_t,std::uint32_t>> ranges;
    std::vector<Window> windows;
    std::uint32_t covered=0, total=0;
    bool requestRescan=false;
    std::vector<Rescan> rescans;
    std::string rescanNote;
};

// Include eight whole seconds of context on each side. Merge overlapping
// padding, including two adjacent flags on opposite sides of a pregap.
inline void PlanRescans(Sweep& sweep) {
    sweep.rescans.clear();
    const auto seconds=sweep.total/75;
    if (!seconds) return;
    std::vector<bool> flags(seconds);
    for (const auto& row:sweep.windows) for (const auto& p:row.points) {
        if (!p.flagged) continue;
        for (auto i=p.start/75;i<seconds && i*75<p.start+p.sectors;++i) flags[i]=true;
        if (p.start+p.sectors>seconds*75)
            sweep.rescanNote="Trailing partial second excluded from rescans.";
    }
    for (std::uint32_t i=0;i<seconds;++i) {
        if (!flags[i]) continue;
        auto first=i>8 ? i-8 : 0;
        auto end=(std::min)(i+9,seconds);
        if (sweep.rescans.empty() || sweep.rescans.back().seconds.back().lba+75<first*75)
            sweep.rescans.emplace_back();
        auto& group=sweep.rescans.back().seconds;
        if (!group.empty()) first=group.back().lba/75+1;
        for (auto j=first;j<end;++j) group.push_back({j*75,flags[j]});
    }
}

// Experimental screen for sustained, local changes. Q failures are
// reported separately and never enter the span calculation.
inline void AnalyzeSpans(Sweep& sweep) {
    auto median=[](std::vector<int>& v) {
        std::sort(v.begin(),v.end());
        return (v[(v.size()-1)/2]+v[v.size()/2]+1)/2;
    };
    auto comparable=[](const SpanPoint& p,const SpanPoint& q) {
        if (!q.positioned || q.track!=p.track) return false;
        for (size_t k=0;k<p.gains.size();++k) {
            const auto lo=(std::min)(p.gains[k],q.gains[k]);
            if (50*((std::max)(p.gains[k],q.gains[k])-lo)>lo) return false;
        }
        return true;
    };
    std::vector<SpanPoint*> group;
    size_t window=0;
    for (const auto& range:sweep.ranges) {
        group.clear();
        while (window<sweep.windows.size() && sweep.windows[window].start<=range.second) {
            for (auto& p:sweep.windows[window].points) {
                p.baseline=p.threshold=-1;
                p.flagged=p.startsRun=false;
                group.push_back(&p);
            }
            ++window;
        }
        size_t left=0,run=0;
        std::vector<int> neighbors;
        for (size_t i=0;i<group.size();++i) {
            auto& p=*group[i];
            if (!p.positioned) { run=0; continue; }
            while (group[left]->start+6000<p.start) ++left;
            neighbors.clear();
            for (size_t j=left;j<group.size() && group[j]->start<=p.start+6000;++j)
                if (j!=i && comparable(p,*group[j])) neighbors.push_back(group[j]->span);
            if (neighbors.size()<12) { run=0; continue; }
            p.baseline=median(neighbors);
            if (!p.baseline) { run=0; continue; }
            for (auto& value:neighbors) value=value>p.baseline ? value-p.baseline : p.baseline-value;
            const int mad=median(neighbors);
            p.threshold=(std::max)((7*p.baseline+3)/4,p.baseline+4*mad);
            if (!p.Elevated()) { run=0; continue; }
            if (run && (group[i-1]->start+group[i-1]->sectors!=p.start ||
                        !comparable(p,*group[i-1]))) run=0;
            if (++run==3) {
                group[i-2]->startsRun=true;
                group[i-2]->flagged=group[i-1]->flagged=true;
            }
            p.flagged=run>=3;
        }
    }
}

struct Snapshot {
    std::string firmware;
    std::optional<Reply> reply;
    std::string detail;
    bool temporaryMode=false;
    bool cleanupFailed=false;

    std::string RawHex() const { return reply ? reply->RawHex() : std::string{}; }

    std::string Describe() const {
        if (!reply) return "Servo snapshot unavailable. "+detail;
        return "iHAS124 F "+firmware+" servo snapshot (unpositioned)\n"
            "  0x75 (likely tracking) = "+std::to_string(reply->reading.s75)+
            "    0x24 (likely focus) = "+std::to_string(reply->reading.s24)+
            "\n  DF 08 02 raw "+RawHex()+"   First two bytes matched a new drive trace record.\n"
            "  Units and signal age unknown. No disc quality or hardware failure verdict.";
    }
};

[[nodiscard]] inline std::optional<Reply> DecodeKnownDf0802(Bytes b) {
    if (b.size()!=4) return std::nullopt;
    return Reply{{b[0],b[1]}, {b[2],b[3]}};
}

// CL99 11:6A66 checks configuration byte 0114. FF skips a path that
// could change the drive's settings. Require the intact LT mirror.
inline bool CanRead(Bytes config) {
    if (config.size()!=8192 || config[0]!=0x4c || config[1]!=0x54 ||
        config[8190]!=0x4c || config[8191]!=0x54 || config[0x114]!=0xff)
        return false;
    unsigned sum=0;
    for (auto b : config.first(8188)) sum+=b;
    return (sum&0xffffu)==config[8188]*256u+config[8189];
}

// Compare only the known 25-pair trace record in the controller's ring.
// Records are word aligned and can straddle its end. A pre-existing copy
// at the same offset provides no evidence about this command.
inline bool NewTraceMatches(Bytes before, Bytes after, Reading25 r) {
    if (before.size()!=16384 || after.size()!=before.size()) return false;
    const std::array<Byte,8> record{0xaf,0xf2,0x77,1,0x0c,0,r.s75,r.s24};
    for (size_t i=0;i<after.size();i+=2) {
        if (after[i]!=record.front()) continue;
        bool changed=false;
        size_t j=0;
        for (;j<record.size();++j) {
            const auto at=(i+j)%after.size();
            if (after[at]!=record[j]) break;
            changed|=before[at]!=after[at];
        }
        if (j==record.size() && changed) return true;
    }
    return false;
}
} // namespace Cl99Servo
