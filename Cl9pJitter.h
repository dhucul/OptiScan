#pragma once
// CL9P CD jitter reader for menus 31 and 33. See docs/scsi-quality-scan-commands.md.
#include "LiteOnMeasurementWorkflow.h"
#include "ScsiFieldPointer.h"
#include "Cl9pBeta.h"
#include "Cl9pTrackChecks.h"
#include <algorithm>
#include <span>

namespace Cl9pJitter {
constexpr DWORD leadIn=150, frames=75, offset=leadIn/frames;
constexpr WORD defaultRate=8468;
// CL99 04:7A6B/7B09 requires each absolute minute / 2 to be below 0x28.
// 79:59 is a legal inclusive end. The lead-in consumes two CD seconds.
constexpr DWORD absoluteLimit=80*60, maxSeconds=absoluteLimit-offset;

constexpr bool Addressable(DWORD first,DWORD seconds) {
    return first>=offset && first<absoluteLimit && seconds && seconds<=60-first%60;
}

// CL99 11:5FCE takes bits 11..15 of a 16-bit product. Only the
// summary code wraps. Retain the entire unsigned raw peak for reporting.
constexpr BYTE PeakCode(DWORD raw) {
    return BYTE(WORD(raw*25u)>>11);
}

// The firmware keeps the details for only one absolute minute. After
// 00:59 it reuses row zero. FF 00 03 groups two minutes under one index.
inline DWORD BlockSize(DWORD second,DWORD remaining) {
    return (std::min)(60-second%60,remaining);
}

inline bool ValidBlock(const Cl9pJitterBlock& block,std::span<const JitterSample> rows) {
    const auto& h=block.summary;
    if (rows.empty() || rows.size()!=block.Count() || rows.size()>block.seconds ||
        !Addressable(block.first,block.seconds)) return false;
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
    // 11:6179 exports the low byte of the full-width mean quotient.
    return h[2]==BYTE(sum*25/(2048*rows.size())) && h[3]==PeakCode(peak);
}

inline void Progress(const JitterResult& r,size_t latest) {
    // Reserve progress for peak checks and full-track verification.
    const auto seconds=r.samples.size();
    const auto tenths=r.completed ? 1000ULL : 830ULL*seconds/r.totalSeconds;
    std::ostringstream line;
    line << "\r  " << tenths/10 << '.' << tenths%10 << "%  " << seconds << '/' << r.totalSeconds
         << " CD seconds  Verified samples " << r.samples.size();
    if (latest<seconds) line << "  Raw " << r.samples[latest].jitter;
    if (r.BetaEnabled() && latest<r.cl9pBlocks.size()) {
        const auto& beta=r.cl9pBlocks[latest].beta;
        line << "  Beta ";
        if (beta) line << std::fixed << std::setprecision(2) << beta->Percent() << '%';
        else line << "n/a";
        line << "     ";
    }
    std::cout << line.str() << std::flush;
}

// Half-open disc seconds, without the absolute MSF lead-in.
struct Window { DWORD first,end; };
inline std::vector<Window> PlanWindows(const std::vector<Cl99Servo::Rescan>& groups,DWORD sectors) {
    std::vector<Window> plan;
    const DWORD limit=(std::min)(sectors/frames,maxSeconds);
    for (const auto& g:groups) {
        if (g.seconds.empty()) continue;
        const DWORD start=g.seconds.front().lba/frames;
        if (start>=limit) break;
        const DWORD first=start>referenceSeconds ? start-referenceSeconds : 0;
        const DWORD end=(std::min)(limit,g.seconds.back().lba/frames+1+referenceSeconds);
        if (!plan.empty() && first<=plan.back().end) plan.back().end=(std::max)(plan.back().end,end);
        else plan.push_back({first,end});
    }
    return plan;
}

class Reader {
    ScsiDrive& drive;
    JitterResult& r;
    const std::function<bool()>& unchanged;
    WORD read=0,write=0;
    bool targeted=false, cdr=false;
    DWORD intervalStart=offset;
    DWORD intervalSeconds=0, rereads=0;
    std::array<BYTE,6> status{};

    bool Fail(const std::string& why) {
        if (r.reason.empty()) r.reason=why;
        return false;
    }

