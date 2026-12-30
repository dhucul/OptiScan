#pragma once
#include "../ScsiFieldPointer.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>

// Reproduce the real CL9P command/trace exchange in either menu without a drive.
struct IhasServoDevice {
    enum class Scenario {
        None, Live, Direct, CL99, Unknown, WrongVendor, InvalidConfig, BadChecksum, ShortConfig,
        Stale, Mismatch, Wrapped, MissingTrace, ShortReply, Padded, Deferred, InvalidField,
        Cancel, Swap, Reopen, RefuseMode, RestoreFailure, BlockLog,
        QShort, QDamaged, QDisplaced, QRetry, QSparse, PositionStale, PositionJump, PositionShort,
        PositionReject, LateReject, LateCancel, LateSwap, LateRestore, LeadOut,
        WrongSlot, WrongRoute, BadRegister, ShortRegister, ShortLevel, InvalidLevel, InvalidSpan,
        SignalCancelled, LateSignal, LowLevel, MaxLevel,
        SpanRun, SpanSpike, SpanZero, ShortSpan, SpanCancel, SpanSwap, SpanGain, SpanPosition, FirstPositionOld,
        BeforeRange, DataStart, DataAfterSpan, DataExtra, SpanRewind, ServoRewind, ZeroCRC, BlankQ, AdjacentGains,
        AudioC2, AudioElsewhere, AudioDifferent, AudioShort, AudioChange, AudioCancel, AudioTail,
        SilentRun, SilentC2, SilentDifferent, SilentDisputed,
        RescanStale, RescanShort, RescanCancel, RescanRestore, RescanGuard, RescanSwap,
        RepeatQCancel, RepeatQSwap, RepeatQRetry, RepeatQShift,
        OpeningAdvance, OpeningLate, OpeningBadQ, OpeningOutside,
        Rotation, RotationShort, RotationCancel, RotationLateShort,
        RotationPregap, RotationTransition
    };
    using S=Scenario;
    S scenario=S::None;
    BYTE blankProfile=0;
    int seeks=0;
    bool recorded=false, recordedAfter=false, shortInfo=false, badSpace=false, badBcd=false, failSeek=false;
    int config=0, traces=0, probes=0, enables=0, disables=0;
    bool enabled=false, changed=false;
    bool rescan=false,focus=false;
    int switched=0,restored=0;
    int positions=0, measurements=0, levels=0, spans=0, regs=0;
    DWORD head=0, audioCommands=0, compactSectors=0, boundary=0;
    unsigned rawReads=0;
    std::vector<std::pair<DWORD,DWORD>> qReads;
    bool openingRead=false;

    // Synthetic 9.583 sectors/turn with missed revolutions. Each pair
    // identifies one bit of the Q record, also disturbed in raw R-W.
    int rotationSlot(DWORD a) const {
        if (scenario<S::Rotation) return -1;
        if (scenario==S::RotationLateShort && a==40) return 37;
        switch (a) {
        case 110:return 12; case 129:return 28; case 158:return 4;
        case 186:return 79; case 234:return 74; case 263:return 51;
        default:return -1;
        }
    }

    void Inquiry(BYTE* data) const {
        memcpy(data+8,scenario==S::WrongVendor ? "OTHER" : "ATAPI",5);
        memcpy(data+16,"iHAS124   F",11);
        memcpy(data+32,scenario==S::CL99 ? "CL99" : scenario==S::Unknown ? "CL90" : "CL9P",4);
    }

