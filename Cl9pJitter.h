#pragma once
// Private to the CD jitter workflow. See docs/scsi-quality-scan-commands.md.
#include "LiteOnMeasurementWorkflow.h"
#include "ScsiFieldPointer.h"
#include <algorithm>
#include <span>

namespace Cl9pJitter {
constexpr DWORD leadIn=150, frames=75, offset=leadIn/frames;
constexpr WORD defaultRate=8468;

// The firmware keeps the details for only one absolute minute. After
// 00:59 it reuses row zero. FF 00 03 groups two minutes under one index.
inline DWORD BlockSize(DWORD second,DWORD remaining) {
    return (std::min)(60-second%60,remaining);
}

inline bool ValidBlock(const Cl9pJitterBlock& block,std::span<const JitterSample> rows) {
    const auto& h=block.summary;
    if (rows.empty() || rows.size()!=block.Count() || rows.size()>block.seconds ||
        block.first<offset || block.seconds>60-block.first%60) return false;
    DWORD sum=0,peak=0, next=block.first;
    for (const auto& row:rows) {
        const auto& p=row.packet;
        const DWORD raw=p[2]*256u+p[3];
        // The timestamp marks the end of a sampling window. The frame
        // can be slightly past the boundary. Never call it the sector read.
        const DWORD second=row.lba/frames+offset;
        if (row.bytes!=10 || row.sectors!=frames || row.lba%frames ||
            second<next || second>=block.first+block.seconds ||
            p[0]!=(second+1)%60 || p[1]>=frames ||
            row.reportedLBA!=row.lba+frames+p[1] || !raw || raw!=DWORD(row.jitter)) return false;
        sum+=raw;
        peak=(std::max)(peak,raw);
        next=second+1;
    }
    return h[2]==sum*25/(2048*rows.size()) && h[3]==peak*25/2048;
}

inline void Progress(const JitterResult& r,DWORD seconds) {
    const auto tenths=1000ULL*seconds/r.totalSeconds;
    std::ostringstream line;
    line << "\r  " << tenths/10 << '.' << tenths%10 << "%  " << seconds << '/' << r.totalSeconds
         << " CD seconds  Verified samples " << r.samples.size();
    if (!r.samples.empty()) line << "  Raw " << r.samples.back().jitter;
    std::cout << line.str() << std::flush;
}

class Reader {
    ScsiDrive& drive;
    JitterResult& r;
    const std::function<bool()>& unchanged;
    WORD read=0,write=0;
    std::array<BYTE,6> status{};

    bool Fail(const std::string& why) {
        if (r.reason.empty()) r.reason=why;
        return false;
    }

    template<size_t N>
    bool Send(BYTE (&cmd)[N],BYTE* data,DWORD length,const char* name) {
        if (!unchanged()) return false;
        DWORD got=0;
        ScsiCommandSense sense{};
        const bool ok=drive.SendSCSIWithDetails(cmd,BYTE(N),data,length,sense,length!=0,20,&got);
        if (!unchanged()) return false;
        if (ok && !sense.response && got==length) return true;
        std::ostringstream why;
        why << name << " failed at CD second " << offset+r.covered/frames << " (" << got << '/' << length << " bytes";
        if (sense.hasCodes) why << ", sense " << std::hex << std::uppercase << std::setfill('0')
            << std::setw(2) << int(sense.key) << '/' << std::setw(2) << int(sense.asc) << '/'
            << std::setw(2) << int(sense.ascq);
        return Fail(why.str()+").");
    }

    bool Poll() {
        BYTE cmd[12]{0xff,0,2};
        alignas(64) BYTE data[6]{};
        if (!Send(cmd,data,6,"FF status")) return false;
        std::copy_n(data,6,status.begin());
        return true;
    }
    bool Finished() const { return status[0]==1 && !status[1] && !status[2]; }
    DWORD Position() const { return 60u*status[3]+status[4]; }

