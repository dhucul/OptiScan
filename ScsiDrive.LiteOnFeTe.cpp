// Experimental LiteOn FE/TE transport. The command roles below match the
// existing implementation. Neither the field mapping nor units are calibrated.
#define NOMINMAX
#include "ScsiDrive.h"
#include "CdScanInterval.h"
#include "LiteOnPacketChecks.h"
#include "DriveSettingsGuard.h"
#include "DriveCapabilityParsing.h"
#include "Cl9pRawPW.h"
#include <iostream>
#include <sstream>

namespace {
// GuiSink reads a percentage from each carriage-return line and drives
// the native 0..1000 meter. Truncate so even the last partial step stays
// below 100% until the scan has finished and the drive has been restored.
void ReportSweepProgress(DWORD done,DWORD total,size_t samples,const Cl99Servo::Window* row) {
    // Reserve 80-90% for localized rescans and 90-100% for audio verification.
    const auto tenths=800ULL*done/total;
    std::ostringstream line;
    line << "\r  " << tenths/10 << '.' << tenths%10 << "%  " << done << '/' << total
         << " Q sectors  Samples " << samples;
    if (row) {
        const auto& point=row->points.back();
        line << "  0x75=" << int(row->reply.reading.s75) << "  0x24=" << int(row->reply.reading.s24)
             << "  0x6C=" << row->signal.level << "  Span=";
        if (point.positioned) line << point.span;
        else line << "n/a";
    }
    std::cout << line.str() << std::flush;
}

DWORD ServoAddress(DWORD first, DWORD last) {
    // Sector zero is still read as audio. Only the vendor address must
    // be nonzero, and it must stay inside this interval.
    return first ? first : (last ? 1UL : 0UL);
}

std::string ReadFailures(const BalanceProbeEvidence* evidence, size_t before) {
    std::string text;
    if (!evidence) return text;
    for (size_t i=before; i<evidence->faults.size(); ++i) {
        const auto& f=evidence->faults[i];
        text+=" READ CD at LBA "+std::to_string(f.at);
        if (f.shortTransfer) text+=" short transfer.";
        else if (f.key==0xff) text+=" failed without usable SCSI sense data.";
        else text+=LiteOnReadback::SenseText(f.key,f.asc,f.ascq)+".";
    }
    return text;
}

// READ CD, formatted Q only. A frame can contain a catalogue number or
// ISRC instead of position. Require a majority of CRC-checked positions
// close to their requested slots, using the pregap reader's four-frame limit.
bool ValidQChecksum(const BYTE* q) {
    // A zero-filled slot is missing, but 0000 is a valid checksum for
    // some populated Q frames (including an inverted raw CRC of FFFF).
    if (std::all_of(q,q+12,[](BYTE b){return b==0;})) return false;
    const unsigned stored=q[10]*256u+q[11], crc=SubchannelCRC16(q,10);
    return stored==crc || stored==(crc^0xffffu);
}

bool MatchQ(const BYTE* q,DWORD requested,DWORD& absolute) {
    auto bcd=[](BYTE b) { return b<0xa0 && (b&15)<10; };
    if ((q[0]&0x4f)!=1 || !q[1] || !bcd(q[1]) || !bcd(q[2]) ||
        !bcd(q[7]) || !bcd(q[8]) || !bcd(q[9]) || q[8]>=0x60 || q[9]>=0x75)
        return false;
    const DWORD frames=BcdToBin(q[7])*4500u+BcdToBin(q[8])*75u+BcdToBin(q[9]);
    if (frames<150) return false;
    absolute=frames-150;
    return (std::max)(absolute,requested)-(std::min)(absolute,requested)<=4;
}

template<class Read>
bool ReadQInterval(Read& read,DWORD at,DWORD count,Cl99Servo::Window& row,std::string& detail,
                   std::uint32_t& badCrc,Cl99Servo::OpticalCheck* optical=nullptr,
                   std::uint32_t* retryCount=nullptr) {
    constexpr DWORD block=150;
    if (optical && count!=optical->qFailures.size()) return false;
    alignas(16) std::array<BYTE,block*16> buffer{};
    while (count) {
        // Balance the final two transfers to avoid tiny trailing blocks.
        const DWORD size=count<=block ? count : (std::min)(block,(count+1)/2);
        BYTE cmd[12]{0xbe,0,0,BYTE(at>>16),BYTE(at>>8),BYTE(at),0,0,BYTE(size),0,2};
        auto data=std::span(buffer).first(size*16);
        DWORD hits=0,first=0,last=0,failed=0;
        bool shifted;
        for (int attempt=0;attempt!=2;++attempt) {
            if (attempt && retryCount) ++*retryCount;
            if (!read(cmd,data,"READ CD (Q only)")) return false;
            hits=failed=0;
            shifted=false;
            for (DWORD i=0;i<size;++i) {
                DWORD position=0;
                const auto* q=buffer.data()+16*i;
                if (!ValidQChecksum(q)) { ++failed; continue; }
                if (!MatchQ(q,at+i,position)) {
                    if (optical && (q[0]&15)==1) shifted=true;
                    continue;
                }
                // Broad positioning allows drift. An exact CRC vote does not.
                if (optical && position!=at+i) shifted=true;
                if (!hits) first=position;
                last=position;
                ++hits;
            }
            if (!shifted && hits>size/2) break;
        }
        if (shifted) {
            detail="Shifted Q positions at LBA "+std::to_string(at)+".";
            return false;
        }
        if (hits<=size/2) {
            detail="Too few valid Q positions at LBA "+std::to_string(at)+" ("+
                std::to_string(hits)+" of "+std::to_string(size)+").";
            return false;
        }
        // Only the final accepted block can vote for this visit. Blank slots
        // mean missing data, not a reproducible checksum failure.
        if (optical) {
            for (DWORD i=0;i<size;++i) {
                const BYTE* q=buffer.data()+16*i;
                if (std::all_of(q,q+12,[](BYTE b){return b==0;})) return true;
            }
            ++optical->qVisits;
            for (DWORD i=0;i<size;++i)
                if (!ValidQChecksum(buffer.data()+16*i)) ++optical->qFailures[i];
        }
        if (!row.qMatches) row.firstQ=first;
        row.lastQ=last;
        row.qMatches+=hits;
        badCrc+=failed;
        at+=size;
        count-=size;
    }
    return true;
}

template<class Read>
bool CurrentPosition(Read& read,std::uint32_t& lba,BYTE& track,bool& onAudio,std::string& detail) {
    BYTE cmd[10]{0x42,0,0x40,1,0,0,0,0,16,0};
    alignas(16) std::array<BYTE,16> p{};
    if (!read(cmd,p,"READ SUB-CHANNEL (current position)")) return false;
    lba=(DWORD(p[8])<<24)|(DWORD(p[9])<<16)|(DWORD(p[10])<<8)|p[11];
    track=p[6];
    // READ SUB-CHANNEL returns ADR in the high nibble and CONTROL in
    // the low nibble, the opposite order to the formatted Q frame.
    onAudio=track!=0xaa && !(p[5]&4);
    if (p[2] || p[3]!=12 || p[4]!=1 || (p[5]>>4)!=1 || !track ||
        (track>99 && track!=0xaa) || lba>=450000) {
        detail="Invalid current-position response from the drive.";
        return false;
    }
    return true;
}

template<class Read>
bool SignalRoute(Read& read,std::string& detail,Cl99Servo::Signal6C& signal) {
    // F1 02 returns a zero-extended register byte. Do not reprogram the mux.
    constexpr std::array<unsigned,7> addresses{0x57f9,0x5968,0x58d2,0x576a,0x5734,0x5733,0x577b};
    std::array<unsigned,addresses.size()> v{};
    for (size_t i=0;i<addresses.size();++i) {
        const auto reg=addresses[i];
        BYTE cmd[10]{0xf1,2,0,0,BYTE(reg>>8),BYTE(reg),1};
        alignas(16) std::array<BYTE,4> data{};
        if (!read(cmd,data,"Signal monitor check")) return false;
        if (data[0] || data[1] || data[2]) {
            detail="Invalid signal monitor register response.";
            return false;
        }
        v[i]=data[3];
    }
    if (v[0]!=0x6c || v[1]!=0x20) {
        detail="Route 0x22 is not set to monitor 0x6C. No routing changes were made.";
        return false;
    }
    signal.gains={((v[2]&15)<<8)|v[3],((v[4]&15)<<8)|v[5],((v[2]>>4)<<8)|v[6]};
    return true;
}

// This runs inside the existing CL9P PLDS session, before audio checks.
// No speed setup, calibration, manual result selection or audio reads.
template<class Read,class Control,class CleanupRead,class Current>
bool RescanMonitors(Cl99Servo::Sweep& sweep,Cl99Servo::Snapshot& status,
                    Read& read,Control& control,CleanupRead& cleanupRead,Current& current) {
    using namespace Cl99Servo;
    auto& detail=status.detail;
    const bool opticalOnly=sweep.fullOptical;
    constexpr unsigned addresses[]={0x57f8,0x57f9,0x57fa,0x57fc,0x57fd,0x5756,0x55db,0x55dc,
        0x5967,0x5968,0x5969,0x596a,0x5906,0x59c0,0x55e0,0x5741,0x5743,0x5745,0x5746,0x5748};
    using State=std::array<BYTE,std::size(addresses)>;
    auto reg=[](auto& io,unsigned addr,BYTE& v) {
        BYTE cmd[10]{0xf1,2,0,0,BYTE(addr>>8),BYTE(addr),1};
        alignas(16) std::array<BYTE,4> b{};
        if (!io(cmd,b,"Monitor readback") || b[0] || b[1] || b[2]) return false;
        v=b[3];
        return true;
    };
    auto state=[&](auto& io,State& s) {
        for (size_t k=0;k<s.size();++k) if (!reg(io,addresses[k],s[k])) return false;
        return true;
    };
    BYTE cfg[10]{0xf1,6,0,7,0x40,0,0,0,0x20,0};
    alignas(16) std::array<BYTE,8192> saved{},check{};
    State original{};
    if (!read(cfg,saved,"Rescan configuration") || !CanRead(saved) || !state(read,original) ||
        original[0]!=0x24 || original[1]!=0x6c || original[2]!=0x75 || original[3] || original[4] ||
        original[8]!=0x20 || original[9]!=0x20 || original[10]!=0x20 ||
        (original[12]&128) || (original[13]&4)) {
        if (!current()) return false;
        sweep.rescans.clear();
        sweep.rescanNote="Per-second scan skipped. Could not verify the default monitor settings.";
        detail.clear();
        return true;
    }
    auto verify=[&](auto& io,bool focus) {
        State actual{},expected=original;
        if (focus) expected[2]=0x24;
        return state(io,actual) && actual==expected && io(cfg,check,"Rescan configuration") && check==saved;
    };
    auto select=[&](bool focus) {
        BYTE cmd[12]{0xdf,0,9,0x59,2,0x24,0x6c,BYTE(focus?0x24:0x75),0,0,0,0};
        return control(cmd);
    };
    bool switched=false;
    auto restore=[&]() {
        if (!switched) return true;
        // An interrupted read must not bypass restoration on the original handle.
        for (int retry=0;retry<2;++retry) {
            if (select(false) && verify(cleanupRead,false)) {
                switched=false;
                return true;
            }
        }
        return false;
    };
    auto* qRetries=opticalOnly ? &sweep.formattedQRetries : nullptr;
    auto position=[&](DWORD at,bool& matched,DWORD count=32) {
        Window w;
        std::uint32_t bad=0;
        std::string qDetail;
        matched=ReadQInterval(read,at,count,w,qDetail,bad,nullptr,qRetries);
        // Poor Q checksums may prevent positioning on a damaged section.
        // Transport failures and medium changes must stop the rescan.
        return matched || (!qDetail.empty() && current());
    };
    auto visit=[&](RescanSecond& sec,unsigned ch,unsigned pass,int& lead) {
        const int start=int(sec.lba),limit=int(sweep.total);
        const bool focus=ch==FocusSpan,level=ch==SignalLevel;
        // At LBA zero we cannot start the anchor earlier to compensate for
        // read-ahead. A 32-sector read can put the end of the span past 74.
        // Leave room for the monitor, then try a shorter read for overshoot
        // and longer ones if the opening Q frames cannot establish position.
        constexpr std::array<DWORD,4> firstCounts{8,4,16,32};
        const bool opening=opticalOnly && !start;
        for (size_t retry=0;retry<firstCounts.size();++retry) {
            bool matched=false;
            if (retry) {
                // The reset and anchor together make one positioning retry.
                if (opticalOnly) ++sweep.positionRetries;
                // A cache hit may leave the head at the last measurement.
                const int reset=start<limit/2 ? (std::min)(limit-32,start+3000) : (std::max)(0,start-3000);
                if (!position(reset,matched)) return false;
            }
            const int anchor=opening ? 0 : std::clamp(start-lead,0,limit-32);
            if (!position(anchor,matched,opening ? firstCounts[retry] : 32)) return false;
            if (!matched) continue;
            Signal6C signal;
            BYTE slot=0,route=0;
            if (!SignalRoute(read,detail,signal) || !reg(read,0x57fa,slot) ||
                !reg(read,0x5969,route) || slot!=(focus?0x24:0x75) || route!=0x20) return false;
            std::uint32_t before=0,after=0;
            BYTE track=0;
            bool audio=false;
            if (!CurrentPosition(read,before,track,audio,detail)) return false;
            if (!audio || before<sec.lba || before>=sec.lba+75) {
                if (audio && int(before)-anchor>20 && int(before)-anchor<105)
                    lead=std::clamp(int(before)-anchor-6,0,96);
                continue;
            }
            BYTE cmd[12]{0xdf,0,9,0x59,0xa0,BYTE(ch<SignalSpan?0x23:0x22),BYTE(level?0x89:0x88),5,1};
            alignas(16) std::array<BYTE,2> data{};
            if (!read(cmd,data,"Per-second monitor") || !CurrentPosition(read,after,track,audio,detail)) return false;
            int value=data[0]*256+data[1];
            if (level) value=512+(value>=32768 ? value-65536 : value);
            if (value<0 || value>1023) return false;
            if (!audio || after<=before || after-before>=100) continue;
            // Center the first pass. Offset the other two only when the
            // measured advance leaves room within this same CD second.
            const int slack=(std::max)(0,32-int(after-before+1)/2);
            const int center=37+(pass==1?-slack:pass==2?slack:0);
            lead=std::clamp(lead+int((before+after)/2)-start-center,-15,96);
            if (after<sec.lba+75) {
                sec.channels[ch][pass]={value,before,after};
                return true;
            }
        }
        return true; // no valid bracket: keep the explicit missing value
    };

    size_t total=0,done=0;
    for (const auto& group:sweep.rescans) total+=group.seconds.size()*Visits*(opticalOnly ? 2 : MonitorCount+1);
    auto progress=[&](unsigned pass,const char* label,std::uint32_t lba) {
        const size_t start=opticalOnly ? 850 : 800;
        const auto tenths=start+(900-start)*++done/total;
        std::cout << "\r  " << tenths/10 << '.' << tenths%10 << "%  Rescan " << done << '/'
                  << total << "  Pass " << pass+1 << "/3  " << label
                  << "  LBA " << lba << "    " << std::flush;
    };
    constexpr const char* labels[]={"FE","TE","0x6C span","0x6C level"};
    std::cout << "\n  Per-second rescans of " << sweep.rescans.size()
              << (opticalOnly ? " areas. Three 0x6C and Q CRC passes, original routing.\n" :
                                " areas. Three passes with temporary monitor selection.\n");
    auto run=[&] {
        for (auto& group:sweep.rescans) {
            for (unsigned pass=0;pass<Visits;++pass) {
                for (auto ch:{SignalSpan,TrackingSpan,FocusSpan,SignalLevel}) {
                    if (opticalOnly && ch!=SignalSpan) continue;
                    if (!verify(read,false) || !current()) return false;
                    const bool focus=ch==FocusSpan;
                    if (focus) {
                        switched=true;
                        if (!select(true) || !verify(read,true)) return false;
                    }
                    int lead=54;
                    for (size_t i=0;i<group.seconds.size();++i) {
                        // Descending visits reduce stale read-ahead positions.
                        auto& sec=group.seconds[group.seconds.size()-1-i];
                        if (!visit(sec,ch,pass,lead)) return false;
                        progress(pass,labels[ch],sec.lba);
                        if (i%8==7 && !verify(read,focus)) return false;
                    }
                    if (!restore() || !verify(read,false)) return false;
                }
                // Check the same requested Q slots once per pass. The regular
                // positioning reads use separate, adaptive anchors.
                for (auto& sec:group.seconds) {
                    Window w;
                    std::uint32_t bad=0;
                    std::string qDetail;
                    if (!ReadQInterval(read,sec.lba,75,w,qDetail,bad,&sec.optical,qRetries) &&
                        (qDetail.empty() || !current())) return false;
                    progress(pass,"Q CRC",sec.lba);
                }
            }
            AnalyzeOptical(group,opticalOnly);
        }
        return true;
    };
    DriveSettingsGuard guard(restore);
    const bool ok=run();
    if (!guard.Finish() || !verify(cleanupRead,false)) {
        status.cleanupFailed=true;
        detail="Could not verify original servo settings. Power cycle the drive before further use.";
        return false;
    }
    if (!current()) return false;
    if (!ok) {
        sweep.rescans.clear();
        sweep.rescanNote="Per-second scan stopped. "+(detail.empty()?std::string("Monitor check failed."):detail);
        detail.clear();
    }
    std::cout << "\n  Original monitor settings and configuration verified.\n";
    return true;
}

// READ DISC INFORMATION distinguishes an empty session from a partially
// recorded disc. Cross-check track 1 and the binary last lead-out before
// seeking. The CL9P CD-R reports two fewer free blocks than the lead-out.
template<class Read>
bool BlankGeometry(Read& read,Cl99Servo::BlankSweep& plan,std::string& detail) {
    BYTE profileCmd[10]{0x46,2,0,0,0,0,0,0,8};
    BYTE infoCmd[10]{0x51,0,0,0,0,0,0,0,34};
    BYTE trackCmd[10]{0x52,1,0,0,0,1,0,0,36};
    std::array<BYTE,8> profile{};
    std::array<BYTE,34> info{};
    std::array<BYTE,36> track{};
    using DriveCapabilityParsing::ReadBE16;
    using DriveCapabilityParsing::ReadBE32;
    if (!read(profileCmd,profile,"GET CONFIGURATION")) return false;
    const auto length=ReadBE32(profile.data());
    const auto type=ReadBE16(profile.data()+6);
    if (length<4 || length>65535 || length%4 || (type!=9 && type!=10)) {
        detail="Blank FE/TE requires a CD-R or CD-RW.";
        return false;
    }
    if (!read(infoCmd,info,"READ DISC INFORMATION")) return false;
    if (ReadBE16(info.data())!=32+8*info[33] || info[2]!=(type==10 ? 0x10 : 0) ||
        info[3]!=1 || info[4]!=1 || info[9]!=0 || info[20] || info[21]>=100 ||
        info[22]>=60 || info[23]>=75) {
        detail="The drive did not confirm an empty CD with a valid lead-out.";
        return false;
    }
    const unsigned end=(info[21]*60+info[22])*75+info[23];
    if (!read(trackCmd,track,"READ TRACK INFORMATION")) return false;
    const auto sectors=ReadBE32(track.data()+24);
    if (ReadBE16(track.data())<34 || track[2]!=1 || track[3]!=1 || track[32] || track[33] ||
        !(track[6]&0x40) || (track[7]&3)!=1 || ReadBE32(track.data()+8) ||
        ReadBE32(track.data()+12) || ReadBE32(track.data()+16)!=sectors ||
        sectors<9000 || sectors>449850 || sectors+150>end || end-sectors-150>75) {
        detail="Inconsistent blank-track status, free space or lead-out.";
        return false;
    }
    if (plan.sectors && (plan.sectors!=sectors || plan.rewritable!=(type==10))) {
        detail="Blank disc geometry changed during the servo scan.";
        return false;
    }
    plan.rewritable=type==10;
    plan.sectors=sectors;
    return true;
}

template<class Read,class Sample,class Seek>
bool ScanBlank(Cl99Servo::BlankSweep& plan,Cl99Servo::Snapshot& result,
               Read& read,Sample& sample,Seek seek) {
    if (!BlankGeometry(read,plan,result.detail)) return false;
    std::cout << "  Blank " << (plan.rewritable ? "CD-RW" : "CD-R") << ", " << plan.sectors
              << " free sectors. Sampling " << plan.Count() << " positions at drive-controlled speed.\n"
              << "  Temporary PLDS mode may be used. Cancel stops after the current command.\n";
    plan.rows.reserve(plan.Count());
    // Negotiate the existing guarded readback before asking for position.
    // The initial observation has no bracket, so it is never plotted.
    if (!seek(0) || !sample(nullptr,0,0)) return false;
    std::vector<BYTE> buffer(32768);
    auto position=[&](unsigned& lba) {
        BYTE cmd[12]{0xdf,2,9};
        // CL9P transfers 128 bytes even though the useful MSF is only
        // three bytes. A short request caused an I/O error on hardware.
        if (!read(cmd,buffer,"DF 02 09 position",128)) return false;
        auto decoded=Cl99Servo::BlankPosition({buffer.data(),128});
        if (!decoded || *decoded>=plan.sectors) {
            result.detail="Invalid or out-of-range blank CD position.";
            return false;
        }
        lba=*decoded;
        return true;
    };
    for (unsigned i=0;i<plan.Count();++i) {
        const unsigned target=plan.Target(i);
        unsigned start=0,end=0;
        if (!seek(target) || !position(start)) return false;
        if (start+75<target || start>target+75 || (i && start<=plan.rows.back().after)) {
            result.detail="Blank CD position did not follow the seek to LBA "+std::to_string(target)+".";
            return false;
        }
        if (!sample(nullptr,0,0) || !position(end)) return false;
        if (end<=start || end-start>plan.margin) {
            result.detail="No credible forward motion during blank CD measurement at LBA "+
                          std::to_string(target)+".";
            return false;
        }
        plan.rows.push_back({target,start,end,*result.reply});
        const auto tenths=990*(i+1)/plan.Count();
        std::cout << "\r  " << tenths/10 << '.' << tenths%10 << "%  Sample " << i+1 << '/'
                  << plan.Count() << "  LBA " << start << '-' << end
                  << "  FE " << int(result.reply->reading.s24) << "  TE " << int(result.reply->reading.s75)
                  << "     " << std::flush;
    }
    return true;
}

}

