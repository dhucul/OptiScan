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
// Blank CD-R/RW positions are pregroove addresses, independent of audio Q.
struct BlankSample {
    std::uint32_t target, before, after;
    Reply reply;
};
struct BlankSweep {
    bool rewritable=false;
    std::uint32_t sectors=0;
    std::vector<BlankSample> rows;

    // Space observations about one disc minute apart. Leave room for
    // the moving measurement at the outer edge and avoid the lead-in.
    static constexpr unsigned first=375, margin=4500;
    unsigned Count() const { return (sectors+4499)/4500; }
    unsigned Target(unsigned index) const {
        return first+(sectors-margin-first)*index/(Count()-1);
    }
};

// DF 02 09 returns absolute BCD MSF. Only the first three bytes
// represent the position. The remainder can contain previous DMA data.
inline std::optional<std::uint32_t> BlankPosition(Bytes packet) {
    if (packet.size()!=128) return {};
    unsigned time[3]{};
    for (unsigned i=0;i<3;++i) {
        if ((packet[i]>>4)>9 || (packet[i]&15)>9) return {};
        time[i]=10*(packet[i]>>4)+(packet[i]&15);
    }
    const unsigned frames=(time[0]*60+time[1])*75+time[2];
    if (time[1]>=60 || time[2]>=75 || frames<150) return {};
    return frames-150;
}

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
// Separate the servo observation from both audio verification and Q metadata.
// Each bit identifies a pass, so a lone spike cannot vote more than once.
struct OpticalCheck {
    unsigned usable=0, high=0;
    std::array<double,Visits> localReference{};
    bool repeated=false;
    unsigned qVisits=0;
    std::array<Byte,75> qFailures{};

    static bool Two(unsigned mask) { return (mask & (mask-1))!=0; }
    char Mark() const {
        if (repeated) return 'D';
        if (!Two(usable)) return '?';
        return Two(high) ? '+' : '.';
    }
    int RepeatedQ() const {
        if (qVisits!=Visits) return -1;
        return int(std::count(qFailures.begin(),qFailures.end(),Byte(Visits)));
    }
};
struct RescanSecond {
    std::uint32_t lba=0;
    bool flagged=false;
    std::array<std::array<MonitorSample,Visits>,MonitorCount> channels{};
    SilenceWindow silence;
    OpticalCheck optical;
    char rawMark=' '; // Confirmed raw Q/R-W sites per second. Blank outside a warning.
    char matchMark=' '; // Exact cross-menu sites. Only shared event seconds get a digit.
};
struct RawSite {
    std::uint32_t lba=0;
    Byte slot=0, secondSlot=96, passes=0; // 96 means a single-symbol discrepancy.
};
struct RotationPattern {
    double sectorsPerTurn=0;
    std::vector<RawSite> sites;
};
struct RotationCheck {
    unsigned planned=0, checked=0;
    std::vector<RotationPattern> patterns;
    std::string note;
};
struct RawSecond {
    std::uint32_t lba=0;
    unsigned visits=0, badQ=0;
    bool control=false;
    std::vector<RawSite> sites;
};
struct RawCheck {
    std::uint32_t first=0, end=0; // LBA, exclusive end
    std::vector<RawSecond> rows;
    unsigned sites=0, corroborated=0, controlSites=0, controls=0;
    std::string verdict="unavailable", note;
    std::string comparison; // Extra evidence for the report, never a change to the verdict.
};
struct Rescan {
    std::vector<RescanSecond> seconds;
    std::array<double,Visits> spanReference{};
    std::vector<RawCheck> raw;
};

inline void WriteOptical(std::ostream& file,const RescanSecond& sec) {
    const auto& o=sec.optical;
    file << "# optical=" << sec.lba << ' ' << o.Mark() << ' ' << o.usable << ' ' << o.high
         << ' ' << o.qVisits << ' ' << o.RepeatedQ();
    if (o.qVisits==Visits)
        for (size_t i=0;i<o.qFailures.size();++i)
            if (o.qFailures[i]==Visits) file << ' ' << sec.lba+i;
    file << '\n';
}

inline double Median(std::vector<double> v) {
    if (v.empty()) return -1;
    std::sort(v.begin(),v.end());
    return (v[(v.size()-1)/2]+v[v.size()/2])/2;
}

// Reuse the reference buffer for absolute deviations.
inline std::pair<double,double> OpticalThreshold(std::vector<double>& reference) {
    const double baseline=reference.size()>=4 ? Median(reference) : 0;
    if (baseline<=0) return {};
    for (double& v:reference) v=v>baseline ? v-baseline : baseline-v;
    return {baseline,(std::max)(1.75*baseline,baseline+4*Median(reference))};
}

