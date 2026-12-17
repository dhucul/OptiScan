#pragma once
#include "DiagnosticHistory.h"
#include "DiscRotReadConsistency.h"
#include "ScanTelemetry.h"
#include "ScsiTypes.h"
#include "BurnFidelity.h"
#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <set>

namespace Diagnostics {
using PCM = std::array<BYTE,AUDIO_SECTOR_SIZE>;
using Ranges = DiscRot::AudioRanges;

// Active capability detection already selected a transport. Probe explicitly
// only if detection skipped its media-dependent tests.
template<class Drive,class Caps>
C2Mode DiagnosticC2Mode(Drive& drive,const Caps& caps) {
    const bool supported=caps.activeCDReadProbesPerformed ?
        caps.supportsC2ErrorReporting : drive.CheckC2Support();
    return supported ? drive.ActiveC2Mode() : C2Mode::NotSupported;
}

inline std::string ReadMethod(C2Mode mode) {
    switch (mode) {
    case C2Mode::ErrorBlock: return "READ-CD-C2 MMC ErrorBlock";
    case C2Mode::ErrorPointers: return "READ-CD-C2 MMC ErrorPointers";
    case C2Mode::PlextorD8: return "Plextor D8 C2";
    default: return "audio-only";
    }
}

inline bool InAudio(const Ranges& ranges,DWORD at) {
    for (const auto& [lo,hi]:ranges) if (at>=lo && at<=hi) return true;
    return false;
}
inline unsigned Region(DWORD at,const Ranges& ranges) {
    const auto span=ranges.back().second-ranges.front().first;
    const double x=span ? double(at-ranges.front().first)/span : 0;
    return x<0.33 ? 0 : x<0.66 ? 1 : 2;
}
inline const char* RegionName(unsigned zone) {
    return zone==0 ? "inner" : zone==1 ? "middle" : "outer";
}
template<class Disc>
int TrackAt(const Disc& disc,DWORD at) {
    for (const auto& t:disc.tracks)
        if (t.isAudio && (t.trackNumber==1 || at>=t.pregapLBA) && at<=t.endLBA)
            return t.trackNumber;
    return 0;
}
inline DWORD AudioAt(const Ranges& ranges,DWORD ordinal) {
    for (const auto& [lo,hi]:ranges) {
        if (ordinal<=hi-lo) return lo+ordinal;
        ordinal-=hi-lo+1;
    }
    return MAXDWORD;
}
inline DWORD SectorCount(const Ranges& ranges) {
    DWORD total=0;
    for (const auto& [lo,hi]:ranges) total+=hi-lo+1;
    return total;
}
// Nominal CD geometry, matching the fallback in the Pioneer radial check.
// r^2 grows with recorded length. LBA is physical, including any data gaps.
// Pitch in micrometres times velocity in m/s gives square mm per second.
inline constexpr double kBalanceRadiusSquaredPerSector=1.6*1.2/(75.0*3.141592653589793);
inline double BalanceRadius(double lba,double velocity=1.2) {
    return std::sqrt(25.0*25.0+kBalanceRadiusSquaredPerSector*lba*(velocity/1.2));
}
inline unsigned BalanceRegion(DWORD at,const Ranges& ranges) {
    const double inner=BalanceRadius(ranges.front().first);
    const double span=BalanceRadius(ranges.back().second)-inner;
    const double offset=BalanceRadius(at)-inner;
    return span<=0 || 3*offset<span ? 0 : 3*offset<2*span ? 1 : 2;
}

// Space the samples by playable radial distance. Skip data extents without
// collapsing their contribution to the physical radius of later audio.
inline std::vector<DWORD> BalanceGrid(const Ranges& ranges,DWORD count=50,bool midpoints=false) {
    const DWORD n=SectorCount(ranges);
    if (count<2 || !n) return {};
    count=std::min(count,n);
    std::vector<DWORD> grid;
    grid.reserve(count);
    double width=0;
    for (const auto& [lo,hi]:ranges) width+=BalanceRadius(double(hi)+1)-BalanceRadius(lo);
    DWORD next=0;
    for (DWORD i=0;i<count;++i) {
        const double fraction=midpoints ? (i+0.5)/count : count==1 ? 0.0 : double(i)/(count-1);
        double distance=width*fraction;
        DWORD ordinal=0;
        for (const auto& [lo,hi]:ranges) {
            const double start=BalanceRadius(lo);
            const double length=BalanceRadius(double(hi)+1)-start;
            if (distance<length) {
                const double r=start+distance;
                const double offset=(r*r-start*start)/kBalanceRadiusSquaredPerSector;
                ordinal+=static_cast<DWORD>(std::clamp(offset,0.0,double(hi-lo)));
                break;
            }
            distance-=length;
            ordinal+=hi-lo+1;
        }
        // Rounding must never repeat an address or exhaust a tiny extent.
        ordinal=std::clamp(ordinal,next,n-(count-i));
        grid.push_back(AudioAt(ranges,ordinal));
        next=ordinal+1;
    }
    return grid;
}
inline std::optional<DWORD> Approach(DWORD at,const Ranges& ranges) {
    for (const auto& [lo,hi]:ranges) if (at>=lo && at<=hi) {
        if (at-lo>=150) return at-150;
        if (hi-at>=150) return at+150;
    }
    return {};
}
inline void AddWindow(std::set<DWORD>& targets,DWORD at,DWORD radius,const Ranges& ranges) {
    for (const auto& [lo,hi]:ranges) if (at>=lo && at<=hi) {
        const DWORD end=at+(std::min)(hi-at,radius);
        for (DWORD p=at-(std::min)(at-lo,radius);; ++p) {
            targets.insert(p);
            if (p==end) break;
        }
        break;
    }
}
inline std::uint64_t HashBytes(const BYTE* bytes,size_t count,
    std::uint64_t hash=14695981039346656037ULL) {
    for (size_t i=0;i<count;++i) { hash^=bytes[i]; hash*=1099511628211ULL; }
    return hash;
}
enum class FingerprintStatus { Insufficient, Cancelled, Failed, Different, Silent, Identified };
struct FingerprintResult {
    FingerprintStatus status=FingerprintStatus::Insufficient;
    DWORD at=0;
    bool ReadProblem() const {
        return status==FingerprintStatus::Failed || status==FingerprintStatus::Different;
    }
};

// Identify sampled audio in addition to the layout. An unreadable sample,
// differing pair or silent-only disc disables automatic history matching.
template<class Read,class Stop>
std::string Fingerprint(const Ranges& ranges,Read read,Stop stop,FingerprintResult* result=nullptr) {
    FingerprintResult local;
    auto& info=result ? *result : local;
    info={};
    const DWORD total=SectorCount(ranges);
    if (total<12) return {};
    std::uint64_t hash=14695981039346656037ULL;
    int active=0;
    for (int i=0;i<12;++i) {
        const auto at=AudioAt(ranges,DWORD(std::uint64_t(total)*(2*i+1)/24));
        PCM a{},b{};
        info.at=at;
        for (auto* bytes:{a.data(),b.data()}) {
            if (stop()) {info.status=FingerprintStatus::Cancelled;return {};}
            if (!read(at,bytes)) {info.status=FingerprintStatus::Failed;return {};}
        }
        if (a!=b) {info.status=FingerprintStatus::Different;return {};}
        if (std::any_of(a.begin(),a.end(),[](BYTE v){return v!=0;})) ++active;
        hash=HashBytes(a.data(),a.size(),hash);
    }
    if (active<3) {info.status=FingerprintStatus::Silent;return {};}
    info.status=FingerprintStatus::Identified;
    std::ostringstream out; out<<std::hex<<hash;
    return out.str();
}
template<class Drive,class Caps,class Stop>
void Identify(History& h,Drive& drive,const Caps& caps,const Ranges& ranges,Stop stop,
              FingerprintResult* result=nullptr,std::map<DWORD,PCM>* rawAudio=nullptr) {
    h.coverage=SectorCount(ranges);
    // The TOC alone does not encode the exact audio extents used by the scan.
    for (auto [first,last]:ranges)
        h.layout+=" "+std::to_string(first)+"-"+std::to_string(last);
    if (!caps.model.empty() && !caps.firmware.empty())
        h.drive=caps.vendor+" "+caps.model+" firmware "+caps.firmware+" "+caps.serialNumber;
    h.fingerprint=Fingerprint(ranges,[&](DWORD at,BYTE* b) {
        if (!drive.ReadSectorAudioOnly(at,b)) return false;
        if (rawAudio) {
            auto [entry,first]=rawAudio->try_emplace(at);
            if (first) std::copy_n(b,entry->second.size(),entry->second.begin());
        }
        return true;
    },stop,result);
}

struct Vote {
    PCM first{},second{};
    int reads=0,firstVotes=0,secondVotes=0;
    bool independent=true;
    void Record(const PCM& audio,bool evicted) {
        ++reads;
        independent &= evicted;
        if (!firstVotes) first=audio;
        if (first==audio) ++firstVotes;
        else {
            if (!secondVotes) second=audio;
            if (second==audio) ++secondVotes;
        }
    }
    bool Differs() const {return reads>firstVotes;}
    bool Consensus() const {return independent && (firstVotes>=2 || secondVotes>=2);}
};

// The menu starts at the lowest honored speed. Prefer the next two
// distinct reported settings. Every pass still requires fresh readbacks.
inline std::array<int,3> FollowUpSpeeds(int requested,const std::vector<int>& reportedKB) {
    std::set<int> known;
    for (int kb:reportedKB) {
        if (kb<=0 || kb>=CD_SPEED_MAX) continue;
        const int x=(kb+CD_SPEED_1X/2)/CD_SPEED_1X;
        if (x>0) known.insert(x);
    }
    std::array<int,3> passes{requested,requested,requested};
    size_t next=1;
    for (int x:known)
        if (x>requested && next<passes.size()) passes[next++]=x;
    // Other callers may have started above the floor.
    for (auto i=known.rbegin();i!=known.rend() && next<passes.size();++i)
        if (*i<requested) passes[next++]=*i;
    if (known.empty()) {
        // Without a speed table, try modest increases and let the drive
        // confirm them. A clamped single-speed run remains inconclusive.
        for (int x:{4,8,12,16,20,24,32,40,48,52})
            if (x>requested && next<passes.size()) passes[next++]=x;
    }
    return passes;
}
inline bool RawQValid(const BurnFidelity::PW& pw,DWORD at) {
    const auto q=BurnFidelity::Extract(pw);
    if (!BurnFidelity::Valid(q)) return false;
    if ((q[0]&15)!=1)
        return PregapCrc::DecodeQMetadata(q).has_value() && q[9]==BinToBcd(BYTE(at%75));
    const DWORD frames=at+150;
    return !(q[0]&0x40) && !q[6] && q[7]==BinToBcd(BYTE(frames/4500)) &&
        q[8]==BinToBcd(BYTE(frames/75%60)) && q[9]==BinToBcd(BYTE(frames%75));
}
}