    bool Send(const BYTE* c,BYTE size,BYTE* data,DWORD len,ScsiCommandSense& s,bool in,DWORD* got) {
        s={}; s.key=0;
        if (got) *got=0;
        if (c[0]==0xf3) {
            if (size!=12 || memcmp(c,"\xF3\0PLDSVUC",9) || data || len || in ||
                (c[9]!=0 && c[9]!=0x80) || c[10] || c[11]) throw std::runtime_error("bad PLDS mode");
            if (c[9]) {
                ++enables;
                enabled=true;
                if (scenario==S::Cancel) g_interrupt.SetInterrupted(true);
                return scenario!=S::RefuseMode;
            }
            ++disables;
            enabled=false;
            return scenario!=S::RestoreFailure && scenario!=S::LateRestore;
        }
        if (size==12 && c[0]==0xdf && c[4]==2) {
            if (!enabled || !rescan || data || len || in ||
                memcmp(c,"\xdf\0\x09\x59\x02\x24\x6c",7) || (c[7]!=0x24 && c[7]!=0x75) ||
                c[8] || c[9] || c[10] || c[11]) throw std::runtime_error("unexpected monitor command");
            if (c[7]==0x24) {
                if (focus || g_interrupt.IsInterrupted() || changed) throw std::runtime_error("unsafe focus selection");
                ++switched;
                focus=true;
            } else {
                ++restored;
                if (scenario==S::RescanRestore) return false;
                focus=false;
            }
            return true;
        }
        if (blankProfile && c[0]==0x2b) {
            if (size!=10 || in || data || len || c[1] || c[2] || c[6] || c[7] || c[8] || c[9])
                throw std::runtime_error("invalid blank CD seek");
            head=(DWORD(c[3])<<16)|(DWORD(c[4])<<8)|c[5];
            if (head>=359843 || (!seeks && head)) throw std::runtime_error("seek outside blank CD");
            ++seeks;
            return !failSeek;
        }
        const bool cleanup=rescan && !focus && c[0]==0xf1;
        if (!got || !data || !in || (!cleanup && (g_interrupt.IsInterrupted() || changed)))
            throw std::runtime_error("unexpected servo read");
        memset(data,0,len);
        *got=len;
        if (blankProfile) {
            if (c[0]==0x46 && size==10 && len==8 && c[1]==2 && c[8]==8) {
                data[3]=56;data[7]=blankProfile;
                return true;
            }
            if (c[0]==0x51 && size==10 && len==34 && c[8]==34) {
                data[1]=32;data[2]=BYTE(blankProfile==10 ? 16 : 0);
                if (recorded || (recordedAfter && measurements)) data[2]|=1;
                data[3]=data[4]=data[5]=data[6]=1;
                data[21]=79;data[22]=59;data[23]=70;
                if (shortInfo) --*got;
                return true;
            }
            if (c[0]==0x52 && size==10 && len==36 && c[1]==1 && c[5]==1 && c[8]==36) {
                data[1]=46;data[2]=data[3]=1;data[6]=0x4f;data[7]=1;
                data[17]=data[25]=5;data[18]=data[26]=0x7d;data[19]=data[27]=0xa3;
                if (badSpace) data[19]=0;
                return true;
            }
            if (c[0]==0xdf && c[1]==2) {
                const BYTE pos[12]{0xdf,2,9};
                if (size!=12 || len!=32768 || memcmp(c,pos,12) || !measurements)
                    throw std::runtime_error("bad blank position command");
                *got=scenario==S::PositionShort ? 127 : 128;
                auto bcd=[](unsigned u){return BYTE(u/10*16+u%10);};
                const DWORD msf=head+150-13;
                data[0]=bcd(msf/4500);data[1]=bcd(msf/75%60);data[2]=bcd(msf%75);
                if (scenario==S::PositionJump) data[0]=0x66;
                if (badBcd) data[2]=0x0a;
                if (++positions==5 && scenario==S::LateCancel) g_interrupt.SetInterrupted(true);
                if (positions==5 && scenario==S::LateSwap) changed=true;
                return true;
            }
            if (c[0]!=0xf1 && !(c[0]==0xdf && c[1]==8 && c[2]==2))
                throw std::runtime_error("audio or unrecognized command on a blank");
        }
        if (size==12 && c[0]==0xbe) {
            DWORD at=(DWORD(c[3])<<16)|(DWORD(c[4])<<8)|c[5];
            if (c[10]==1) {
                if (enabled || focus || disables!=1 || !rescan || c[1] || c[2] || c[6] || c[7] ||
                    !c[8] || c[8]>75 || c[9] || c[11] || len!=96u*c[8])
                    throw std::runtime_error("unexpected raw metadata read");
                ++rawReads;
                if (scenario==S::RotationCancel && rawReads==2) g_interrupt.SetInterrupted(true);
                if (scenario==S::RotationShort && rawReads==2) --*got;
                // Final 48-sector packet in the reverse fourth pass.
                if (scenario==S::RotationLateShort && at==27 && c[8]==48) --*got;
                for (DWORD i=0;i<c[8];++i) {
                    DWORD a=at+i,f=a+150;
                    BYTE q[12]{};
                    const bool pause=scenario==S::RotationPregap || scenario==S::RotationTransition;
                    BuildPositionQ(q,0,1,pause ? 0 : 1,0,0,0,BYTE(f/4500),BYTE(f/75%60),BYTE(f%75));
                    auto pw=data+i*96;
                    for (unsigned j=0;j<96;++j) if (q[j/8]&(128>>(j%8))) pw[j]=64;
                    if (pause)
                        for (unsigned j=0;j<(scenario==S::RotationTransition ? 48u : 96u);++j) pw[j]|=128;
                    if (const int slot=rotationSlot(a);slot>=0)
                        pw[slot]^=BYTE(pause && a%2 ? 192 : 65);
                    if (scenario==S::SilentRun && ((a>=825 && a<1050) || (a>=1800 && a<2100)) &&
                        (a%75==7 || a%75==26 || a%75==0)) pw[50]^=65;
                }
                return true;
            }
            if (c[1]==4) {
                const DWORD stride=c[9]==0x14 ? 2648 : c[9]==0x12 ? 2646 : 2352;
                if (focus || enabled || disables!=1 || !c[8] || c[8]>16 || at+c[8]>6000 ||
                    (stride==2352 && c[9]!=0x10) || len!=stride*c[8] || c[10])
                    throw std::runtime_error("unsafe audio check before cleanup or outside disc");
                ++audioCommands;
                if (stride==2646) compactSectors+=c[8];
                if (c[9]==0x10 && c[8]==1) boundary=at;
                for (unsigned i=0;i<c[8];++i) {
                    auto* q=data+i*stride;
                    q[0]=BYTE(1+(at+i)%193);
                    q[27]=BYTE(1+(at+i)%173);
                    if (scenario>=S::SilentRun && scenario<=S::SilentDisputed) {
                        // Both edges fall inside a second. The silent run crosses track 2.
                        if (at+i>=1798 && at+i<2028) memset(q,0,2352);
                        if (stride==2648) q[2647]=0x20;
                        if (at+i==1850) {
                            if (scenario==S::SilentC2 && stride==2646) q[2645]=0x20;
                            if (scenario==S::SilentDifferent && stride==2646) q[12]=1;
                            if (scenario==S::SilentDisputed && stride==2648) q[2647]=0x10;
                        }
                    }
                    if (stride==2648 && scenario==S::AudioTail) q[2647]=0x20;
                    if (stride==2646 && at+i==1850) {
                        if (scenario==S::AudioC2) q[2645]=0x20;
                        if (scenario==S::AudioDifferent) ++q[50];
                        if (scenario==S::AudioShort) --*got;
                        if (scenario==S::AudioChange) changed=true;
                        if (scenario==S::AudioCancel) g_interrupt.SetInterrupted(true);
                    }
                    if (stride==2646 && at+i==100 && scenario==S::AudioElsewhere) q[2352]=2;
                }
                return true;
            }
            if (c[1] || c[2] || c[6] || c[7] || !c[8] || c[8]>150 || c[9] || c[10]!=2 || c[11] ||
                len!=c[8]*16u) throw std::runtime_error("expected Q-only metadata");
            qReads.emplace_back(at,c[8]);
            openingRead=rescan && at==0 && c[8]<=32 &&
                        scenario>=S::OpeningAdvance && scenario<=S::OpeningOutside;
            if (rescan && c[8]==75 && at==1800) {
                if (scenario==S::RepeatQCancel) g_interrupt.SetInterrupted(true);
                if (scenario==S::RepeatQSwap) changed=true;
            }
            if (scenario==S::QShort) --*got;
            for (DWORD i=0;i<c[8];++i) {
                DWORD frame=at+i+150+(scenario==S::QDisplaced ? 6 : 0);
                const bool displaced=scenario==S::RepeatQShift && rescan && c[8]==75 && at==1800;
                if (displaced) ++frame;
                auto* q=data+i*16;
                BuildPositionQ(q,0,1,1,0,0,0,BYTE(frame/4500),BYTE(frame/75%60),BYTE(frame%75));
                if (const int slot=rotationSlot(at+i);slot>=0) q[slot/8]^=BYTE(128>>(slot%8));
                if (openingRead && scenario==S::OpeningBadQ && i<5) q[10]^=1;
                if (scenario==S::ZeroCRC && at+i==76278)
                    BuildPositionQ(q,0,7,1,1,10,69,16,59,3); // inverted CRC = 0000
                if (scenario==S::BlankQ && at+i==0) memset(q,0,12);
                if (displaced && i==7) q[10]^=1;
                if (scenario==S::RepeatQRetry && rescan && c[8]==75 && at==1800 &&
                    (i==7 || qReads.size()<2 || qReads[qReads.size()-2]!=qReads.back())) q[10]^=1;
                if (scenario==S::SilentRun && rescan && c[8]==75) {
                    if (focus || !enabled) throw std::runtime_error("unexpected Q check state");
                    if (at==1800 && (i==7 || i==26 || i==35+unsigned(restored))) q[10]^=1;
                    if (at==1875 && i==1) memset(q,0,12);
                    if (at==1950 && i==8 && restored<3) q[10]^=1;
                }
                if (scenario==S::QDamaged || (scenario==S::QRetry && qReads.size()==1) ||
                    (scenario==S::QSparse && i%8==0)) q[10]^=1;
            }
            head=at+c[8];
            // CL9P can advance 18 sectors before the first position query
            // and another 30 during measurement. The old 32-sector anchor
            // then ends at LBA 80. An end at exactly 75 must also fail.
            if (openingRead) {
                head+=18;
                if (scenario==S::OpeningOutside || (scenario==S::OpeningLate && c[8]==8)) head=45;
            }
            return true;
        }
        if (size==10 && len==16 && !memcmp(c,"\x42\0\x40\x01\0\0\0\0\x10\0",10)) {
            ++positions;
            if (scenario==S::PositionReject) {
                s.response=0x70;s.key=5;s.asc=0x20;s.hasCodes=true;*got=0;
                return false;
            }
            if (scenario==S::PositionShort) --*got;
            data[3]=12;data[4]=1;data[5]=0x10;data[6]=1;data[7]=1;
            if (scenario==S::LeadOut && measurements) data[6]=0xaa;
            if (scenario==S::DataStart || (scenario==S::DataAfterSpan && positions==2) ||
                (scenario==S::DataExtra && positions==5)) data[5]|=4;
            DWORD p=head+(scenario==S::PositionJump || (scenario==S::FirstPositionOld && positions==1) ||
                               (scenario==S::SpanPosition && head==1932) ? 1000 : 0);
            if (scenario==S::BeforeRange) p=999;
            if (scenario==S::SpanRewind && positions==2) p=31;
            if (scenario==S::ServoRewind) p=positions==2 ? 82 : positions==3 ? 42 : p;
            data[9]=BYTE(p>>16);data[10]=BYTE(p>>8);data[11]=BYTE(p);
            return true;
        }
        if (size==10 && len==8192 && !memcmp(c,"\xf1\x06\0\x07\x40\0\0\0\x20\0",10)) {
            ++config;
            data[0]=data[8190]='L';
            data[1]=data[8191]='T';
            data[0x114]=scenario==S::InvalidConfig ? 16 : 255;
            int sum='L'+'T'+data[0x114];
            data[8188]=BYTE(sum>>8);
            data[8189]=BYTE(sum);
            if (scenario==S::ShortConfig) --*got;
            if (scenario==S::BadChecksum) data[0x115]=1;
            return true;
        }
        if (size==10 && len==16384 && !memcmp(c,"\xf1\x06\0\x07\0\0\0\0\x40\0",10)) {
            if (++traces==2 && scenario==S::MissingTrace) return false;
            if (traces%2==0 || scenario==S::Stale) {
                BYTE record[]{0xaf,0xf2,0x77,1,0x0c,0,0x27,0};
                if (scenario==S::Mismatch) record[6]=9;
                if (scenario==S::CL99) {record[6]=0x19;record[7]=0x64;}
                size_t at=scenario==S::Wrapped ? 16380 : 0x1a3c;
                for (auto v : record) data[at++%len]=v;
            }
            return true;
        }
        if (size==10 && c[0]==0xf1 && c[1]==2 && len==4) {
            if (c[2] || c[3] || c[6]!=1 || c[7] || c[8] || c[9])
                throw std::runtime_error("bad register request");
            ++regs;
            switch ((c[4]<<8)|c[5]) {
            case 0x57f8: rescan=true; data[3]=scenario==S::RescanGuard?0:0x24; break;
            case 0x57fa: data[3]=focus?0x24:0x75; break;
            case 0x5967: case 0x5969: data[3]=0x20; break;
            case 0x57fc: case 0x57fd: case 0x5756: case 0x55db: case 0x55dc: case 0x596a:
            case 0x5906: case 0x59c0: case 0x55e0: case 0x5741: case 0x5743: case 0x5745:
            case 0x5746: case 0x5748: break;
            case 0x57f9: data[3]=scenario==S::WrongSlot ? 0x24 : 0x6c; break;
            case 0x5968: data[3]=scenario==S::WrongRoute ? 0x21 : 0x20; break;
            case 0x58d2: data[3]=0x32; break;
            case 0x576a:
                data[3]=((scenario==S::SpanGain && head>=1750 && head<2300) ||
                         (scenario==S::AdjacentGains && head>=3000)) ? 0x80 : 0x2e;
                break;
            case 0x5734: data[3]=0xa2; break;
            case 0x5733: data[3]=0x41; break;
            case 0x577b: data[3]=0x2b; break;
            default: throw std::runtime_error("unexpected register");
            }
            if (scenario==S::BadRegister) data[2]=1;
            if (scenario==S::ShortRegister) --*got;
            return true;
        }
        if (rescan && enabled && size==12 && len==2 && c[0]==0xdf) {
            const BYTE expected[12]{0xdf,0,9,0x59,0xa0,c[5],c[6],5,1};
            if (memcmp(c,expected,12) || (c[5]!=0x22 && c[5]!=0x23) ||
                (c[6]!=0x88 && c[6]!=0x89) || (c[5]==0x23 && c[6]!=0x88) ||
                (focus && c[5]!=0x23)) throw std::runtime_error("wrong rescan channel");
            const bool high=head>=1750 && head<2300;
            data[1]=c[5]==0x23 ? (focus?40:60) : c[6]==0x89 ? 200 : high?210:50;
            if (scenario!=S::RescanStale) head+=openingRead ? 30 : 24;
            if (focus && scenario==S::RescanCancel) g_interrupt.SetInterrupted(true);
            if (focus && scenario==S::RescanSwap) changed=true;
            if (focus && scenario==S::RescanShort) --*got;
            return true;
        }
        const BYTE sample[12]{0xdf,8,2};
        const BYTE signal[12]{0xdf,0,9,0x59,0xa0,0x22,c[6],5,1};
        const bool optical=size==12 && len==2 && (c[6]==0x89 || c[6]==0x88) && !memcmp(c,signal,12);
        if (!optical && (size!=12 || len!=4 || memcmp(c,sample,12)))
            throw std::runtime_error("unexpected DF command");
        ++probes;
        if ((!enabled && scenario!=S::Direct && scenario!=S::CL99) ||
            (scenario==S::LateSignal && optical && c[6]==0x89 && measurements)) {
            s.response=scenario==S::Deferred ? 0x71 : 0x70;
            s.key=5; s.asc=scenario==S::InvalidField ? 0x24 : 0x20; s.hasCodes=true;
            *got=0;
            return false;
        }
        if (optical) {
            if (c[6]==0x89) {
                ++levels;
                const int value=scenario==S::LowLevel ? -512 : scenario==S::MaxLevel ? 511 :
                    scenario==S::InvalidLevel ? -513 : 256+measurements;
                data[0]=BYTE(unsigned(value)>>8); data[1]=BYTE(value);
                if (scenario==S::ShortLevel) --*got;
                if (scenario==S::SignalCancelled) g_interrupt.SetInterrupted(true);
            } else {
                ++spans;
                data[0]=scenario==S::InvalidSpan ? 4 : 0;
                const bool elevated=(scenario>=S::AudioC2 || scenario==S::SpanRun || scenario==S::SpanGain ||
                    scenario==S::SpanPosition) && head>=1750 && head<2300;
                data[1]=scenario==S::SpanZero ? 0 :
                    (elevated || (scenario==S::SpanSpike && head==1932)) ? 180 : 90;
                if (scenario==S::AdjacentGains)
                    data[1]=head<2600 ? 60 : head<3000 ? 140 : head<3450 ? 200 : 90;
                if (spans==3 && scenario==S::ShortSpan) --*got;
                if (spans==3 && scenario==S::SpanCancel) g_interrupt.SetInterrupted(true);
                if (spans==3 && scenario==S::SpanSwap) changed=true;
            }
            return true;
        }
        memcpy(data,scenario==S::CL99 ? "\x19\x64\xaa\xbb" : "\x27\x00\x01\x13",4);
        ++measurements;
        if (scenario!=S::PositionStale) head+=1000;
        if (measurements==2 && scenario==S::LateReject) {
            s.response=0x70;s.key=5;s.asc=0x20;s.hasCodes=true;*got=0;return false;
        }
        if (!blankProfile && measurements==2 && scenario==S::LateCancel) g_interrupt.SetInterrupted(true);
        if (scenario==S::Swap || (!blankProfile && measurements==2 && scenario==S::LateSwap)) changed=true;
        if (scenario==S::ShortReply) *got=3;
        if (scenario==S::Padded) *got=16;
        return true;
    }
};