    template<size_t N>
    bool Send(BYTE (&cmd)[N],BYTE* data,DWORD length,const char* name,bool draining=false) {
        if (!unchanged() || (!draining && g_interrupt.IsInterrupted())) return false;
        DWORD got=0;
        ScsiCommandSense sense{};
        const bool ok=drive.SendSCSIWithDetails(cmd,BYTE(N),data,length,sense,length!=0,20,&got);
        if (!unchanged()) return false;
        if (ok && !sense.response && got==length) return true;
        std::ostringstream why;
        why << name << " failed at CD second " << intervalStart << " (" << got << '/' << length << " bytes";
        if (sense.hasCodes) why << ", sense " << std::hex << std::uppercase << std::setfill('0')
            << std::setw(2) << int(sense.key) << '/' << std::setw(2) << int(sense.asc) << '/'
            << std::setw(2) << int(sense.ascq);
        return Fail(why.str()+").");
    }

    bool Poll(bool draining=false) {
        BYTE cmd[12]{0xff,0,2};
        alignas(64) BYTE data[6]{};
        if (!Send(cmd,data,6,"FF status",draining)) return false;
        std::copy_n(data,6,status.begin());
        return true;
    }
    bool Finished() const { return status[0]==1 && !status[1] && !status[2]; }
    DWORD Position() const { return 60u*status[3]+status[4]; }
    // CL99 11:D8D9 / 5F7F / 6388 leaves state 5 latched after abort
    // and restoration. This is never a successful measurement. Confirm a
    // stable stopped state before checking speeds or issuing a new start.
    bool ConfirmAbort() {
        if (status[0]!=5 || status[1] || status[2] || status[4]>=60 || status[5]>=frames) return false;
        const auto before=status;
        Sleep(200);
        return Poll(true) && status==before;
    }

    bool ReadyToStart() {
        if (!Poll()) return false;
        if (status[0]==5) return ConfirmAbort();
        return (status[0]==0 || Finished()) && !status[1] && !status[2] &&
               status[4]<60 && status[5]<frames;
    }

    bool SameSpeed() {
        WORD now=0,w=0;
        if (!unchanged()) return false;
        const bool measured=drive.ReadCleanupSpeed(now,w);
        if (!unchanged()) return false; // A failed command can consume unit attention.
        if (measured && now==read && w==write) return true;
        r.cleanupFailed=true; // Suppress partial publication as well as the next request.
        return false;
    }