    bool SameSpeed() {
        WORD now=0,w=0;
        return unchanged() && drive.GetActualSpeed(now,w) && unchanged() && now==read && w==write;
    }

    bool Measure(DWORD first,DWORD until,bool recovery=false) {
        // Once started, issue only FF status until the firmware has finished
        // restoring its controls. A user cancellation stops the next interval.
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(45);
        bool terminal=false;
        DriveSettingsGuard restore([&] {
            while (!terminal && unchanged() && std::chrono::steady_clock::now()<deadline) {
                Sleep(120);
                if (!Poll()) break;
                terminal=Finished() || status[0]==0 || status[0]==2;
            }
            return terminal && SameSpeed();
        });
        BYTE run[12]{0xff,0x10,1,0,0,BYTE(first/60),BYTE(first%60),0,0,
                      BYTE((until-1)/60),BYTE((until-1)%60),0};
        auto runToEnd=[&] {
            if (!Send(run,nullptr,0,"FF start")) return false;
            DWORD previous=first;
            do {
                Sleep(120);
                if (!Poll()) return false;
                if (status[0]!=3) {
                    terminal=Finished() || status[0]==2 || status[0]==0;
                    if (!Finished() || Position()!=until || status[4]>=60 || status[5]>=frames)
                        return Fail("Unexpected CL9P completion status or end position.");
                    return true;
                }
                const DWORD position=Position();
                if (status[1] || status[2] || status[4]>=60 || status[5]>=frames ||
                    position<previous || position>until) return Fail("CL9P reported an invalid scan position.");
                previous=position;
                if (!recovery && position<until) Progress(r,position-offset);
            } while (std::chrono::steady_clock::now()<deadline);
            return Fail("Timed out waiting for CL9P completion.");
        };
        const bool measured=runToEnd();
        if (!restore.Finish()) {
            r.cleanupFailed=true;
            Console::Error("\nCould not verify CL9P completion and original drive speeds. Scan stopped.\n");
            return false;
        }
        return measured && !g_interrupt.IsInterrupted();
    }

    bool Collect(DWORD first,DWORD requested,std::vector<JitterSample>& rows) {
        BYTE summary[12]{0xff,0,3,BYTE(first/120)};
        alignas(64) Cl9pJitterBlock block;
        block.first=first;
        block.seconds=requested;
        if (!Send(summary,block.summary.data(),22,"FF summary") || g_interrupt.IsInterrupted()) return false;
        // Fixed CL9P detail buffer. Read only this interval. The unused
        // tail can contain records left over from a previous measurement.
        const DWORD count=block.Count();
        if (!count || count>requested)
            return Fail("Invalid CL9P sample count "+std::to_string(count)+" at CD second "+std::to_string(first)+".");
        alignas(64) BYTE data[600]{};
        const DWORD length=(count*10+3)&~3u;
        BYTE detail[10]{0xf1,6,0,6,0xe6,0x6c,0,0,BYTE(length>>8),BYTE(length)};
        if (!Send(detail,data,length,"CL9P detail read") || g_interrupt.IsInterrupted()) return false;
        std::array<JitterSample,60> samples{};
        for (DWORD i=0;i<count;++i) {
            auto& row=samples[i];
            const auto p=data+i*10;
            const DWORD second=first/60*60+(p[0] ? p[0]-1 : 59);
            if (second<offset) return Fail("Invalid CL9P timestamp.");
            row.lba=(second-offset)*frames;
            row.blockIndex=DWORD(r.cl9pBlocks.size());
            row.sectors=frames;
            row.jitter=p[2]*256+p[3];
            row.reportedLBA=row.lba+frames+p[1];
            row.bytes=10;
            std::copy_n(p,10,row.packet.begin());
        }
        if (!ValidBlock(block,std::span(samples).first(count)))
            return Fail("Detail timing, count or values disagree with the CL9P summary at CD second "+
                        std::to_string(first)+" ("+std::to_string(count)+" samples, codes "+
                        std::to_string(block.summary[2])+"/"+std::to_string(block.summary[3])+"). Interval discarded.");
        r.cl9pBlocks.push_back(block);
        rows.insert(rows.end(),samples.begin(),samples.begin()+count);
        return true;
    }

