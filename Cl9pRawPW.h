#pragma once
#include "Cl99Servo.h"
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
           std::uint32_t* retryCount,bool retry=true) {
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
                    return Block(read,at,n,row,pass,reason,retryCount,false);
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
        Candidate(*row,at+i,records[i],buf.data()+Slots*i,pass);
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

template<class Read,class Current>
bool Check(Sweep& sweep,Read& read,Current& current) {
    auto* retryCount=sweep.jitterPeaks.empty() ? nullptr : &sweep.rawRetries;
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
            constexpr unsigned split[]={75,34,45,27};
            for (unsigned pass=0;pass<Passes && event.note.empty();++pass) {
                std::cout << "\r  90.0%  Raw P-W comparison  LBA " << event.first
                          << "  Pass " << pass+1 << "/4     " << std::flush;
                if (!Block(guarded,anchor,32,nullptr,pass,event.note,retryCount)) break;
                for (auto& row:event.rows) {
                    const auto n=split[pass];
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
    return current();
}
} // namespace Cl9pRaw