// Menu 20 and CL99 use one observation. Menu 33 on CL9P uses one
// session for audio Q or for blank-disc seeks. Neither changes speed.
Cl99Servo::Snapshot ScsiDrive::ReadIhasServo(const DriveCapabilities& caps,
                                            const std::function<bool()>& current,
                                            Cl99Servo::Sweep* sweep,Cl99Servo::BlankSweep* blank) {
    Cl99Servo::Snapshot result;
    result.firmware=caps.firmware;
    const bool opticalOnly=sweep && sweep->fullOptical;
    if (!Cl99Servo::IsIhas124F(caps.model) || caps.vendor!="ATAPI" ||
        (caps.firmware!="CL99" && caps.firmware!="CL9P")) {
        result.detail="Unverified iHAS124 F identity or firmware. Servo commands skipped.";
        return result;
    }
    if (blank) {
        *blank={};
        if (sweep || caps.firmware!="CL9P") {
            result.detail="Blank CD sampling requires an iHAS124 F with CL9P firmware.";
            return result;
        }
    }
    if (sweep) {
        sweep->windows.clear();
        sweep->rescans.clear();
        sweep->rescanNote.clear();
        sweep->rotation={};
        sweep->rawRetries=sweep->formattedQRetries=sweep->positionRetries=0;
        sweep->total=sweep->covered=0;
        DWORD next=0;
        for (const auto& [first,last]:sweep->ranges) {
            if (first<next || first>last || last>=449850) {
                result.detail="Invalid audio range in the servo scan.";
                return result;
            }
            sweep->total+=last-first+1;
            next=last+1;
        }
        if (!sweep->total || caps.firmware!="CL9P") {
            result.detail="A CL9P drive and a valid audio range are required.";
            return result;
        }
        if (opticalOnly) {
            if (sweep->ranges.size()!=1 || sweep->ranges.front().first || sweep->total<75) {
                result.detail="Optical checks require one continuous audio range.";
                return result;
            }
            std::vector<bool> flags(sweep->total/75);
            for (auto lba:sweep->jitterPeaks) {
                if (lba%75 || lba/75>=flags.size()) {
                    result.detail="Jitter peak outside whole audio seconds.";
                    return result;
                }
                flags[lba/75]=true;
            }
            // One continuous group preserves runs across all window boundaries.
            auto& seconds=sweep->rescans.emplace_back().seconds;
            seconds.resize(flags.size());
            for (unsigned i=0;i<seconds.size();++i) {
                seconds[i].lba=75*i;
                seconds[i].flagged=flags[i];
            }
        }
    }
    if (m_feTe.active || m_jitter.active || m_liteonScanActive) {
        result.detail="A drive scan is already active.";
        return result;
    }
    LiteOnFeTeStop();
    const auto session=OpenSession();
    auto ready=[&] {
        return IsOpen() && OpenSession()==session && !MonitoredReadStopped();
    };
    auto valid=[&] {
        if (ready() && current && current() && ready()) return true;
        result.detail="Cancelled or drive/disc changed.";
        return false;
    };
    ScsiCommandSense sense;
    auto read=[&](auto& cdb,auto& data,const char* label,DWORD expected=0) {
        if (!valid()) return false;
        sense={};
        DWORD bytes=0;
        const DWORD length=static_cast<DWORD>(data.size());
        const bool ok=SendSCSIWithDetails(cdb,sizeof(cdb),data.data(),length,sense,true,10,&bytes);
        if (!valid()) return false;
        if (!ok || sense.response) {
            result.detail=std::string(label)+LiteOnReadback::CommandFailure(sense);
            return false;
        }
        if (!expected) expected=length;
        if (bytes==expected) return true;
        result.detail=std::string(label)+" returned "+std::to_string(bytes)+
                      " of "+std::to_string(expected)+" bytes.";
        return false;
    };
    auto mode=[&](bool enable) {
        BYTE cmd[12]{0xf3,0,'P','L','D','S','V','U','C',BYTE(enable ? 0x80 : 0)};
        ScsiCommandSense status;
        return IsOpen() && OpenSession()==session &&
            SendSCSIWithDetails(cmd,12,nullptr,0,status,false,10,nullptr) && !status.response;
    };
    DriveSettingsGuard restore([&] { return !result.temporaryMode || mode(false); });
    BYTE configCmd[10]{0xf1,6,0,7,0x40,0,0,0,0x20,0};
    BYTE traceCmd[10]{0xf1,6,0,7,0,0,0,0,0x40,0};
    BYTE sampleCmd[12]{0xdf,8,2};
    alignas(16) std::array<BYTE,8192> config{};
    alignas(16) std::array<BYTE,16384> before{},after{};
    alignas(16) std::array<BYTE,4> packet{};
    bool firstCommand=true;
    auto vendorRead=[&](auto& cdb,auto& data,const char* label) {
        if (read(cdb,data,label)) return true;
        // Only an explicit unsupported opcode on the first observation
        // can negotiate PLDS. Never retry a short transfer or position error.
        if (!firstCommand || result.temporaryMode || caps.firmware!="CL9P" ||
            !sense.Rejected() || sense.malformed || sense.asc!=0x20 || sense.ascq!=0 || !valid())
            return false;
        result.temporaryMode=true;
        if (!mode(true)) {
            result.detail+=" Temporary PLDS mode unavailable.";
            return false;
        }
        result.detail.clear();
        return read(cdb,data,label);
    };
    auto readSpan=[&](Cl99Servo::SpanPoint& p) {
        BYTE cmd[12]{0xdf,0,9,0x59,0xa0,0x22,0x88,5,1};
        alignas(16) std::array<BYTE,2> data{};
        if (!read(cmd,data,"0x6C span")) return false;
        p.span=data[0]*256+data[1];
        if (p.span>1023) {
            result.detail="Signal span outside its 10-bit range.";
            return false;
        }
        bool endsOnAudio=false;
        if (!CurrentPosition(read,p.after,p.endTrack,endsOnAudio,result.detail)) return false;
        p.onAudio=p.onAudio && endsOnAudio;
        return true;
    };
    auto sample=[&](Cl99Servo::Window* row,DWORD first,DWORD last) {
        if (!read(configCmd,config,"Configuration check")) return false;
        if (!Cl99Servo::CanRead(config)) {
            result.detail="Configuration guard failed. Servo commands skipped.";
            return false;
        }
        if (row) {
            const DWORD lead=(std::min)(last-row->start+1,32UL);
            const DWORD expected=row->start+lead;
            auto& point=row->points.front();
            for (unsigned attempt=0;;++attempt) {
                if (!SignalRoute(read,result.detail,row->signal) ||
                    !CurrentPosition(read,row->before,row->beforeTrack,point.onAudio,result.detail)) return false;
                if (point.onAudio && row->before>=first && row->before<=last &&
                    row->before+75>=expected && row->before<=expected+75) break;
                // Some first Q reads hit cached data while the drive reports
                // an old position. Re-anchor once within this same audio range,
                // before any measurement. Count only the final 32-frame read.
                if (attempt || row->start!=first || last-first<750 || row->beforeTrack==0xaa) {
                    result.detail="Inconsistent drive position at host LBA "+std::to_string(row->start)+
                        " (reported "+std::to_string(row->before)+").";
                    return false;
                }
                std::cout << "\n  Stale starting position. Retrying with Q metadata inside the audio range.\n";
                Cl99Servo::Window probe;
                std::uint32_t ignored=0;
                if (!ReadQInterval(read,last-31,32,probe,result.detail,ignored)) return false;
                row->firstQ=row->lastQ=row->qMatches=row->points.front().badCrc=0;
                if (!ReadQInterval(read,first,lead,*row,result.detail,row->points.front().badCrc)) return false;
            }
            // Capture the level near the Q reference, before the much longer
            // servo command can reach lead-out. No manual result selector writes.
            BYTE levelCmd[12]{0xdf,0,9,0x59,0xa0,0x22,0x89,5,1};
            point.before=row->before;
            point.track=row->beforeTrack;
            point.gains=row->signal.gains;
            alignas(16) std::array<BYTE,2> level{};
            if (!vendorRead(levelCmd,level,"0x6C midpoint") || !readSpan(point)) return false;
            if (!point.onAudio || point.after>last) {
                result.detail="Drive left the selected audio range before the FE/TE measurement.";
                return false;
            }
            if (point.after<point.before) {
                result.detail="Drive moved backwards during the first span at host LBA "+
                    std::to_string(row->start)+".";
                return false;
            }
            const int raw=level[0]*256+level[1];
            row->signal.level=512+(raw>=0x8000 ? raw-65536 : raw);
            row->signal.span=point.span;
            if (!row->signal.Valid()) {
                result.detail="Signal monitor result outside its 10-bit range.";
                return false;
            }
        }
        if (!read(traceCmd,before,"Initial trace")) return false;
        const auto start=GetTickCount64();
        if (!vendorRead(sampleCmd,packet,"DF 08 02")) return false;
        if (row) row->elapsedMs=DWORD(GetTickCount64()-start);
        firstCommand=false;
        if (row) {
            bool onAudio=false;
            if (!CurrentPosition(read,row->after,row->afterTrack,onAudio,result.detail)) return false;
            if (!onAudio && !row->Boundary(last)) {
                result.detail="Drive reported a data track inside the selected audio range.";
                return false;
            }
        }
        if (!read(traceCmd,after,"Final trace")) return false;
        const auto reply=Cl99Servo::DecodeKnownDf0802(packet);
        if (!reply || !Cl99Servo::NewTraceMatches(before,after,reply->reading)) {
            result.detail="DF 08 02 returned four bytes without a new matching servo trace.";
            return false;
        }
        if (row) row->reply=*reply;
        result.reply=reply;
        return true;
    };
    auto scan=[&]() {
        if (blank) {
            auto seek=[&](unsigned target) {
                if (!valid()) return false;
                BYTE cmd[10]{0x2b,0,0,BYTE(target>>16),BYTE(target>>8),BYTE(target)};
                ScsiCommandSense status{};
                if (!SendSCSIWithDetails(cmd,10,nullptr,0,status,false,10,nullptr) || status.response) {
                    result.detail="Blank CD seek failed at LBA "+std::to_string(target)+
                                  LiteOnReadback::CommandFailure(status);
                    return false;
                }
                return valid();
            };
            return ScanBlank(*blank,result,read,sample,seek);
        }
        if (!sweep) return sample(nullptr,0,0);
        if (opticalOnly) {
            // Establish ownership with the same first observation as menu 33.
            // No full DF 08 scan, FE/TE selector changes or trace reads.
            Cl99Servo::Signal6C signal;
            if (!read(configCmd,config,"Configuration check") || !Cl99Servo::CanRead(config)) {
                if (result.detail.empty()) result.detail="Configuration guard failed.";
                return false;
            }
            if (!SignalRoute(read,result.detail,signal)) return false;
            BYTE cmd[12]{0xdf,0,9,0x59,0xa0,0x22,0x89,5,1};
            alignas(16) std::array<BYTE,2> data{};
            if (!vendorRead(cmd,data,"0x6C midpoint")) return false;
            const int value=data[0]*256+data[1];
            if (value>=512 && value<65536-512) {
                result.detail="Invalid initial 0x6C midpoint.";
                return false;
            }
            return true;
        }
        ReportSweepProgress(0,sweep->total,0,nullptr);
        for (const auto& [first,last]:sweep->ranges) {
            for (DWORD at=first;at<=last;) {
                const DWORD remaining=last-at+1;
                const DWORD lead=(std::min)(remaining,32UL);
                Cl99Servo::Window row;
                row.start=at;
                row.points.emplace_back();
                if (!ReadQInterval(read,at,lead,row,result.detail,row.points.front().badCrc) ||
                    !sample(&row,first,last)) return false;
                if (!row.ForwardMotion()) {
                    result.detail="Inconsistent drive positions at host LBA "+std::to_string(at)+
                        " ("+std::to_string(row.before)+" to "+std::to_string(row.points.front().after)+
                        " to "+std::to_string(row.after)+").";
                    return false;
                }
                // CL9P takes ~2.44 s per pair. Adapt to its observed advance,
                // limiting spacing to 10-30 seconds of CD time. Traverse the
                // whole host interval, including any overlap with read-ahead.
                const DWORD stride=std::clamp<DWORD>(row.after-row.before,750,2250);
                row.sectors=remaining<=stride+75 ? remaining : stride;
                // Reuse the original sample at the first point. Read only
                // span at the intervening Q positions, never retrigger FE/TE.
                for (DWORD offset=0;offset<row.sectors;) {
                    const DWORD left=row.sectors-offset;
                    const DWORD size=left<225 ? left : 150;
                    auto& p=offset ? row.points.emplace_back() : row.points.front();
                    p.start=at+offset;
                    p.sectors=size;
                    const DWORD prefix=(std::min)(32UL,size);
                    if (offset) {
                        Cl99Servo::Signal6C route;
                        if (!ReadQInterval(read,p.start,prefix,row,result.detail,p.badCrc) ||
                            !SignalRoute(read,result.detail,route) ||
                            !CurrentPosition(read,p.before,p.track,p.onAudio,result.detail)) return false;
                        p.gains=route.gains;
                        if (!readSpan(p)) return false;
                    }
                    const DWORD anchor=p.start+prefix;
                    p.positioned=p.onAudio && p.before>=first && p.track==p.endTrack &&
                        p.before+75>=anchor && p.before<=anchor+75 &&
                        p.after>=p.before && p.after<=p.start+300 && p.after<=last;
                    if (!ReadQInterval(read,anchor,size-prefix,row,result.detail,p.badCrc)) return false;
                    offset+=size;
                    const DWORD done=sweep->covered+offset;
                    if (done<sweep->total)
                        ReportSweepProgress(done,sweep->total,sweep->windows.size()+1,&row);
                }
                sweep->covered+=row.sectors;
                at+=row.sectors;
                sweep->windows.push_back(std::move(row));
            }
        }
        return sweep->covered==sweep->total;
    };
    bool ok=scan();
    if (ok && sweep && valid()) {
        if (!opticalOnly) Cl99Servo::AnalyzeSpans(*sweep);
        if (!opticalOnly && sweep->requestRescan && sweep->ranges.size()==1 && sweep->ranges.front().first==0 &&
            sweep->ranges.front().second+1==sweep->total) Cl99Servo::PlanRescans(*sweep);
        if (!sweep->rescans.empty()) {
            if (!result.temporaryMode) {
                sweep->rescans.clear();
                sweep->rescanNote="Rescans require an OptiScan-owned PLDS session.";
            } else {
                auto control=[&](auto& cmd) {
                    ScsiCommandSense st{};
                    return IsOpen() && OpenSession()==session &&
                        SendSCSIWithDetails(cmd,sizeof(cmd),nullptr,0,st,false,10,nullptr) && !st.response;
                };
                auto cleanupRead=[&](auto& cmd,auto& data,const char*) {
                    ScsiCommandSense st{};
                    DWORD got=0;
                    return IsOpen() && OpenSession()==session &&
                        SendSCSIWithDetails(cmd,sizeof(cmd),data.data(),DWORD(data.size()),st,true,10,&got) &&
                        !st.response && got==data.size();
                };
                ok=RescanMonitors(*sweep,result,read,control,cleanupRead,valid);
            }
        }
    }
    if (!restore.Finish()) {
        result.cleanupFailed=true;
        result.detail="Could not restore PLDS mode. Power cycle the drive before further use.";
    }
    if (ok && !result.cleanupFailed && blank) ok=BlankGeometry(read,*blank,result.detail);
    if (ok && !result.cleanupFailed && sweep && !sweep->rescans.empty() && valid()) {
        // Raw metadata is optional. Keep a transport failure separate from
        // servo status, but never continue across unit attention or a swap.
        bool changed=false;
        auto stable=[&] { return !changed && valid(); };
        auto rawRead=[&](auto& cmd,auto& data,const char*) {
            ScsiCommandSense st{};
            DWORD got=0;
            const auto length=DWORD(data.size());
            const bool complete=SendSCSIWithDetails(cmd,sizeof(cmd),data.data(),length,st,true,10,&got);
            changed=st.key==6;
            return complete && !st.response && got==length;
        };
        if (!Cl9pRaw::Check(*sweep,rawRead,stable)) {
            result.rawInterrupted=true;
            result.detail="Raw subchannel comparison interrupted or medium changed.";
            sweep->rescans.clear();
            ok=false;
        }
    }
    if (opticalOnly) {
        if (!ok || result.cleanupFailed || !valid()) sweep->rescans.clear();
        return result;
    }
    if (!ok || result.cleanupFailed || !valid()) result.reply.reset();
    else if (sweep && sweep->rescans.empty() && sweep->rescanNote.empty()) {
        ReportSweepProgress(sweep->covered,sweep->total,sweep->windows.size(),&sweep->windows.back());
    }
    return result;
}