    bool ReadMinute(DWORD first,DWORD count) {
        std::vector<JitterSample> rows;
        if (!Measure(first,first+count) || !Collect(first,count,rows)) return false;
        // CL9P sometimes skips an entire marker. Only retry the missing
        // second, with a new status and a separate summary for each retry.
        if (rows.size()+5<count) return Fail("Too many missing CL9P timestamps in one interval.");
        for (DWORD second=first;rows.size()<count && second<first+count;++second) {
            const auto at=[&](const auto& row) { return row.lba==(second-offset)*frames; };
            if (std::any_of(rows.begin(),rows.end(),at)) continue;
            if (!unchanged() || g_interrupt.IsInterrupted() || !Measure(second,second+1,true) ||
                !Collect(second,1,rows)) return false;
        }
        std::sort(rows.begin(),rows.end(),[](const auto& a,const auto& b) { return a.lba<b.lba; });
        if (rows.size()!=count) return Fail("Unresolved CL9P timestamps.");
        r.samples.insert(r.samples.end(),rows.begin(),rows.end());
        r.covered+=count*frames;
        r.supported=true;
        return true;
    }
public:
    Reader(ScsiDrive& d,JitterResult& result,const std::function<bool()>& same)
        :drive(d),r(result),unchanged(same) {}

    bool Scan(const DiscInfo& disc,const DiscRot::AudioRanges& ranges) {
        r.format=JitterFormat::Cl9pRaw;
        if (!r.identity || ranges.size()!=1 || ranges.front().first!=0 ||
            ranges.front().second+1!=disc.leadOutLBA || disc.sessionCount>1 ||
            disc.leadOutLBA<frames || disc.leadOutLBA>80*60*frames)
            return Fail("CL9P needs a stable media identity and a single all-audio CD of up to 80 minutes.");
        r.totalSeconds=disc.leadOutLBA/frames;
        if (!unchanged() || g_interrupt.IsInterrupted() || !Poll() || (status[0] && !Finished()))
            return Fail("CL9P measurement engine unavailable or already busy.");
        if (!unchanged() || g_interrupt.IsInterrupted() || !drive.GetActualSpeed(read,write) ||
            read!=defaultRate || write || !unchanged())
            return Fail("CL9P needs the verified default CD speed setting (8468 KB/s read, 0 write).");
        r.measuredSpeedKB=read;
        std::cout << "  CL9P experimental jitter candidate, raw units. Beta unavailable.\n"
                  << "  Firmware controls speed. Use Cancel to stop after the current interval.\n"
                  << "  Scanning " << r.totalSeconds << " whole CD seconds, omitting "
                  << r.totalSectors%frames << " trailing sectors.\n";
        Progress(r,0);
        for (DWORD done=0;done<r.totalSeconds;) {
            const DWORD first=offset+done, count=BlockSize(first,r.totalSeconds-done);
            const auto checkpoint=r.cl9pBlocks.size();
            if (!unchanged() || g_interrupt.IsInterrupted() || !ReadMinute(first,count)) {
                r.cl9pBlocks.resize(checkpoint);
                std::cout << "\n";
                return false;
            }
            done+=count;
            if (done<r.totalSeconds) Progress(r,done);
        }
        if (!unchanged() || g_interrupt.IsInterrupted()) return false;
        for (size_t i=0;i<r.samples.size();++i) {
            const int raw=r.samples[i].jitter;
            if (raw>r.maxJitter) {
                r.maxJitter=raw;
                r.maxJitterSampleIndex=int(i);
            }
            r.totalJitter+=raw;
        }
        r.avgJitter=double(r.totalJitter)/r.samples.size();
        r.completed=true;
        Progress(r,r.totalSeconds);
        std::cout << "\n";
        return true;
    }
};
} // namespace Cl9pJitter
