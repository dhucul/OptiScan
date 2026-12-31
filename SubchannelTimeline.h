#pragma once
#include "SubchannelBurnCheck.h"

namespace SubchannelTimeline {
using Q = PregapCrc::Packet;
using CopyQRecovery::ScanSector;
void LogPacket(std::ostream&,DWORD,const char*,const std::optional<Q>&);
DWORD Edge(const TrackInfo&);
DWORD Start(const TrackInfo&);
bool NearBoundary(const TrackInfo&,DWORD);
int Frames(const BYTE*);
size_t PhysicalTrack(const DiscInfo&,size_t,DWORD);
unsigned PacketFaults(DWORD,const Q&);
enum Issue : unsigned {
    ReadFailed=1, BadCrc=2, Unstable=4, Invalid=8, Track=16, Absolute=32,
    Elapsed=64, Countdown=128, Index=256, Boundary=512
};
constexpr std::pair<unsigned, const char*> labels[] = {
    {ReadFailed,"Raw read failures"}, {BadCrc,"CRC errors"}, {Unstable,"Boundary read disagreements"},
    {Invalid,"Invalid Q format or control"}, {Track,"Track mismatches"}, {Absolute,"Absolute time errors"},
    {Elapsed,"Elapsed time errors"}, {Countdown,"Pregap countdown errors"},
    {Index,"Index progression errors"}, {Boundary,"Track boundary errors"}
};

// Walk positions in physical order. Never move the TOC or rediscover
// a pregap. Metadata has an absolute frame but no running track clock.
struct Timeline {
    const TrackInfo* owner = nullptr;
    int previousIndex = 0;
    std::optional<int> convention;

    unsigned Inspect(const DiscInfo& layout, size_t extent, DWORD at, const Q& q, bool frozen=false) {
        unsigned faults=PacketFaults(at,q);
        if ((faults&BadCrc) || (q[0]&15)!=1) return faults;
        const auto* t = &layout.tracks[extent];
        if (owner != t) {
            owner=t;
            previousIndex=0;
            convention.reset();
        }
        if (q[1]!=BinToBcd(BYTE(t->trackNumber))) faults |= Track | Boundary;
        if (faults) return faults;
        const DWORD start=Start(*t);
        const int relative=Frames(q.data()+3);
        if (at < Edge(*t) || (at < start) != (q[2]==0) || (at==start && q[2]!=1))
            return Boundary;
        if (at < start) {
            if (frozen) return relative==0 ? 0u : Countdown;
            const int delta=int(start-at)-relative;
            if (relative<0 || (delta!=0 && delta!=1) || (convention && *convention!=delta))
                faults |= Countdown;
            else convention=delta;
        } else {
            if (relative != int(at-start)) faults |= Elapsed;
            if (q[2]<previousIndex) faults |= Index;
            previousIndex=q[2];
        }
        return faults;
    }
};

struct Reading {
    DWORD at;
    size_t owner;
    unsigned faults;
    BYTE minIndex=1, maxIndex=0x99;
    std::optional<int> convention{};
    bool displaced=false, accepted=false, frozen=false;
};

// Refine a private analysis layout only. The actual disc and its sector
// ranges remain the authority for extraction, rereads and publication.
void ResolveCopyPregaps(DiscInfo&,std::vector<Reading>&,const std::vector<ScanSector>&);
void RecognizeFrozenGaps(const DiscInfo&,std::vector<Reading>&,std::vector<ScanSector>&);
void SetIndexBounds(const DiscInfo&,std::vector<Reading>&,std::vector<ScanSector>&,std::ostream*,bool);
struct SourceClock {
    DWORD start=0, firstPosition=MAXDWORD;
    DWORD firstObserved=MAXDWORD;
    bool timed=false;
};
using SourceClocks=std::array<SourceClock,100>;
SourceClocks InspectSourceQ(const DiscInfo&,SubchannelBurnCheck::Check&);
}