bool ScsiDrive::FeTeReady(const std::function<bool()>& current) {
    const auto stopped=[&] {
        return !IsOpen() || OpenSession()!=m_feTe.session || MonitoredReadStopped();
    };
    if (stopped() || (current && (!current() || stopped()))) {
        m_feTe.detail=g_interrupt.IsInterrupted() ? "Cancelled." : "Drive or disc changed.";
        return false;
    }
    return true;
}

bool ScsiDrive::FeTeCommand(bool init, DWORD address, FeTeSample& reply) {
    reply={};
    BYTE cdb[12]{0xdf,0x08};
    cdb[2]=init ? 0x01 : 0x02;
    if (init) cdb[4]=0x02; // CD mode, followed by the three-byte LBA
    else cdb[3]=0x01;     // readback, followed by the four-byte LBA
    for (int i=0; i<(init ? 3 : 4); ++i) cdb[7-i]=BYTE(address>>(8*i));

    ScsiCommandSense sense;
    const DWORD length=static_cast<DWORD>(reply.packet.size());
    const bool ok=SendSCSIWithDetails(cdb,12,reply.packet.data(),length,sense,true,10,&reply.bytes);
    // GOOD has no sense response. With recovered-error status, require
    // complete current sense before treating residual data as a reply.
    const bool accepted=ok && LiteOnReadback::AcceptReply(sense);
    if (accepted && reply.bytes==length) return true;

    std::ostringstream message;
    message << (m_feTe.confirmed ? "Scan " : "Trial ")
            << (init ? "initialization DF 08 01" : "readback DF 08 02")
            << " at LBA " << address;
    if (accepted) message << " returned " << reply.bytes << " of " << length << " bytes.";
    else message << LiteOnReadback::CommandFailure(sense);
    m_feTe.detail=message.str();
    return false;
}

