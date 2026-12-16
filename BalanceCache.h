#pragma once
#include "DiscRotReadConsistency.h"

namespace Diagnostics {
// Each run describes a unique piece of audio. Plan the entire preparation
// before moving the pickup, including the guards for the positioning read.
struct BalanceCachePlan {
    struct Run { DWORD start, count; };
    std::vector<Run> runs;
    bool local=true;
    explicit operator bool() const {return !runs.empty();}

    template<class Read,class Stop>
    bool Execute(Read read,Stop stop) const {
        if (runs.empty()) return false;
        std::array<BYTE,24*AUDIO_SECTOR_SIZE> discard{};
        for (auto [at,remaining]:runs) {
            while (remaining) {
                const DWORD count=(std::min)(24UL,remaining);
                if (stop() || !read(at,count,discard.data())) return false;
                remaining-=count;
                at+=count;
            }
        }
        return !stop();
    }
};

// Input ranges are normalized, inclusive audio extents. Never issue a read
// across a data track. A timed sector needs room for an approach 150 away.
inline BalanceCachePlan PlanBalanceCache(DWORD first,DWORD last,
    const DiscRot::AudioRanges& ranges,int bufferKB) {
    if (bufferKB<=0 || last<first) return {};
    const auto need=std::uint64_t(bufferKB)*1024/AUDIO_SECTOR_SIZE+1;
    if (need>MAXDWORD) return {};
    const DWORD required=static_cast<DWORD>(need);
    const auto span=std::find_if(ranges.begin(),ranges.end(),[&](const auto& range) {
        return range.first<=first && last<=range.second;
    });
    if (span==ranges.end()) return {};
    const auto [lo,hi]=*span;
    const DWORD before=first-lo,after=hi-last;
    if(first==last && before<150 && after<150) return {};
    BalanceCachePlan plan;
    if (need+225<=before) {
        plan.runs.push_back({first-225-required,required});
        return plan;
    }
    if (need+225<=after) {
        plan.runs.push_back({last+226,required});
        return plan;
    }

    const DWORD leftGuard=first==last && before>=150 ? 225 : 75;
    const DWORD rightGuard=first==last && before<150 ? 225 : 75;
    const DWORD left=before>leftGuard ? before-leftGuard : 0;
    const DWORD right=after>rightGuard ? after-rightGuard : 0;
    if (std::uint64_t(left)+right>=required) {
        const DWORD takeLeft=right>=required && left<required ? 0 : (std::min)(left,required);
        if (takeLeft) plan.runs.push_back({first-leftGuard-takeLeft,takeLeft});
        if (takeLeft<required) plan.runs.push_back({last+rightGuard+1,required-takeLeft});
        return plan;
    }

    // Clip other extents to the same guards, even across a narrow data gap.
    // Prefer a single nearby run. Combine disjoint runs only if necessary.
    plan.local=false;
    struct Candidate { DWORD distance,available,edge; bool preceding; };
    std::vector<Candidate> candidates;
    for (auto [a,b]:ranges) {
        if (a>b) continue;
        if (first>leftGuard && a<first-leftGuard) {
            const DWORD end=(std::min)(b,first-leftGuard-1);
            candidates.push_back({first-end,end-a+1,end,true});
        }
        if (b>last && b-last>rightGuard) {
            const DWORD start=(std::max)(a,last+rightGuard+1);
            candidates.push_back({start-last,b-start+1,start,false});
        }
    }
    std::stable_sort(candidates.begin(),candidates.end(),[](const auto& a,const auto& b) {
        return a.distance<b.distance;
    });
    auto start=std::find_if(candidates.begin(),candidates.end(),
        [&](const auto& c){return c.available>=required;});
    if (start==candidates.end()) start=candidates.begin();
    DWORD remaining=required;
    for(auto it=start;it!=candidates.end();++it) {
        const DWORD count=(std::min)(remaining,it->available);
        plan.runs.push_back({it->preceding ? it->edge-(count-1) : it->edge,count});
        remaining-=count;
        if (!remaining) return plan;
    }
    return {};
}

template<class Read,class Stop>
bool PrepareBalanceCache(DWORD first,DWORD last,const DiscRot::AudioRanges& ranges,int bufferKB,
                         Read read,Stop stop) {
    return PlanBalanceCache(first,last,ranges,bufferKB).Execute(read,stop);
}
} // namespace Diagnostics