// Menu 31 compares against nearby spans from the same pass, independently
// of jitter. Menu 33 retains its unflagged reference for each targeted area.
inline void AnalyzeOptical(Rescan& group,bool discWide=false) {
    auto& seconds=group.seconds;
    group.spanReference={};
    for (auto& s:seconds) {
        s.optical.usable=s.optical.high=0;
        s.optical.localReference={};
        s.optical.repeated=false;
    }
    for (unsigned pass=0;pass<Visits;++pass) {
        auto span=[pass](const RescanSecond& s) {
            const auto& v=s.channels[SignalSpan][pass];
            return v.before>=s.lba && v.before<v.after && v.after<s.lba+75 &&
                   v.value<=1023 ? v.value : -1;
        };
        std::vector<double> reference;
        double baseline=0,threshold=0;
        for (size_t i=0;i<seconds.size();++i) {
            if (discWide || !i) {
                reference.clear();
                const auto first=discWide && i>16 ? i-16 : 0;
                const auto end=discWide ? (std::min)(i+17,seconds.size()) : seconds.size();
                for (auto j=first;j<end;++j)
                    if ((discWide ? j!=i : !seconds[j].flagged) && span(seconds[j])>=0)
                        reference.push_back(span(seconds[j]));
                const auto limits=OpticalThreshold(reference);
                baseline=limits.first;
                threshold=limits.second;
                if (!discWide) group.spanReference[pass]=baseline;
            }
            if (baseline<=0) continue;
            auto& s=seconds[i];
            const int value=span(s);
            if (value<0) continue;
            s.optical.localReference[pass]=baseline;
            s.optical.usable|=1u<<pass;
            if (value>=threshold) s.optical.high|=1u<<pass;
        }
        if (!discWide) continue;
        // A long rise can dominate the centered median. At a step, keep the
        // preceding reference fixed until the rise ends. Sweep both ways so
        // a run touching either disc edge has a reference on the other side.
        auto sustained=[&](auto begin,auto end) {
            auto adjacent=[](const auto& a,const auto& b) {
                return a.lba+75==b.lba || b.lba+75==a.lba;
            };
            for (auto it=begin;it!=end;++it) {
                if (it==begin || span(*it)<=span(it[-1])) continue;
                reference.clear();
                for (auto prev=it;prev!=begin && reference.size()<16;--prev) {
                    const int value=span(prev[-1]);
                    if (value<0 || !adjacent(prev[-1],*prev)) break;
                    reference.push_back(value);
                }
                const auto [base,limit]=OpticalThreshold(reference);
                if (base<=0 || span(it[-1])>=limit || span(*it)<limit) continue;
                auto stop=it+1;
                while (stop!=end && adjacent(stop[-1],*stop) && span(*stop)>=limit) ++stop;
                if (stop-it<3) continue;
                for (auto pos=it;pos!=stop;++pos) {
                    auto& o=pos->optical;
                    const unsigned bit=1u<<pass;
                    if ((o.usable&bit) && !(o.high&bit)) {
                        o.localReference[pass]=base;
                        o.high|=bit;
                    }
                }
                it=stop-1;
            }
        };
        sustained(seconds.begin(),seconds.end());
        sustained(seconds.rbegin(),seconds.rend());
    }
    // The same two or more passes must be high across three consecutive
    // seconds. Keep the warning in the margins if the run reaches a flag.
    for (size_t i=2;i<seconds.size();++i) {
        auto& a=seconds[i-2]; auto& b=seconds[i-1]; auto& c=seconds[i];
        if (a.lba+75==b.lba && b.lba+75==c.lba &&
            OpticalCheck::Two(a.optical.high & b.optical.high & c.optical.high))
            a.optical.repeated=b.optical.repeated=c.optical.repeated=true;
    }
    if (discWide) return;
    for (size_t i=0;i<seconds.size();) {
        if (!seconds[i].optical.repeated) { ++i; continue; }
        const auto first=i;
        bool flagged=false;
        do {
            flagged|=seconds[i++].flagged;
        } while (i<seconds.size() && seconds[i].optical.repeated && seconds[i-1].lba+75==seconds[i].lba);
        if (!flagged) for (auto j=first;j<i;++j) seconds[j].optical.repeated=false;
    }
}

struct Sweep {
    std::vector<std::pair<std::uint32_t,std::uint32_t>> ranges;
    std::vector<Window> windows;
    std::uint32_t covered=0, total=0;
    bool requestRescan=false;
    // Menu 31 requests every whole second, even without jitter peaks.
    bool fullOptical=false;
    std::vector<std::uint32_t> jitterPeaks;
    RotationCheck rotation;
    std::uint32_t rawRetries=0, formattedQRetries=0, positionRetries=0;
    std::vector<Rescan> rescans;
    std::string rescanNote;
};

// Merge overlapping context, including flags on opposite sides of a pregap.
inline void PlanSeconds(Sweep& sweep,const std::vector<bool>& flags,std::uint32_t padding) {
    sweep.rescans.clear();
    const auto seconds=std::uint32_t(flags.size());
    for (std::uint32_t i=0;i<seconds;++i) {
        if (!flags[i]) continue;
        auto first=i>padding ? i-padding : 0;
        auto end=(std::min)(i+padding+1,seconds);
        if (sweep.rescans.empty() || sweep.rescans.back().seconds.back().lba+75<first*75)
            sweep.rescans.emplace_back();
        auto& group=sweep.rescans.back().seconds;
        if (!group.empty()) first=group.back().lba/75+1;
        for (auto j=first;j<end;++j) group.push_back({j*75,flags[j]});
    }
}

inline void PlanRescans(Sweep& sweep) {
    const auto seconds=sweep.total/75;
    std::vector<bool> flags(seconds);
    for (const auto& row:sweep.windows) for (const auto& p:row.points) {
        if (!p.flagged) continue;
        for (auto i=p.start/75;i<seconds && i*75<p.start+p.sectors;++i) flags[i]=true;
        if (p.start+p.sectors>seconds*75)
            sweep.rescanNote="Trailing partial second excluded from rescans.";
    }
    PlanSeconds(sweep,flags,8);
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
    bool rawInterrupted=false;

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