bool ScsiDrive::FeTeInit(DWORD address, const std::function<bool()>& current) {
    if (!address) {
        m_feTe.detail="No nonzero FE/TE command address in the selected audio interval.";
        return false;
    }
    if (!FeTeReady(current)) return false;
    const std::string phase=m_feTe.confirmed ? "Scan" : "Trial";
    if (!SeekToLBA(address)) {
        m_feTe.detail=phase+" FE/TE seek failed at LBA "+std::to_string(address);
        if (m_lastSeekSenseKey && m_lastSeekSenseKey!=0xff)
            m_feTe.detail+=LiteOnReadback::SenseText(m_lastSeekSenseKey,m_lastSeekASC,m_lastSeekASCQ);
        m_feTe.detail+=".";
        return false;
    }
    if (!FeTeReady(current)) return false;
    const auto before=m_balanceReads ? m_balanceReads->faults.size() : 0;
    if (!LiteOnScanDriveHead(address,1,current)) {
        m_feTe.detail=phase+" FE/TE positioning failed at LBA "+std::to_string(address)+
            "."+ReadFailures(m_balanceReads,before);
        return false;
    }
    FeTeSample init;
    if (!FeTeReady(current) || !FeTeCommand(true,address,init) || !FeTeReady(current)) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    return FeTeReady(current);
}