    bool MeasureOnce(DWORD first,DWORD until,bool& retryable,bool repeated) {
        if (until<=first || !Addressable(first,until-first))
            return Fail("Outside the supported CL9P CD address range.");
        // Once started, issue only FF status until the firmware has finished
        // restoring its controls. A user cancellation stops the next interval.
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(45);
        bool terminal=false;
        DriveSettingsGuard restore([&] {
            while (!terminal && unchanged() && std::chrono::steady_clock::now()<deadline) {
                Sleep(120);
                if (!Poll(true)) break;
                terminal=Finished() || status[0]==0 || status[0]==2 || ConfirmAbort();
            }
            return terminal && SameSpeed();
        });
        BYTE run[12]{0xff,0x10,1,0,0,BYTE(first/60),BYTE(first%60),0,0,
                      BYTE((until-1)/60),BYTE((until-1)%60),0};
        auto runToEnd=[&] {
            if (!Send(run,nullptr,0,"FF start")) return false;
            if (repeated && !targeted) ++r.retries.jitter;
            DWORD previous=first;
            do {
                Sleep(120);
                if (!Poll(true)) return false;
                if (status[0]!=3) {
                    if (status[0]==5) {
                        terminal=ConfirmAbort();
                        retryable=terminal;
                        if (!terminal) return Fail("Could not confirm a stable CL9P abort.");
                        return false;
                    }
                    terminal=Finished() || status[0]==2 || status[0]==0;
                    if (!Finished() || status[4]>=60 || status[5]>=frames)
                        return Fail("Unexpected CL9P completion status.");
                    // A recorded CD-R can stop two seconds late without an
                    // intervening busy overrun. Require a stable stop and
                    // discard the request, including its summary and beta.
                    if (cdr && !targeted && until==first+1 && Position()==until+2 &&
                        Position()<=absoluteLimit && !g_interrupt.IsInterrupted()) {
                        const auto stopped=status;
                        terminal=false;
                        Sleep(200);
                        if (!Poll(true) || status!=stopped)
                            return Fail("Could not confirm a stable CL9P stop after a two-second overrun.");
                        terminal=true;
                        retryable=true;
                        return false;
                    }
                    // Once a busy poll has passed the requested marker the
                    // interval is suspect, even if completion moves back.
                    if (Position()!=until || previous>until) {
                        retryable=Position()+1==until || Position()==until+1 ||
                                  (previous>until && Position()==until);
                        return false;
                    }
                    return true;
                }
                const DWORD position=Position();
                if (status[1] || status[2] || status[4]>=60 || status[5]>=frames ||
                    position<previous || position>until+1) return Fail("CL9P reported an invalid scan position.");
                // A one-second overrun can be visible while FF is still busy.
                // Keep polling. Only the terminal path can authorize a retry.
                previous=position;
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

    // Repeating FF immediately can reproduce the same pair of markers on a
    // CD-R. A one-second seek can reproduce it too. On the final attempt,
    // back up by one FF summary span, clamped to the start of the disc.
    // This is only a seek. Each FF request still covers just one second.
    bool PrepareMarkerRetry(DWORD first,bool finalAttempt) {
        bool positioned=true;
        if (!finalAttempt || first==offset) {
            Sleep(200);
        } else {
            if (!ReadyToStart() || !SameSpeed() || !unchanged() || g_interrupt.IsInterrupted())
                return Fail("Could not verify CL9P state before repositioning.");
            constexpr DWORD summarySeconds=120;
            const DWORD discSecond=first-offset;
            const DWORD back=(std::min)(discSecond,summarySeconds);
            positioned=drive.SeekToLBA((discSecond-back)*frames);
        }
        // Even a failed SEEK can consume the only disc-change notification.
        if (!unchanged() || g_interrupt.IsInterrupted()) return false;
        if (!positioned) return Fail("Could not reposition for the final CD-R jitter attempt.");
        return (ReadyToStart() && SameSpeed()) || Fail("Drive state changed before CD-R jitter retry.");
    }

    // When a long request overcounts, the same starting position can
    // overcount again on successively shorter reads. Verify a short prefix,
    // then advance and double the size only after each successful block.
    static constexpr DWORD shortBlock=3;
    bool Measure(DWORD first,DWORD count,std::vector<JitterSample>& rows,bool recovery=false,
                 bool* defer=nullptr,bool revisit=false) {
        // Share a single retry budget across aborts, endpoint mismatches
        // and missing or extra one-second markers. MeasureOnce drains FF and checks
        // the original speed before a summary read or another start.
        const DWORD end=first+count;
        const unsigned limit=revisit ? 2 : 3;
        bool markerSeen=false;
        unsigned attempt=0, holdSize=0;
        while (first<end) {
            intervalStart=first;
            const DWORD until=first+count;
            // Every start on the return pass is an extra request, including
            // its first attempt. Only menu 33 shows individual rescans.
            const bool repeated=recovery || attempt || revisit;
            if (targeted && repeated) {
                ++rereads;
                // Show the active request on the progress strip without
                // counting tentative rows toward overall completion.
                std::cout << "\r  Rereading CD seconds [" << first << ", " << until
                          << ")  " << rows.size() << '/' << intervalSeconds
                          << " samples checked in this interval  Attempt " << attempt+1 << '/' << limit << "    " << std::flush;
            }
            bool retryable=false;
            const bool finished=MeasureOnce(first,until,retryable,repeated);
            const char* markerRetry=nullptr;
            if (finished && Collect(first,count,rows,markerRetry)) {
                first=until;
                if (holdSize) --holdSize;
                else count*=2;
                count=(std::min)(end-first,count);
                attempt=0;
                continue;
            }
            if (r.cleanupFailed || r.mediumChanged || g_interrupt.IsInterrupted() || !r.reason.empty())
                return false;
            if (markerRetry && count>1) {
                if (!unchanged() || g_interrupt.IsInterrupted()) return false;
                if (!recovery)
                    std::cout << "\n  CD-R interval [" << first << ", " << until << ") "
                              << markerRetry << " Rechecking in short blocks.\n";
                // Discard this request in full. Keep only earlier verified
                // blocks. An ambiguity always shrinks the next request.
                // Avoid alternating between a good 2 s read and a bad 4 s
                // read. After a short block fails, require three successes
                // at the reduced size before growing again.
                holdSize=recovery && count<=2*shortBlock ? 2 : 0;
                count=(std::min)(shortBlock,count/2);
                recovery=true;
                attempt=0;
                continue;
            }
            std::ostringstream message;
            message << "CL9P interval [" << first << ", " << until << ") ";
            if (markerRetry) {
                markerSeen=true;
                retryable=true;
                message << markerRetry;
            }
            else if (status[0]==5) message << "aborted at CD second " << Position() << ".";
            else if (Position()==until) message << "overran the target before completion.";
            else message << "ended at CD second " << Position() << ".";
            if (!retryable) return Fail(message.str());
            if (!unchanged() || g_interrupt.IsInterrupted()) return false;
            if (attempt+1==limit) {
                // Only a cleanly stopped marker problem may be revisited.
                // Aborts, bad packets, transport and cleanup failures still stop the scan.
                if (defer && markerSeen && Finished()) {
                    *defer=true;
                    return false;
                }
                return Fail(message.str());
            }
            if (cdr && !targeted && markerRetry && !PrepareMarkerRetry(first,attempt+2==limit)) return false;
            ++attempt;
            if (targeted) std::cout << "\n  " << message.str() << " Discarded. Retrying interval.\n";
        }
        return true;
    }

    bool Collect(DWORD first,DWORD requested,std::vector<JitterSample>& rows,const char*& markerRetry) {
        BYTE summary[12]{0xff,0,3,BYTE(first/120)};
        alignas(64) Cl9pJitterBlock block;
        block.first=first;
        block.seconds=requested;
        if (!Send(summary,block.summary.data(),22,"FF summary") || g_interrupt.IsInterrupted()) return false;
        // Fixed CL9P detail buffer. Read only this interval. The unused
        // tail can contain records left over from a previous measurement.
        const DWORD count=block.Count();
        if (cdr && count==requested+1) {
            markerRetry=requested==1 ? "returned two CD-R jitter markers." : "returned an extra CD-R marker.";
            return false;
        }
        if (!count && requested==1) {
            markerRetry="returned no jitter marker.";
            return false;
        }
        if (!count || count>requested)
            return Fail("Invalid CL9P sample count "+std::to_string(count)+" at CD second "+std::to_string(first)+".");
        alignas(64) BYTE data[600]{};
        const DWORD length=(count*10+3)&~3u;
        BYTE detail[10]{0xf1,6,0,6,0xe6,0x6c,0,0,BYTE(length>>8),BYTE(length)};
        if (!Send(detail,data,length,"CL9P detail read") || g_interrupt.IsInterrupted()) return false;
        // The first marker can fall just before the first window ends
        // (00:73 instead of 01:00). Its second is ambiguous at rollover.
        // Never round it or interpret it as the last row of the minute.
        if (cdr && data[0]==first%60 && data[1]>0 && data[1]<frames && (data[2] || data[3])) {
            markerRetry="returned an early CD-R jitter marker.";
            return false;
        }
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
        if (!ValidBlock(block,std::span(samples).first(count))) {
            if (cdr && requested>1) {
                for (DWORD i=1;i<count;++i) {
                    const auto& a=samples[i-1].packet;
                    const auto& b=samples[i].packet;
                    if (a[0]==b[0] && a[0]<60 && a[1]<b[1] && b[1]<frames) {
                        markerRetry="returned repeated CD-R seconds.";
                        return false;
                    }
                }
            }
            return Fail("Detail timing, count or values disagree with the CL9P summary at CD second "+
                        std::to_string(first)+" ("+std::to_string(count)+" samples, codes "+
                        std::to_string(block.summary[2])+"/"+std::to_string(block.summary[3])+"). Interval discarded.");
        }
        r.cl9pBlocks.push_back(block);
        rows.insert(rows.end(),samples.begin(),samples.begin()+count);
        return true;
    }

    bool ReadBeta(Cl9pJitterBlock& block) {
        // A fresh trigger is useful only while the same verified FF endpoint
        // is held. Limit extra control cycles even if the latch stays stale.
        constexpr unsigned maxRechecks=5;
        const auto endpoint=status;
        const unsigned attempts=cdr && r.retries.beta<maxRechecks ? 2 : 1;
        BetaReader reader(drive,unchanged,r);
        for (unsigned attempt=0;attempt<attempts;++attempt) {
            if (!Poll() || status!=endpoint || !Finished() || !SameSpeed())
                return Fail("Drive state changed before beta measurement.");
            if (g_interrupt.IsInterrupted()) return false;
            if (attempt) {
                ++r.retries.beta;
                block.betaRechecked=true;
            }
            const bool measured=reader.Snapshot(block,!attempt && cdr && write==defaultRate);
            if (r.cleanupFailed || r.mediumChanged) return false;
            if (!SameSpeed() || !Poll(true) || status!=endpoint) {
                r.cleanupFailed=true;
                Console::Error("\nCould not verify CL9P speed and state after beta measurement.\n");
                return false;
            }
            if (!measured) return Fail("CL9P beta controls or readback could not be verified.");
            if (block.beta || g_interrupt.IsInterrupted()) break;
        }
        return !g_interrupt.IsInterrupted();
    }

    bool ReadInterval(DWORD first,DWORD count,bool* defer=nullptr,bool revisit=false) {
        // Only the targeted servo rescans in menu 33 can request multiple seconds.
        if (!targeted && count!=1) return Fail("Menu 31 requires one CD second per request.");
        std::vector<JitterSample> rows;
        intervalSeconds=count;
        rereads=0;
        if (!Measure(first,count,rows,false,defer,revisit)) return false;
        // Only a verified one-second reading can trigger a beta snapshot.
        if (r.BetaEnabled() && !ReadBeta(r.cl9pBlocks.back())) return false;
        // CL9P sometimes skips an entire marker. Only retry the missing
        // second, with a new status and a separate summary for each retry.
        if (rows.size()+5<count) return Fail("Too many missing CL9P timestamps in one interval.");
        for (DWORD second=first;rows.size()<count && second<first+count;++second) {
            const auto at=[&](const auto& row) { return row.lba==(second-offset)*frames; };
            if (std::any_of(rows.begin(),rows.end(),at)) continue;
            if (!unchanged() || g_interrupt.IsInterrupted() || !Measure(second,1,rows,true)) return false;
        }
        std::sort(rows.begin(),rows.end(),[](const auto& a,const auto& b) { return a.lba<b.lba; });
        if (rows.size()!=count) return Fail("Unresolved CL9P timestamps.");
        r.samples.insert(r.samples.end(),rows.begin(),rows.end());
        r.covered+=count*frames;
        r.supported=true;
        if (cdr && rereads && count>1)
            std::cout << "\n  CD-R interval [" << first << ", " << first+count << ") verified. "
                      << rows.size() << '/' << count << " samples after " << rereads
                      << (rereads==1 ? " additional read.\n" : " additional reads.\n");
        return true;
    }
    bool Prepare(const DriveCapabilities& caps,const DiscInfo& disc,const DiscRot::AudioRanges& ranges) {
        r.format=JitterFormat::Cl9pRaw;
        // SameMedium can learn a counter later for legacy scans. It cannot
        // retroactively bind the original TOC to that insertion.
        if (!disc.mediaIdentity || disc.mediaIdentity!=r.identity)
            return Fail("CL9P requires a media counter recorded with the TOC. Rescan the disc.");
        if (ranges.size()!=1 || ranges.front().first!=0 ||
            ranges.front().second+1!=disc.leadOutLBA || disc.sessionCount!=1 ||
            disc.leadOutLBA<frames || disc.leadOutLBA>80*60*frames)
            return Fail("CL9P needs a single all-audio CD of up to 80 minutes.");
        r.totalSeconds=disc.leadOutLBA/frames;
        if (!unchanged() || g_interrupt.IsInterrupted() || !ReadyToStart())
            return Fail("CL9P measurement engine unavailable or already busy.");
        if (status[0]==5) std::cout << "  Previous interval aborted. Verified stable stopped status.\n";
        if (!unchanged() || g_interrupt.IsInterrupted()) return false;
        const bool measured=drive.GetActualSpeed(read,write);
        if (!unchanged() || g_interrupt.IsInterrupted()) return false;
        if (!measured) return Fail("Could not read the current CL9P CD speeds.");
        // A finalized CD-R can retain the selected write rate in mode page
        // 2Ah. Keep the actual pair for every SameSpeed check, including Cancel.
        cdr=caps.currentMediaProfile==0x0009;
        const bool validWrite=write==0 || (cdr && write==defaultRate);
        if (read!=defaultRate || !validWrite) {
            std::ostringstream why;
            why << "CL9P reported " << read << " KB/s read, " << write << " KB/s write. "
                << "Expected " << defaultRate << " KB/s read, 0";
            if (cdr) why << " or " << defaultRate;
            return Fail(why.str()+" KB/s write.");
        }
        r.measuredSpeedKB=read;
        return true;
    }
public:
    Reader(ScsiDrive& d,JitterResult& result,const std::function<bool()>& same)
        :drive(d),r(result),unchanged(same) {}

    bool ScanWindows(const DriveCapabilities& caps,const DiscInfo& disc,const DiscRot::AudioRanges& ranges,
                     const std::vector<Cl99Servo::Rescan>& groups) {
        targeted=true;
        r.betaCadence=Cl9pBetaCadence::Off;
        const auto plan=PlanWindows(groups,disc.leadOutLBA);
        if (plan.empty()) return Fail("Rescans outside the CL9P jitter range.");
        if (!Prepare(caps,disc,ranges)) return false;
        DWORD total=0;
        for (const auto& w:plan) total+=w.end-w.first;
        auto progress=[&] {
            const DWORD done=r.covered/frames,tenths=970+29*done/total;
            std::cout << "\r  " << tenths/10 << '.' << tenths%10 << "%  Jitter rescans  "
                      << done << '/' << total << " CD seconds including reference    " << std::flush;
        };
        progress();
        for (const auto& w:plan) {
            for (DWORD second=w.first;second<w.end;) {
                const DWORD first=second+offset,count=BlockSize(first,w.end-second);
                if (!unchanged() || g_interrupt.IsInterrupted() || !ReadInterval(first,count)) return false;
                second+=count;
                progress();
            }
        }
        if (!unchanged() || g_interrupt.IsInterrupted()) return false;
        r.completed=true;
        return true;
    }

    bool CheckOptical(const DriveCapabilities& caps,const DiscInfo& disc) {
        Cl99Servo::Sweep plan;
        plan.fullOptical=true;
        for (const auto& row:r.samples)
            if (row.peak) plan.jitterPeaks.push_back(row.lba);
        std::vector<Cl9pTrackCheck> validated;
        SelectAudioTracks(disc,r.totalSectors,validated,[](const auto&){return true;});
        if (disc.sessionCount!=1 || validated.empty()) {
            r.opticalNote="Optical checks require a verified single-session audio TOC.";
            return true;
        }
        auto current=[&] { return !g_interrupt.IsInterrupted() && unchanged() && !g_interrupt.IsInterrupted(); };
        if (!current()) return false;
        plan.ranges.emplace_back(0,r.totalSectors-1);
        const auto opticalStatus=drive.ReadIhasServo(caps,current,&plan);
        r.retries.rawQ=plan.rawRetries;
        r.retries.formattedQ=plan.formattedQRetries;
        r.retries.position=plan.positionRetries;
        if (opticalStatus.rawInterrupted) return Fail(opticalStatus.detail);
        if (opticalStatus.cleanupFailed) {
            r.cleanupFailed=true;
            Console::Error((opticalStatus.detail+"\n").c_str());
            return Fail(opticalStatus.detail);
        }
        if (!current()) return false;
        if (!opticalStatus.temporaryMode || plan.rescans.empty() || !opticalStatus.detail.empty()) {
            r.opticalNote=!plan.rescanNote.empty() ? plan.rescanNote :
                !opticalStatus.detail.empty() ? opticalStatus.detail : "No verified 0x6C readings.";
        } else {
            r.optical=std::move(plan.rescans);
            r.rotation=std::move(plan.rotation);
        }
        return true;
    }

    bool Scan(const DriveCapabilities& caps,const DiscInfo& disc,const DiscRot::AudioRanges& ranges,
              const Cl9pBetaPrompt& requestBeta={},
              void (*preview)(const JitterResult&)=nullptr) {
        if (!Prepare(caps,disc,ranges)) return false;
        const DWORD scanSeconds=(std::min)(r.totalSeconds,maxSeconds);
        r.betaCadence=requestBeta ? requestBeta() : Cl9pBetaCadence::Off;
        if (!unchanged() || g_interrupt.IsInterrupted()) return false;
        // The modal prompt can outlive the original state check, even on "No".
        if (requestBeta && (!ReadyToStart() || !SameSpeed()))
            return Fail("Drive state changed during beta confirmation.");
        std::cout << "  CL9P jitter readings in raw units. One CD second per request.\n"
                  << (r.BetaEnabled() ? "  Beta snapshot after every CD second.\n" :
                                         "  Beta unavailable in jitter-only mode.\n")
                  << "  Firmware controls speed. Use Cancel to stop after the current second.\n"
                  << "  Scanning " << scanSeconds << " whole CD seconds, omitting "
                  << r.totalSectors-scanSeconds*frames << " trailing sectors.\n";
        if (scanSeconds<r.totalSeconds)
            std::cout << "  CL9P ends at absolute 79:59. Only a partial scan can be saved.\n";
        std::cout << "  Jitter peaks get silence checks. Every whole second gets 0x6C and Q CRC checks.\n"
                  << "  Raw P-W reads check sustained disturbances and rotation patterns after servo cleanup.\n"
                  << "  Temporary PLDS mode may be used. AccurateRip checks every audio track with a reference.\n";
        Progress(r,0);
        std::vector<DWORD> gaps;
        // Preserve the CSV contract on cancellation or failure. Only the
        // contiguous, verified prefix can be exported as a partial scan.
        auto incomplete=[&] {
            DWORD prefix=0;
            while (prefix<r.samples.size() && r.samples[prefix].lba==prefix*frames) ++prefix;
            r.samples.resize(prefix);
            r.cl9pBlocks.resize(prefix);
            r.covered=prefix*frames;
            std::cout << "\n";
            return false;
        };
        for (DWORD done=0;done<scanSeconds;) {
            // FF uses an inclusive end. Both modes address exactly one second.
            // Permit at most five isolated CD-R gaps. Do not keep going if
            // the drive cannot get started or cannot resolve adjacent seconds.
            const bool canDefer=cdr && done && done+1<scanSeconds && gaps.size()<5 &&
                                (gaps.empty() || gaps.back()+1<done);
            bool deferred=false;
            if (!unchanged() || g_interrupt.IsInterrupted()) return incomplete();
            if (!ReadInterval(offset+done,1,canDefer ? &deferred : nullptr)) {
                if (!deferred) return incomplete();
                gaps.push_back(done);
            }
            ++done;
            // Per-second scans can take hours. Preview the first minute and
            // three milestones, after the controls have been restored.
            if (preview && !deferred && scanSeconds>=240 && done<scanSeconds &&
                (done==60 || 4*done/scanSeconds!=4*(done-1)/scanSeconds))
                preview(r);
            if (!deferred && r.samples.size()<r.totalSeconds) Progress(r,r.samples.size()-1);
        }
        for (const DWORD gap:gaps) {
            if (!unchanged() || g_interrupt.IsInterrupted()) return incomplete();
            if (!ReadInterval(gap+offset,1,nullptr,true)) return incomplete();
            // Gaps are visited in ascending order. Insert the new pair at
            // its disc address, keeping beta with its original jitter block.
            std::rotate(r.samples.begin()+gap,r.samples.end()-1,r.samples.end());
            std::rotate(r.cl9pBlocks.begin()+gap,r.cl9pBlocks.end()-1,r.cl9pBlocks.end());
            for (DWORD i=gap;i<r.samples.size();++i) r.samples[i].blockIndex=i;
            if (r.samples.size()<r.totalSeconds) Progress(r,gap);
        }
        if (!unchanged() || g_interrupt.IsInterrupted()) return false;
        if (scanSeconds<r.totalSeconds) {
            std::cout << "\n";
            return Fail("Reached the CL9P limit at absolute 79:59. Unscanned trailing sectors = "+
                        std::to_string(r.totalSectors-r.covered)+".");
        }
        for (size_t i=0;i<r.samples.size();++i) {
            const int raw=r.samples[i].jitter;
            if (raw>r.maxJitter) {
                r.maxJitter=raw;
                r.maxJitterSampleIndex=int(i);
            }
            r.totalJitter+=raw;
        }
        r.avgJitter=double(r.totalJitter)/r.samples.size();
        if (!CheckPeaks(drive,r,unchanged,cdr ? &disc : nullptr) || !CheckOptical(caps,disc) ||
            !CheckTracks(drive,disc,r,unchanged,cdr) || !unchanged() || g_interrupt.IsInterrupted()) {
            std::cout << "\n";
            return false;
        }
        r.completed=true;
        Progress(r,gaps.empty() ? r.samples.size()-1 : gaps.back());
        std::cout << "\n";
        return true;
    }
};
} // namespace Cl9pJitter
