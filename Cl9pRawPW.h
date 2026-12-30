#pragma once
#include "Cl99Servo.h"
#include "Cl9pRotation.h"
#include "Constants.h"
#include <bit>
#include <iostream>

// CL9P READ CD, raw subchannel only. Run after servo cleanup. Never change
// the returned Q, infer audio quality or count R-W content alone as damage.
namespace Cl9pRaw {
using namespace Cl99Servo;
constexpr unsigned Passes=4, Required=3, Slots=96;
using Q=std::array<BYTE,12>;

inline bool ValidCRC(const Q& q) {
    const unsigned crc=SubchannelCRC16(q.data(),10), stored=q[10]*256u+q[11];
    return stored==crc || stored==(crc^0xffffu);
}

// Rotation evidence is stricter than the general one/two-bit comparison.
// Accept one anomalous P or R-W symbol in an otherwise quiet sector.
// The matching bit in a scratch Q copy must restore the checksum and time.
inline void RotationCandidate(RawSecond& row,DWORD at,Q q,const BYTE* pw,unsigned pass) {
    // P may be asserted throughout a pause. Only a departure from a stable
    // level counts. Reject transitions with more than one dissenting symbol.
    const unsigned high=unsigned(std::count_if(pw,pw+Slots,[](BYTE v){return (v&128)!=0;}));
    if (high>1 && high<Slots-1) return;
    const unsigned expectedP=high>1 ? 128u : 0u;
    unsigned slot=Slots;
    for (unsigned j=0;j<Slots;++j) if ((pw[j]^expectedP)&0xbf) {
        if (slot!=Slots) return;
        slot=j;
    }
    if (slot==Slots) return;
    q[slot/8]^=Byte(128>>(slot%8));
    const auto adr=q[0]&15;
    if (adr==1) {
        if (!PositionQ(q.data(),at)) return;
    } else if ((adr!=2 && adr!=3) || q[9]!=BinToBcd(BYTE(at%75)) || !ValidCRC(q)) return;
    for (auto& site:row.sites) {
        if (site.lba==at && site.slot==slot) {
            site.passes|=Byte(1u<<pass);
            return;
        }
    }
    row.sites.push_back({at,Byte(slot),Byte(Slots),Byte(1u<<pass)});
}

// Is the failed checksum consistent with a one- or two-bit Q discrepancy
// exactly where R-W was nonzero? Only accept an exact position match on
// a scratch copy. Each sector can contribute at most one vote per visit.
inline void Candidate(RawSecond& row,DWORD at,Q q,const BYTE* pw,unsigned pass) {
    std::array<Byte,4> slots{};
    unsigned n=0;
    for (Byte j=0;j<Slots;++j) if (pw[j]&63) {
        if (n==slots.size()) return;
        slots[n++]=j;
    }
    auto flip=[&](Byte j) { q[j/8]^=Byte(128>>(j%8)); };
    for (unsigned i=0;i<n;++i) {
        flip(slots[i]);
        for (unsigned k=i;k<n;++k) {
            if (k!=i) flip(slots[k]);
            if (PositionQ(q.data(),at)) {
                const Byte other=k==i ? Byte(Slots) : slots[k];
                for (auto& site:row.sites) {
                    if (site.lba==at && site.slot==slots[i] && site.secondSlot==other) {
                        site.passes|=Byte(1u<<pass);
                        return;
                    }
                }
                row.sites.push_back({at,slots[i],other,Byte(1u<<pass)});
                return;
            }
            if (k!=i) flip(slots[k]);
        }
        flip(slots[i]);
    }
}

// Validate the whole packet before committing any votes. A stale address
// permits one fresh packet, never a second vote or a partial merge.
template<class Read>
bool Block(Read& read,DWORD at,unsigned n,RawSecond* row,unsigned pass,std::string& reason,
           std::uint32_t* retryCount,bool retry=true,bool rotation=false) {
    alignas(64) std::array<BYTE,75*Slots> buf{};
    BYTE cmd[12]{0xbe,0,0,BYTE(at>>16),BYTE(at>>8),BYTE(at),0,0,BYTE(n),0,1};
    if (!n || n>75) return false;
    auto bytes=std::span(buf).first(n*Slots);
    if (!read(cmd,bytes,"Raw P-W")) { reason="Raw P-W read failed or incomplete."; return false; }
    std::array<Q,75> records{};
    std::array<bool,75> failed{};
    unsigned positions=0,payload=0;
    for (unsigned i=0;i<n;++i) {
        const auto pw=buf.data()+Slots*i;
        auto& q=records[i];
        for (unsigned j=0;j<Slots;++j) {
            if (pw[j]&64) q[j/8]|=Byte(128>>(j%8));
            if (pw[j]&63) ++payload;
        }
        if (std::all_of(q.begin(),q.end(),[](Byte b){return !b;})) {
            reason="Missing raw Q records."; return false;
        }
        failed[i]=!ValidCRC(q);
        if (!failed[i] && (q[0]&15)==1) {
            if (!PositionQ(q.data(),at+i)) {
                if (retry) {
                    if (retryCount) ++*retryCount;
                    else std::cout << "\n  Discarded shifted raw Q block at LBA " << at << ". Retrying once.\n";
                    return Block(read,at,n,row,pass,reason,retryCount,false,rotation);
                }
                reason="Raw Q positions do not match the requested sectors."; return false;
            }
            ++positions;
        }
    }
    if (positions<=n/2) { reason="Too few verified raw Q positions."; return false; }
    if (row && payload>n) { reason="Dense R-W data makes this check unreliable."; return false; }
    if (row) for (unsigned i=0;i<n;++i) if (failed[i]) {
        ++row->badQ;
        if (rotation) RotationCandidate(*row,at+i,records[i],buf.data()+Slots*i,pass);
        else Candidate(*row,at+i,records[i],buf.data()+Slots*i,pass);
    }
    return true;
}

inline void Classify(RawCheck& event,std::span<RescanSecond> seconds) {
    unsigned active=0,bad=0,controlBad=0;
    const unsigned length=unsigned(seconds.size());
    for (auto& row:event.rows) {
        std::erase_if(row.sites,[](const RawSite& v){return std::popcount(v.passes)<Required;});
        const auto count=unsigned(row.sites.size());
        if (row.control) {
            ++event.controls;
            event.controlSites+=count;
            controlBad+=row.badQ;
            continue;
        }
        auto& sec=seconds[(row.lba-event.first)/75];
        sec.rawMark=char('0'+(std::min)(count,9u));
        event.sites+=count;
        active+=count!=0;
        bad+=row.badQ;
        for (const auto& site:row.sites)
            if (sec.optical.qVisits==Visits && sec.optical.qFailures[site.lba-row.lba]==Visits)
                ++event.corroborated;
    }
    // Conservative screens, not physical calibration. Requiring both density
    // and independent formatted-Q agreement rejects a single repeating spike.
    if (event.controls<3) {
        // The four reads are valid for matching even when we cannot infer the cause.
        event.verdict="inconclusive";
        event.note="Too little nearby comparison data.";
    } else if (event.sites>=4 && active>=3 && event.corroborated>=2 &&
               event.sites*event.controls>=3*event.controlSites*length &&
               event.sites*event.controls>=event.controlSites*length+2*event.controls) {
        event.verdict="disc_local";
        event.note="Likely disc-local disturbance. A mark or pressing variation is possible.";
    } else if (bad>=3*length && controlBad>=3*event.controls &&
               bad*event.controls<3*controlBad*length) {
        event.verdict="widespread";
        event.note="Q failures extend into nearby sectors. Check another disc before suspecting the drive.";
    } else {
        event.verdict="inconclusive";
        event.note="Inconclusive. No clear separation between disc and drive.";
    }
}

inline constexpr unsigned Split[Passes]={75,34,45,27};

// Request raw metadata only where the three formatted Q visits found enough
// distinct suspect addresses to form a pattern. A formatted failure by itself
// never establishes a site. The same slot must recur in 3 of 4 raw passes.
template<class Read,class Current>
bool CheckRotation(Sweep& sweep,Read& read,Current& current) {
    auto& result=sweep.rotation;
    result={};
    const auto& seconds=sweep.rescans.front().seconds;
    if (sweep.rescans.size()!=1 || seconds.size()!=sweep.total/75) return false;
    std::vector<unsigned> addresses;
    for (const auto& sec:seconds) {
        if (sec.lba/75>=seconds.size() || &sec!=&seconds[sec.lba/75]) return false;
        if (sec.optical.qVisits!=Visits) continue;
        for (unsigned i=0;i<75;++i)
            if (sec.optical.qFailures[i]) addresses.push_back(sec.lba+i);
    }
    std::vector<RawSecond> rows;
    for (size_t i=0;i+Cl9pRotation::MinimumSites<=addresses.size();++i) {
        const auto last=i+Cl9pRotation::MinimumSites-1;
        if (addresses[last]-addresses[i]>Cl9pRotation::Window) continue;
        for (auto k=i;k<=last;++k) {
            const unsigned start=addresses[k]/75*75;
            if (rows.empty() || rows.back().lba<start) rows.emplace_back().lba=start;
        }
    }
    result.planned=unsigned(rows.size());
    if (rows.empty()) return current();
    bool failed=false;
    auto guarded=[&](auto& cmd,auto& data,const char* label) {
        if (!current() || !read(cmd,data,label) || !current()) failed=true;
        return !failed;
    };
    // Preserve independent pass masks even for split packets. A short read,
    // a shifted replacement or a missing half invalidates that entire second.
    std::vector<bool> missing(rows.size());
    for (unsigned pass=0;pass<Passes && result.note.empty();++pass) {
        const unsigned n=Split[pass];
        // Break immediate cache reuse between the forward and reverse passes.
        const auto first=pass%2 ? rows.back().lba : rows.front().lba;
        const DWORD margin=(std::min)(750u,sweep.total/8);
        const DWORD anchor=first<sweep.total/2 ? sweep.total-32-margin : margin;
        if (!Block(guarded,anchor,32,nullptr,pass,result.note,&sweep.rawRetries)) break;
        for (size_t j=0;j<rows.size();++j) {
            const auto i=pass%2 ? rows.size()-1-j : j;
            if (missing[i]) continue;
            auto& row=rows[i];
            if (!j || j%16==0)
                std::cout << "\r  90.0%  Rotation check  Pass " << pass+1 << "/4  "
                          << j+1 << '/' << rows.size() << " seconds    " << std::flush;
            std::string detail;
            auto packet=[&](DWORD at,unsigned count) {
                return Block(guarded,at,count,&row,pass,detail,&sweep.rawRetries,true,true);
            };
            if (!packet(row.lba,n) || (n<75 && !packet(row.lba+n,75-n))) {
                if (!current()) return false;
                missing[i]=true;
                if (failed) {
                    // Stop I/O, but retain other seconds with all four visits.
                    result.note=detail;
                    break;
                }
                continue;
            }
            ++row.visits;
        }
    }
    std::cout << '\n';
    if (!current()) return false;
    std::vector<RawSite> sites;
    for (const auto& row:rows) {
        if (row.visits!=Passes) continue;
        ++result.checked;
        const auto& q=seconds[row.lba/75].optical;
        for (auto s:row.sites)
            if (std::popcount(s.passes)>=int(Required) && q.qFailures[s.lba-row.lba])
                sites.push_back(s);
    }
    if (result.checked<result.planned && result.note.empty())
        result.note="Some raw packets could not be verified.";
    std::sort(sites.begin(),sites.end(),[](auto a,auto b){return a.lba<b.lba;});
    result.patterns=Cl9pRotation::Find(sites);
    return current();
}

template<class Read,class Current>
bool Check(Sweep& sweep,Read& read,Current& current) {
    auto* retryCount=sweep.fullOptical ? &sweep.rawRetries : nullptr;
    if (sweep.rescans.empty()) return true;
    const auto count=sweep.total/75;
    std::vector<bool> excluded(count);
    for (auto& group:sweep.rescans) {
        group.raw.clear();
        for (auto& s:group.seconds) {
            if (s.lba%75 || s.lba/75>=count) return false;
            s.rawMark=s.optical.repeated ? '?' : ' ';
            if (s.optical.repeated || s.optical.Mark()=='+') excluded[s.lba/75]=true;
        }
    }
    bool unavailable=false;
    for (auto& group:sweep.rescans) {
        auto& rows=group.seconds;
        for (size_t i=0;i<rows.size();) {
            if (!rows[i].optical.repeated) { ++i; continue; }
            const auto first=i++;
            while (i<rows.size() && rows[i].optical.repeated && rows[i].lba==rows[i-1].lba+75) ++i;
            auto& event=group.raw.emplace_back();
            event.first=rows[first].lba;
            event.end=rows[i-1].lba+75;
            if (unavailable) { event.note="Skipped after raw read failure."; continue; }
            // Compare up to three whole seconds on either side, leaving a
            // margin around this warning. Never use another warning as a control.
            auto flank=[&](int start,int step) {
                unsigned used=0;
                for (int n=0;n<10 && used<3;++n) {
                    const int index=start+n*step;
                    if (index<0 || index>=int(count) || excluded[index]) continue;
                    auto& row=event.rows.emplace_back();
                    row.lba=unsigned(index)*75;
                    row.control=true;
                    ++used;
                }
            };
            flank(int(event.first/75)-6,-1);
            for (auto j=first;j<i;++j) event.rows.emplace_back().lba=rows[j].lba;
            flank(int(event.end/75)+5,1);
            // Interpose a distant metadata read between visits. This reduces
            // immediate cache reuse without claiming independent physical reads.
            const DWORD margin=(std::min)(750u,sweep.total/8);
            const DWORD anchor=event.first>sweep.total-event.end ? margin : sweep.total-32-margin;
            bool failed=false;
            auto guarded=[&](auto& cmd,auto& data,const char* label) {
                if (!current() || !read(cmd,data,label) || !current()) failed=true;
                return !failed;
            };
            for (unsigned pass=0;pass<Passes && event.note.empty();++pass) {
                std::cout << "\r  90.0%  Raw P-W comparison  LBA " << event.first
                          << "  Pass " << pass+1 << "/4     " << std::flush;
                if (!Block(guarded,anchor,32,nullptr,pass,event.note,retryCount)) break;
                for (auto& row:event.rows) {
                    const auto n=Split[pass];
                    if (!Block(guarded,row.lba,n,&row,pass,event.note,retryCount) ||
                        (n<75 && !Block(guarded,row.lba+n,75-n,&row,pass,event.note,retryCount))) break;
                    ++row.visits;
                }
            }
            std::cout << '\n';
            if (!current()) return false;
            if (failed) unavailable=true;
            if (!event.note.empty()) { event.rows.clear(); continue; }
            Classify(event,std::span(rows).subspan(first,i-first));
        }
    }
    if (sweep.fullOptical && !unavailable) return CheckRotation(sweep,read,current);
    if (sweep.fullOptical) sweep.rotation.note="Skipped after raw read failure.";
    return current();
}
} // namespace Cl9pRaw