bool ScsiDrive::FeTePacket(DWORD first, DWORD count, FeTeSample& sample,
                           const std::function<bool()>& current) {
    const DWORD address=ServoAddress(first,first+count-1);
    if (!address) {
        m_feTe.detail="No nonzero FE/TE address in the requested interval.";
        return false;
    }
    if (!LiteOnReadback::PositionedPacket(m_feTe,sample,first,count,address,"DF 08 02",[&] {
            return FeTeReady(current) && FeTeCommand(false,address,sample) && FeTeReady(current);
        })) return false;
    // Provisional unsigned BE16 fields. Preserve all raw bytes for validation.
    const auto& p=sample.packet;
    sample.fe=(int(p[4])<<8)|p[5];
    sample.te=(int(p[6])<<8)|p[7];
    return true;
}

bool ScsiDrive::SupportsLiteOnFeTe(DWORD first, DWORD last, const std::function<bool()>& current) {
    if (m_feTe.active || m_jitter.active || m_liteonScanActive) {
        m_feTe.detail="A drive scan is already active.";
        return false;
    }
    m_feTe={};
    m_feTe.session=OpenSession();
    if (first>last || last>=449850 || !last) {
        m_feTe.detail="No valid nonzero FE/TE address in the selected audio range.";
        return false;
    }
    if (!FeTeReady(current)) return false;
    if (!SupportsLiteOnScan(first,last,m_balanceReads,current)) {
        m_feTe.detail="LiteOn quality probe unavailable. No FE/TE command was tested.";
        return false;
    }
    // Use a separate warm-up position and restart at the first interval.
    // No positive or negative capability verdict is cached across scans.
    const DWORD trial=first+(std::min)(last-first,75UL);
    FeTeSample sample;
    if (!FeTeInit(trial,current) || !FeTePacket(trial,1,sample,current)) return false;
    m_feTe.trial=sample;
    m_feTe.confirmed=true;
    return true;
}

