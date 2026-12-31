#define NOMINMAX
#include "SubchannelTimeline.h"
#include <algorithm>
#include <iomanip>
#include <ostream>

namespace SubchannelTimeline {
void LogPacket(std::ostream& log, DWORD at, const char* label, const std::optional<Q>& packet) {
    log << "LBA " << at << ' ' << label;
    if (!packet) {
        log << " | raw read failed\n";
        return;
    }
    const auto& q = *packet;
    log << " Q=" << std::hex << std::setfill('0');
    for (BYTE b : q) log << std::setw(2) << unsigned(b);
    log << " stored=" << std::setw(4) << ((q[10] << 8) | q[11])
        << " calculated=" << std::setw(4) << (SubchannelCRC16(q.data(),10) ^ 0xffff)
        << std::dec << std::setfill(' ') << (BurnFidelity::Valid(q) ? " CRC valid" : " CRC mismatch") << '\n';
}

DWORD Edge(const TrackInfo& t) { return t.qIndexes ? t.qIndexes->index00LBA : t.pregapLBA; }
DWORD Start(const TrackInfo& t) {
    return t.qIndexes ? t.qIndexes->index01LBA : t.index01LBA ? t.index01LBA : t.startLBA;
}

bool NearBoundary(const TrackInfo& t, DWORD at) {
    auto within = [&](DWORD boundary) { return std::max(at,boundary) - std::min(at,boundary) < 75; };
    return within(Edge(t)) || within(Start(t)) || within(t.endLBA);
}

int Frames(const BYTE* p) {
    for (int i=0;i<3;++i) if (p[i]>0x99 || (p[i]&15)>9) return -1;
    if (p[1]>=0x60 || p[2]>=0x75) return -1;
    return BcdToBin(p[0])*4500 + BcdToBin(p[1])*75 + BcdToBin(p[2]);
}

// A TOC extent can contain the tail of the previous track when a
// confirmed Q boundary falls after the TOC start.
size_t PhysicalTrack(const DiscInfo& layout, size_t extent, DWORD at) {
    const auto& t=layout.tracks[extent];
    if (at<Edge(t) && extent && layout.tracks[extent-1].session==t.session &&
        layout.tracks[extent-1].isAudio) return extent-1;
    return extent;
}

// Checks that require only this packet and its requested address. The data
// control bit is invalid on audio tracks for metadata as well as positions.
unsigned PacketFaults(DWORD at, const Q& q) {
    if (!BurnFidelity::Valid(q)) return BadCrc;
    if ((q[0]&15)!=1) {
        if ((q[0]&0x40) || !PregapCrc::DecodeQMetadata(q)) return Invalid;
        return q[9]==BinToBcd(BYTE(at%75)) ? 0u : Absolute;
    }
    unsigned faults=0;
    if (q[6] || (q[0]&0x40)) faults|=Invalid;
    if (Frames(q.data()+7)!=int(at)+150) faults|=Absolute;
    if (q[2]>0x99 || (q[2]&15)>9) faults|=Index|Invalid;
    return faults;
}

namespace {
struct Gap {
    size_t first, program;
    bool frozen;
};

// Use only the initial packets, including both transitions. An address hole,
// disagreement or invalid CRC cannot provide evidence for a new boundary.
std::optional<Gap> ConfirmGap(const TrackInfo& track,int previous,DWORD start,
    const std::vector<Reading>& readings,const std::vector<ScanSector>& samples) {
    const auto it=std::lower_bound(readings.begin(),readings.end(),start,
        [](const Reading& r,DWORD at){return r.at<at;});
    const size_t program=it-readings.begin();
    if (program<3 || program+2>=samples.size()) return {};
    auto usable=[&](size_t i,DWORD at) {
        const auto& s=samples[i];
        return readings[i].at==at && !s.omitted && !(readings[i].faults&(ReadFailed|Unstable)) &&
            !PacketFaults(at,s.packet);
    };
    const BYTE number=BinToBcd(BYTE(track.trackNumber));
    for (unsigned n=0;n<3;++n) {
        const auto& q=samples[program+n].packet;
        if (!usable(program+n,start+n) || (q[0]&15)!=1 || q[1]!=number || q[2]!=1 ||
            Frames(q.data()+3)!=int(n)) return {};
    }
    BurnFidelity::PregapCountdown clock;
    unsigned count=0;
    bool allZero=true;
    size_t first=program;
    for (size_t i=program;i>0;) {
        --i;
        const DWORD at=readings[i].at;
        const auto& q=samples[i].packet;
        if (at+1!=readings[i+1].at || !usable(i,at)) return {};
        if ((q[0]&15)!=1) {
            if (i+1==program) return {}; // No direct final INDEX 00.
            continue;
        }
        if (q[1]!=number) {
            if (q[1]!=BinToBcd(BYTE(previous)) || !q[2] || Frames(q.data()+3)<0 ||
                first!=i+1 || count<2) return {};
            const DWORD edge=readings[first].at;
            const bool frozen=BurnFidelity::FrozenCountdown(edge,track.startLBA,count,allZero,true);
            if (!frozen && !clock.Fits(edge,Frames(samples[first].packet.data()+3),start)) return {};
            return Gap{first,program,frozen};
        }
        if (q[2]) return {};
        const int remaining=Frames(q.data()+3);
        clock.Observe(at,remaining);
        allZero&=remaining==0;
        first=i;
        ++count;
    }
    return {};
}

bool AudioPair(const TrackInfo& prev,const TrackInfo& t) {
    return prev.isAudio && t.isAudio && prev.session==t.session && prev.endLBA+1==t.pregapLBA;
}

void MarkFrozen(const Gap& gap,std::vector<Reading>& readings,std::vector<ScanSector>& samples) {
    for (auto i=gap.first;i<gap.program;++i) {
        auto& r=readings[i];
        r.frozen=true;
        if (r.faults==Countdown) {
            r.faults=0;
            samples[i].retry=false;
        }
    }
}
}

std::optional<DWORD> ProgramStart(std::vector<DWORD>& votes);

void ResolveCopyPregaps(DiscInfo& layout,std::vector<Reading>& readings,
    const std::vector<ScanSector>& samples) {
    for (size_t i=1;i<layout.tracks.size();++i) {
        auto& t=layout.tracks[i];
        auto& prev=layout.tracks[i-1];
        if (!t.pregapUnresolved || t.qIndexes || !AudioPair(prev,t)) continue;
        // The TOC split is provisional. Require a complete countdown and
        // a running program on each side before attributing it to track i.
        const auto split=std::lower_bound(readings.begin(),readings.end(),t.pregapLBA,
            [](const Reading& r,DWORD at){return r.at<at;});
        if (split==readings.end() || split->at!=t.pregapLBA || split->owner!=i) continue;
        std::vector<DWORD> starts;
        for (auto pos=split;pos!=readings.end() && pos->at<=t.endLBA;++pos) {
            const auto& q=samples[pos-readings.begin()].packet;
            if ((q[0]&15)!=1 || !q[2] || q[1]!=BinToBcd(BYTE(t.trackNumber)) ||
                PacketFaults(pos->at,q)) continue;
            const int elapsed=Frames(q.data()+3);
            if (elapsed>=0 && elapsed<=int(pos->at)) starts.push_back(pos->at-DWORD(elapsed));
        }
        const auto start=ProgramStart(starts);
        if (!start || !BurnFidelity::PlausibleStart(*start,0,t.startLBA) || *start+2>t.endLBA) continue;
        const auto gap=ConfirmGap(t,prev.trackNumber,*start,readings,samples);
        if (!gap) continue;
        const DWORD edge=readings[gap->first].at;
        if (edge<=Start(prev) || edge<=prev.startLBA ||
            Frames(samples[gap->first-1].packet.data()+3)!=int(edge-1-Start(prev))) continue;
        // The Q transition may fall on either side of the provisional split.
        // Leave physical I/O and manifest offsets tied to the original disc.
        const size_t slot=split-readings.begin();
        for (size_t j=gap->first;j<slot;++j) readings[j].owner=i;
        for (size_t j=slot;j<gap->first;++j) readings[j].owner=i-1;
        t.qIndexes=QTrackIndexes{edge,*start};
        t.pregapLBA=std::min(t.pregapLBA,edge);
        prev.endLBA=t.pregapLBA-1;
    }
}

void RecognizeFrozenGaps(const DiscInfo& layout,std::vector<Reading>& readings,
    std::vector<ScanSector>& samples) {
    for (size_t i=1;i<layout.tracks.size();++i) {
        const auto& prev=layout.tracks[i-1];
        const auto& t=layout.tracks[i];
        if (!AudioPair(prev,t) || Edge(t)<t.startLBA || Edge(t)>=Start(t)) continue;
        const auto gap=ConfirmGap(t,prev.trackNumber,Start(t),readings,samples);
        if (gap && gap->frozen && readings[gap->first].at==Edge(t) &&
            readings[gap->first].owner==i && readings[gap->program+2].owner==i)
            MarkFrozen(*gap,readings,samples);
    }
}

// Keep the longest nondecreasing sequence. A single high track or index
// must not become the baseline for every later sector.
struct OrderedPositions {
    std::vector<size_t> tails, predecessor;
    explicit OrderedPositions(size_t size) : predecessor(size) {}
    void Add(size_t i, const auto& key) {
        auto next=std::upper_bound(tails.begin(),tails.end(),key(i),
            [&](auto value,size_t slot){return value<key(slot);});
        predecessor[i]=next==tails.begin() ? predecessor.size() : *(next-1);
        if (next==tails.end()) tails.push_back(i);
        else *next=i;
    }
    size_t Last() const { return tails.empty() ? predecessor.size() : tails.back(); }
};

// A discarded packet is a retry target, never a vote for a nearby CRC.
void SetIndexBounds(const DiscInfo& layout,std::vector<Reading>& readings,
    std::vector<ScanSector>& samples,std::ostream* log, bool voteCountdown) {
    OrderedPositions order(samples.size());
    auto index=[&](size_t i){return samples[i].packet[2];};
    for (size_t begin=0;begin<readings.size();) {
        const auto track=readings[begin].owner;
        const auto start=Start(layout.tracks[track]);
        order.tails.clear();
        size_t end=begin;
        int votes[2]{};
        for (;end<readings.size() && readings[end].owner==track;++end) {
            const auto& sample=samples[end];
            const auto& r=readings[end];
            if (sample.omitted || r.faults || r.frozen || (sample.packet[0]&15)!=1) continue;
            if (r.at<start) {
                // Inspect has already restricted the delta to zero or one.
                ++votes[int(start-r.at)-Frames(sample.packet.data()+3)];
                continue;
            }
            order.Add(end,index);
        }
        std::optional<int> convention;
        if (votes[0]!=votes[1]) convention=votes[1]>votes[0] ? 1 : 0;
        size_t anchor=order.Last();
        BYTE high=0x99;
        for (size_t i=end;i>begin;) {
            --i;
            auto& r=readings[i];
            r.maxIndex=high;
            if (r.at<start) {
                r.convention=convention;
                if (voteCountdown && !r.frozen && !r.faults && !samples[i].omitted && (samples[i].packet[0]&15)==1 &&
                    (!convention || int(start-r.at)-Frames(samples[i].packet.data()+3)!=*convention)) {
                    r.faults=Countdown;
                    samples[i].retry=true;
                    if (log) {
                        LogPacket(*log,r.at,"original",samples[i].packet);
                        *log<<"LBA "<<r.at<<" initial | Pregap countdown errors\n";
                    }
                }
                continue;
            }
            if (i==anchor) {
                high=index(i);
                anchor=order.predecessor[i];
            } else if (!samples[i].omitted && !r.faults && (samples[i].packet[0]&15)==1) {
                r.faults=Index;
                samples[i].retry=true;
                if (log) {
                    LogPacket(*log,r.at,"original",samples[i].packet);
                    *log<<"LBA "<<r.at<<" initial | Index progression errors\n";
                }
            }
        }
        BYTE low=1;
        for (size_t i=begin;i<end;++i) {
            auto& r=readings[i];
            r.minIndex=low;
            if (!samples[i].omitted && !r.faults && r.at>=start && (samples[i].packet[0]&15)==1)
                low=index(i);
        }
        begin=end;
    }
}

// An elapsed position gives an independent INDEX 01 estimate (LBA - elapsed).
// A lone outlier cannot move the start, and a tie cannot establish one.
std::optional<DWORD> ProgramStart(std::vector<DWORD>& votes) {
    if (votes.empty()) return {};
    const auto middle=votes.begin()+votes.size()/2;
    std::nth_element(votes.begin(),middle,votes.end());
    if (std::count(votes.begin(),votes.end(),*middle)<=int(votes.size()/2)) return {};
    return *middle;
}

// The SUB covers LBA 0 through lead-out, even for a quick scan. Derive its
// clocks before comparing them to the inserted disc. The disc can identify
// a track with no source clock, but cannot supply that missing clock.
SourceClocks InspectSourceQ(const DiscInfo& layout,SubchannelBurnCheck::Check& check) {
    using SourceQ=SubchannelBurnCheck::Check::SourceQ;
    const DWORD count=DWORD(check.reference.size());
    std::vector<ScanSector> samples(count);
    std::vector<Reading> readings;
    readings.reserve(count);
    SourceClocks clocks{};
    std::array<std::vector<DWORD>,100> votes;
    for (DWORD at=0;at<count;++at) {
        auto& q=samples[at].packet;
        q=BurnFidelity::Extract(check.reference[at]);
        auto& r=readings.emplace_back(Reading{at,0,PacketFaults(at,q)});
        if (r.faults || (q[0]&15)!=1) continue;
        const int elapsed=Frames(q.data()+3);
        if (!q[1] || q[1]>0x99 || (q[1]&15)>9 || elapsed<0 || (q[2] && elapsed>int(at))) {
            r.faults=Invalid;
            continue;
        }
        r.owner=BcdToBin(q[1]);
        if (clocks[r.owner].firstObserved==MAXDWORD) clocks[r.owner].firstObserved=at;
        if (q[2]) votes[r.owner].push_back(at-DWORD(elapsed));
    }
    DiscInfo source;
    source.tracks.resize(votes.size()); // Indexed by the packet's track number.
    std::array<bool,100> known{};
    for (size_t n=1;n<votes.size();++n) {
        const auto start=ProgramStart(votes[n]);
        if (!start) continue;
        auto& t=source.tracks[n];
        t.trackNumber=int(n);
        t.startLBA=*start;
        known[n]=true;
    }
    // The SUB's elapsed positions supply the start, never the disc clock.
    // The CUE/TOC only bounds eligibility for the displaced zero convention.
    for (size_t i=1;i<layout.tracks.size();++i) {
        const auto& t=layout.tracks[i];
        if (!known[t.trackNumber] || !AudioPair(layout.tracks[i-1],t)) continue;
        const auto gap=ConfirmGap(t,layout.tracks[i-1].trackNumber,
            Start(source.tracks[t.trackNumber]),readings,samples);
        if (gap && gap->frozen) MarkFrozen(*gap,readings,samples);
    }
    {
        OrderedPositions order(count);
        for (auto& r:readings) {
            if (!r.owner) continue;
            if (!known[r.owner]) {
                samples[r.at].omitted=true; // No consistent elapsed clock.
                continue;
            }
            Timeline independent;
            r.faults=independent.Inspect(source,r.owner,r.at,samples[r.at].packet,r.frozen);
            if (!r.faults) order.Add(r.at,[&](size_t i){return readings[i].owner;});
        }
        size_t anchor=order.Last();
        for (auto it=readings.rbegin();it!=readings.rend();++it) {
            if (it->at==anchor) anchor=order.predecessor[anchor];
            else if (it->owner && !it->faults && !samples[it->at].omitted) it->faults=Track;
        }
    }
    // Carry the preceding owner across metadata and damaged packets so
    // they cannot split the countdown votes or the index-order check.
    size_t previous=0;
    for (auto& r:readings) {
        if (!r.owner || r.faults || samples[r.at].omitted) r.owner=previous;
        else previous=r.owner;
    }
    SetIndexBounds(source,readings,samples,nullptr,true);
    std::array<unsigned,100> positions{};
    for (const auto& r:readings) {
        const auto& q=samples[r.at].packet;
        if (!r.faults && !samples[r.at].omitted && (q[0]&15)==1) {
            auto& clock=clocks[r.owner];
            if (clock.firstPosition==MAXDWORD) clock.firstPosition=r.at;
            if (q[2]) ++positions[r.owner];
        }
    }
    for (size_t n=1;n<known.size();++n) {
        if (!known[n]) continue;
        const auto start=Start(source.tracks[n]);
        // Only an actual one-sector program can be anchored by one position.
        const bool single=start+1==count || (n<99 && known[n+1] && Start(source.tracks[n+1])==start+1);
        clocks[n].start=start;
        clocks[n].timed=positions[n]>=(single ? 1u : 2u);
    }
    for (const auto& t:layout.tracks) {
        if (clocks[t.trackNumber].timed) continue;
        ++check.result.sourceTracksMissingPositions;
        check.log<<(check.preparedStream ? "Prepared stream track " : "Source track ")
                 <<t.trackNumber<<" has insufficient program Q positions.\n";
    }
    check.sourceQuality.resize(count,SourceQ::Valid);
    size_t extent=0;
    for (const auto& r:readings) {
        while (r.at>layout.tracks[extent].endLBA) ++extent;
        if (r.faults&BadCrc) {
            check.sourceQuality[r.at]=SourceQ::BadCrc;
            ++check.result.sourceCrcErrors;
        } else if (r.faults) {
            check.sourceQuality[r.at]=SourceQ::BadLayout;
            ++check.result.sourceLayoutErrors;
        } else {
            const auto& q=samples[r.at].packet;
            const auto track=(q[0]&15)==1 ? BcdToBin(q[1]) :
                layout.tracks[PhysicalTrack(layout,extent,r.at)].trackNumber;
            if (!clocks[track].timed) check.sourceQuality[r.at]=SourceQ::NoTiming;
        }
    }
    return clocks;
}

}