bool ScsiDrive::LiteOnFeTeStart(DWORD first, DWORD last, const std::function<bool()>& current) {
    if (m_feTe.active || m_jitter.active || m_liteonScanActive || first>last ||
        last>=449850 || !m_feTe.confirmed) {
        LiteOnFeTeStop();
        m_feTe.detail="A new FE/TE trial and valid audio range are required.";
        return false;
    }
    m_feTe.detail.clear();
    if (!FeTeInit(ServoAddress(first,last),current)) {
        LiteOnFeTeStop();
        return false;
    }
    m_feTe.cursor=first;
    m_feTe.last=last;
    m_feTe.active=true;
    return true;
}

bool ScsiDrive::LiteOnFeTePoll(FeTeSample& sample, bool& done, const std::function<bool()>& current) {
    sample={};
    done=false;
    if (!m_feTe.active) return false;
    const auto interval=CdScanInterval::At(m_feTe.cursor,m_feTe.last);
    if (!interval.sectors || !FeTeReady(current)) {
        LiteOnFeTeStop();
        return false;
    }
    const auto before=m_balanceReads ? m_balanceReads->faults.size() : 0;
    if (!LiteOnScanDriveHead(interval.startLba,interval.sectors,current)) {
        m_feTe.detail="Audio read failed at interval LBA "+std::to_string(interval.startLba)+
            ". Coverage is incomplete."+ReadFailures(m_balanceReads,before);
        LiteOnFeTeStop();
        return false;
    }
    if (!FeTePacket(interval.startLba,interval.sectors,sample,current)) {
        LiteOnFeTeStop();
        return false;
    }
    done=interval.final;
    if (done) {
        m_feTe.active=false;
        m_feTe.cursor=m_feTe.last=0;
    }
    else m_feTe.cursor+=interval.sectors;
    return true;
}

void ScsiDrive::LiteOnFeTeStop() {
    // There is no documented stop command. Keep the failure detail for
    // the workflow but require another trial before restarting.
    auto detail=std::move(m_feTe.detail);
    m_feTe={};
    m_feTe.detail=std::move(detail);
}
