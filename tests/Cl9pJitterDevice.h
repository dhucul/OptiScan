#pragma once

// Menu 31 transport fixture. Independent of the legacy DF trial state.
struct Cl9pJitterDevice {
    enum class S { None, Good, Hole, BadMean, BadPeak, BadCount, BadFrame, Duplicate, Short,
                   Busy, WrongEnd, Cancel, Change, SpeedChanged, OtherRate, LostMarker, FailLater,
                   CancelLater, CancelWrongSpeed, PeakWrap, BadWrappedPeak, LateOnce, LateReread,
                   PreviousAbort, AbortOnce, AbortAlways, AbortSpeed, AbortChange, BetaWrong, BetaStale, BetaSetup, BetaCancel,
                   BetaBadIdle, BetaRestore, BetaTorn, BetaChange, EmptyOnce, EmptyAlways,
                   EmptyCancel, EmptyChange, LateBusy, LateBusyAlways, LateBusySpeed,
                   LateBusyCancel, FarBusy, LateBusyThenEmpty, PromptRate, PromptBusy, BadIdleTime,
                   BetaPadding, BetaAttention, ExtraOnce, RepeatedSecond,
                   DiscReplay, TwoLate, TwoLateAlways, ThreeLate, TwoLateSpeed, TwoLateChange,
                   TwoLateCancel, TwoLateUnstable, BetaRetained, RetryBetaRestore, RetryBetaCancel,
                   CdrIdle, CdrIdleMixed, CdrIdleFlip, CdrIdleCancel, CdrIdleRestore,
                   PresetMismatch, PresetFlip, PresetDrift,
                   EarlySecond, EarlyAlways, ExtraAtBoundary, CancelRetry, ShortRetry,
                   InitialSpeedNotice, ExtraTwice, SeekError, SeekSwap, SeekRate, SeekNotice,
                   SeekNoReadback, SeekCancel, ExtraThree, ExtraAt1806,
                   TwoGaps, GapCancel, GapSwap, GapShort, GapPersistent, AdjacentGaps, TooManyGaps,
                   PeakQuiet, PeakAudio, PeakC2, PeakMismatch, PeakShort, PeakDisputed,
                   PeakChange, PeakCancel, PeakPlainMismatch, PeakLast, TrackC2, TrackDifferent, TrackShort,
                   TrackBoundary, TrackCancel, TrackChange, TrackTail, TrackDispute,
                   PeakStart, PeakLaterStart, PrefixPlain, PrefixExtended, PrefixCompact,
                   PrefixBoth, PrefixShort, PrefixDeferred, PrefixCancel, PrefixChange, PrefixFailedData };
    int audioReads=0, trackReads=0;
    int prefixErrors=0, directAttempts=0, peakCrossings=0;
    int visits[18]{};
    DWORD compactSectors=0, firstCompactLba=0, offsetLba=0;
    S scenario=S::None;
    DWORD start=0,end=0;
    int starts=0, summaries=0, details=0, polls=0;
    bool running=false, aborted=false, overrun=false;
    BYTE registers[6]{0x19,0xf0};
    int writes=0,triggers=0,bytesRead=0,afterAttention=0,modeReads=0;
    bool preset=false;
    bool CdrMode() const { return preset || (scenario>=S::CdrIdle && scenario<=S::CdrIdleRestore); }
    static constexpr BYTE cdrIdle[]{0xd9,0xd0,0,0x80,7,0};
    void SetPreset() {
        if (CdrMode()) return; // 14/01/08 with the original 19/F0 idle controls
        preset=true;
        memcpy(registers,cdrIdle,6);
    }
    bool Restored() const {
        return preset ? !memcmp(registers,cdrIdle,6) : !memcmp(registers,"\x19\xf0\0\0\0\0",6);
    }

    bool Send(const BYTE* c,BYTE size,BYTE* p,DWORD len,ScsiCommandSense& sense,
              bool in,DWORD* got,WORD& read,bool& changed) {
        auto expect=[](bool ok) { if (!ok) throw std::runtime_error("unexpected CL9P command"); };
        expect(got && in==bool(len) && bool(p)==in && size==((c[0]==0xff || c[0]==0xbe || c[1]==1) ? 12 : 10));
        sense={};sense.key=0;
        if (p) memset(p,0,len);
        *got=len;
        if (c[0]==0xbe) {
            const DWORD lba=(c[3]<<16)|(c[4]<<8)|c[5];
            const DWORD base=(scenario==S::PeakLast ? 19u : 12u)*75;
            const DWORD length=scenario==S::PeakLast ? 75 : 76;
            const bool boundary=scenario==S::PeakStart || scenario==S::PeakLaterStart;
            const DWORD index01=base+(scenario==S::PeakLaterStart ? 16u : 0u);
            if (boundary && c[9]==0x12 && lba==index01) {
                *got=0;
                sense={0x70,3,0x11,5,true,{}};
                return false;
            }
            // A flat jitter scan goes straight to the full-track reads.
            if (audioReads>=10 || (scenario==S::Good && starts==20)) {
                expect(!running && Restored() && lba+c[8]<=1500 && c[8] && c[8]<=16);
                const DWORD step=c[9]==0x10 ? 2352 : c[9]==0x14 ? 2648 : 2646;
                expect(in && len==step*c[8] && (c[9]==0x10 || c[9]==0x12 || c[9]==0x14));
                ++trackReads;
                // The defect lies just before the 32-sector INDEX 01.
                if (scenario>=S::PrefixPlain) {
                    const BYTE field=scenario==S::PrefixExtended ? 0x14 : scenario==S::PrefixCompact ? 0x12 : 0x10;
                    if (lba==32 && c[9]==0x10) ++directAttempts;
                    if ((lba==31 || (scenario==S::PrefixBoth && lba==32)) && c[9]==field) {
                        ++prefixErrors;
                        if (scenario==S::PrefixShort) { --*got; return true; }
                        if (scenario==S::PrefixCancel) g_interrupt.SetInterrupted(true);
                        if (scenario==S::PrefixChange) changed=true;
                        *got=0;
                        sense={BYTE(scenario==S::PrefixDeferred ? 0x71 : 0x70),3,0x11,5,true,{}};
                        sense.reportedZeroTransfer=scenario!=S::PrefixFailedData;
                        return false;
                    }
                }
                if (c[9]==0x12) {
                    if (!compactSectors) firstCompactLba=lba;
                    compactSectors+=c[8];
                }
                if (c[9]==0x10 && c[8]==1) offsetLba=lba;
                for (DWORD k=0;k<c[8];++k) {
                    auto q=p+k*step;
                    auto address=lba+k;
                    if (address<base || address>=base+length) {
                        q[0]=BYTE(1+address%193);
                        q[27]=BYTE(1+address%173);
                    } else if (address<base+73) q[0]=17;
                    else if (address==base+75) q[5*4+3]=1;
                    if (preset && address==31 && c[9]==0x12) {
                        // The preceding sector must contribute neither PCM nor C2.
                        ++q[22];
                        q[2645]=0x20;
                    }
                    if (address==100 && c[9]==0x12) {
                        if (scenario==S::TrackC2) q[2645]=0x20;
                        if (scenario==S::TrackDifferent) ++q[22];
                        if (scenario==S::TrackShort) --*got;
                        if (scenario==S::TrackChange) changed=true;
                        if (scenario==S::TrackCancel) g_interrupt.SetInterrupted(true);
                    }
                    if (c[9]==0x14 && scenario==S::TrackTail) q[2647]=0x20;
                    if (c[9]==0x14 && address==100 && scenario==S::TrackDispute) q[2360]=1;
                }
                if (c[8]==1 && c[9]==0x10 && scenario==S::TrackBoundary) --*got;
                return true;
            }
            if (c[9]==0x10) {
                const DWORD skip=scenario==S::PeakStart ? 1 : 0;
                expect(!running && Restored() && in && !audioReads && lba+skip==base &&
                       c[8]==2+skip && len==2352u*c[8]);
                p[2352*skip]=p[2352*(skip+1)]=17;
                if (scenario==S::PeakPlainMismatch) p[2353]=1;
                return true;
            }
            const DWORD stride=audioReads%2==0 ? 2648 : 2646;
            expect(!running && Restored() && starts==20 && in && scenario>=S::PeakQuiet);
            expect(c[1]==4 && !c[2] && !c[6] && !c[7] && !c[10] && !c[11]);
            const DWORD at=base+16*(audioReads/2);
            expect(lba==at-(boundary && at>=index01 ? 1 : 0) && c[8]==(std::min)(16UL,base+length-lba));
            expect(c[9]==(audioReads%2==0 ? 0x14 : 0x12) && len==stride*c[8]);
            if (boundary && c[9]==0x12 && lba+1==index01) {
                ++peakCrossings;
                p[2645]=0x20; // The extra sector must be excluded from the peak check.
            }
            ++audioReads;
            for (int sector=0;sector<c[8];++sector) {
                auto* q=p+sector*stride;
                // Quiet at the end only. One nonzero channel at the
                // offset-corrected last frame must veto a silence label.
                const auto pos=lba+sector-base;
                if (pos<73) q[0]=17;
                if ((scenario==S::PeakAudio || scenario>=S::TrackC2) && pos==75) q[5*4+3]=1;
                if (stride==2648) {
                    q[2647]=0x20;
                    if (scenario==S::PeakDisputed && !pos) q[2354]=1;
                } else if (!pos) {
                    if (scenario==S::PeakC2) q[2645]=0x20;
                    if (scenario==S::PeakMismatch) q[3]=1;
                }
            }
            if (scenario==S::PeakShort && audioReads==10) --*got;
            if (scenario==S::PeakChange) changed=true;
            if (scenario==S::PeakCancel) g_interrupt.SetInterrupted(true);
            return true;
        }
        if (c[0]==0xff && c[2]==1) {
            expect(!running && !len && c[1]==0x10 && !c[3] && !c[4] && !c[7] && !c[8] && !c[11]);
            start=c[5]*60u+c[6];
            end=c[9]*60u+c[10]+1;
            expect(start>=2 && end>start && c[5]==c[9] && c[9]<80 && c[6]<60 && c[10]<60);
            ++starts;
            if (scenario>=S::TwoGaps && scenario<=S::TooManyGaps) {
                expect(start<18);
                if (++visits[start]==4 && start==7) {
                    if (scenario==S::GapCancel) g_interrupt.SetInterrupted(true);
                    if (scenario==S::GapSwap) changed=true;
                }
            }
            overrun=false;
            running=true;
            aborted=false;
            if (scenario==S::Cancel || (scenario==S::CancelRetry && starts==3) ||
                (starts==2 && (scenario==S::CancelLater || scenario==S::CancelWrongSpeed)))
                g_interrupt.SetInterrupted(true);
            if (scenario==S::Change) changed=true;
            return true;
        }
        if (c[0]==0xff && c[2]==2) {
            expect(!c[1] && len==6);
            ++polls;
            if (running && !overrun && (scenario==S::LateBusyAlways || (starts==1 &&
                (scenario==S::LateBusy || scenario==S::LateBusySpeed || scenario==S::LateBusyCancel ||
                 scenario==S::FarBusy || scenario==S::LateBusyThenEmpty)))) {
                overrun=true;
                const DWORD position=end+(scenario==S::FarBusy ? 2 : 1);
                p[0]=3;
                p[3]=BYTE(position/60);
                p[4]=BYTE(position%60);
                if (scenario==S::LateBusyCancel) g_interrupt.SetInterrupted(true);
                if (scenario==S::LateBusySpeed) read=3520;
                return true;
            }
            if (scenario==S::BadIdleTime && !starts) { p[0]=1; p[4]=60; }
            else if (scenario==S::Busy || (scenario==S::PromptBusy && polls==2 && !starts)) p[0]=3;
            else if (aborted || (scenario==S::PreviousAbort && !starts)) {
                p[0]=5;
                if (scenario==S::AbortChange) changed=true;
            }
            else if (running && (scenario==S::AbortAlways || scenario==S::AbortChange ||
                                 scenario==S::AbortSpeed || (starts==1 && scenario==S::AbortOnce))) {
                running=false;
                aborted=true;
                p[0]=5;
                if (scenario==S::AbortSpeed) read=3520;
            }
            else if (running || starts) {
                p[0]=1;
                DWORD position=end+(overrun || scenario==S::WrongEnd ||
                    (scenario==S::LateOnce && starts==1) || (scenario==S::LateReread && starts==2));
                // The recorded CD-R finished [1096,1097) at 1099 on its first visit.
                if ((scenario==S::DiscReplay && start==1096 && starts==1095) ||
                    scenario==S::TwoLateAlways ||
                    (starts==1 && scenario>=S::TwoLate && scenario<=S::TwoLateUnstable)) {
                    position=end+2;
                    if (scenario==S::TwoLateUnstable && !running) position=end;
                    if (scenario==S::ThreeLate) position=end+3;
                    if (scenario==S::TwoLateSpeed) read=3520;
                    if (scenario==S::TwoLateChange) changed=true;
                    if (scenario==S::TwoLateCancel) g_interrupt.SetInterrupted(true);
                }
                p[3]=BYTE(position/60);
                p[4]=BYTE(position%60);
                running=false;
                if (scenario==S::SpeedChanged || (scenario==S::CancelWrongSpeed && starts==2)) read=3520;
            }
            return true;
        }
        if (c[0]==0xf1 && (c[1]==1 || c[1]==2)) {
            expect(starts && !running && !c[2] && !c[3]);
            constexpr int regs[]{0x5210,0x5211,0x5252,0x5248,0x5249,0x5247};
            constexpr BYTE off[]{0x19,0xf0,0,0,0,0},on[]{0xd9,0xd0,1,0x80,7,1};
            const int reg=c[4]*256+c[5];
            if (scenario==S::BetaAttention && triggers) ++afterAttention;
            int i=0;
            while (i<6 && reg!=regs[i]) ++i;
            if (c[1]==1) {
                expect(!len && i<6 && !c[6] && !c[7] && !c[8] && !c[10] && !c[11]);
                if (preset) expect(i==2 || i==5);
                bool enable=registers[i]==off[i];
                expect(c[9]==(enable ? on[i] : off[i]));
                ++writes;
                if (i==(preset ? 2 : 4) && !enable && scenario==S::BetaRestore) return false;
                if (i==2 && !enable && triggers==2 && scenario==S::RetryBetaRestore) return false;
                if (i==4 && !enable && scenario==S::CdrIdleRestore) return false;
                registers[i]=c[9];
                if (scenario==S::BetaSetup && i==2 && enable) return false;
                if (i==5 && enable) {
                    expect(!memcmp(registers,on,6));
                    ++triggers;
                    bytesRead=0;
                    if (scenario==S::BetaCancel || scenario==S::CdrIdleCancel) g_interrupt.SetInterrupted(true);
                    if (scenario==S::RetryBetaCancel && triggers==2) g_interrupt.SetInterrupted(true);
                    if (scenario==S::BetaChange) changed=true;
                    if (scenario==S::BetaAttention) { sense={0x70,6,0x29,0,true,{}}; return false; }
                }
                return true;
            }
            expect(len==4 && c[6]==1 && !c[7] && !c[8] && !c[9]);
            if (i<6) {
                p[3]=registers[i];
                if (scenario==S::PresetMismatch && i==4) p[3]=0;
                if (scenario==S::CdrIdleMixed && i==4) p[3]=7;
                if (scenario==S::CdrIdleFlip && modeReads==2) p[3]=cdrIdle[i];
                if (scenario==S::PresetDrift && i==0 && triggers) p[3]=0x19;
            }
            else if (reg>=0x5234 && reg<=0x523b) {
                // Captured CL9P tuple and a synthetic negative estimate.
                constexpr BYTE sample[]{0x12,0x3b,0x01,0xbb,0xff,0xc1,0xfe,0x43};
                constexpr BYTE cdrSample[]{0x11,0x6c,0x01,0xb2,0xff,0xd5,0xfe,0x46};
                constexpr BYTE negative[]{0x0e,0x00,0x01,0x90,0x00,0x32,0xfe,0x70};
                const bool retained=scenario==S::BetaRetained || scenario==S::RetryBetaRestore ||
                                    scenario==S::RetryBetaCancel;
                if (triggers || retained || scenario==S::BetaStale || scenario==S::BetaPadding) {
                    // Retain the previous tuple once, at LBA 24300 in the hardware replay.
                    const int image=scenario==S::DiscReplay && triggers>=325 ? triggers-1 : triggers;
                    p[3]=(!retained && image && image%2==0 ? negative : preset ? cdrSample : sample)[reg-0x5234];
                    if (scenario==S::BetaPadding && triggers && reg==0x5236) p[3]^=0x80;
                    if (scenario==S::BetaWrong && reg==0x5235) ++p[3];
                    if (scenario==S::BetaTorn && ++bytesRead>8) ++p[3];
                }
            } else switch (reg) {
                case 0x8960:p[3]=0x89;break;
                case 0x8961:p[3]=0x61;break;
                case 0x895c:p[3]=0xf1;break;
                case 0x895d:p[3]=2;break;
                case 0x8962:p[3]=1;break;
                case 0x5221:
                    ++modeReads;
                    p[3]=CdrMode() && !(scenario==S::PresetFlip && modeReads==2) ? 0x14 : 0x10;
                    break;
                case 0x5426:p[3]=0x5f;break;
                case 0x5220:p[3]=scenario==S::BetaBadIdle;break;
                case 0x5225:p[3]=CdrMode() ? 1 : 0;break;
                case 0x520a:p[3]=CdrMode() ? 8 : 0;break;
                default:expect(false);
            }
            return true;
        }
        const bool skip=scenario==S::Hole && starts==1;
        const bool wrapped=scenario==S::PeakWrap || scenario==S::BadWrappedPeak;
        const DWORD count=end-start-skip;
        expect(starts && !running && count);
        if (c[0]==0xff && c[2]==3) {
            expect(!c[1] && c[3]==start/120 && len==22);
            ++summaries;
            if (scenario==S::EmptyAlways || scenario==S::LateBusyThenEmpty ||
                (scenario==S::EmptyOnce && starts==3) ||
                scenario==S::EmptyChange || scenario==S::EmptyCancel) {
                expect(count==1);
                if (scenario==S::EmptyCancel) g_interrupt.SetInterrupted(true);
                if (scenario==S::EmptyChange) changed=true;
                return true;
            }
            const bool gap=scenario>=S::TwoGaps && scenario<=S::TooManyGaps &&
                (scenario==S::TooManyGaps ? start>=5 && start%2==1 :
                 start==5 || start==(scenario==S::AdjacentGaps ? 6u : 7u)) &&
                (visits[start]<=3 || (start==7 && (scenario==S::GapPersistent ||
                                                    (scenario==S::TwoGaps && visits[start]==4))));
            const bool extra=gap || (scenario==S::ExtraOnce && starts==1) ||
                             (scenario==S::ExtraAt1806 && start==1806 && starts<=1806) ||
                             (scenario>=S::ExtraTwice && scenario<=S::ExtraThree && start==5 &&
                              (starts<=5 || scenario==S::ExtraThree)) ||
                             ((scenario==S::ShortRetry || scenario==S::CancelRetry) && starts==2) ||
                             (scenario==S::ExtraAtBoundary && start==60 && starts==59);
            p[1]=BYTE(count+(scenario==S::BadCount || extra));
            p[2]=BYTE(11+(scenario==S::BadMean));
            p[3]=BYTE(11+(scenario==S::BadPeak));
            if (wrapped) {
                // 2622 * 25 = 65550. Mean 32, 16-bit peak product 14.
                p[2]=32;
                p[3]=BYTE(scenario==S::BadWrappedPeak ? 32 : 0);
            }
            return true;
        }
        expect(!memcmp(c,"\xf1\x06\x00\x06\xe6\x6c\x00\x00",8) &&
               c[8]*256u+c[9]==len && len==((count*10+3)&~3u));
        ++details;
        if (scenario==S::GapShort && start==7 && visits[start]==4) --*got;
        if (scenario==S::Short || (scenario==S::FailLater && starts==2) ||
            (scenario==S::ShortRetry && starts==3)) --*got;
        for (DWORD i=0;i<count;++i) {
            DWORD marker=start+i+1+(skip && i>=2);
            if (scenario==S::Duplicate) --marker;
            if (scenario==S::LostMarker) ++marker;
            p[i*10]=BYTE(marker%60);
            p[i*10+1]=BYTE(scenario==S::BadFrame ? 75 : 2);
            if (scenario==S::Duplicate) p[i*10+1]=0;
            if (scenario==S::RepeatedSecond && starts==1 && i==2) {
                p[i*10]=p[(i-1)*10];
                p[i*10+1]=70;
            }
            if (!i && ((scenario==S::EarlySecond && starts==1) || scenario==S::EarlyAlways)) {
                p[0]=BYTE(start%60);
                p[1]=73;
            }
            p[i*10+2]=3;
            p[i*10+3]=BYTE(starts==2 ? 145 : 140); // raw 913 or 908
            if (scenario>=S::PeakQuiet && start+i==2+(scenario==S::PeakLast ? 19u : 12u))
                p[i*10+3]=164; // 932, +24 above the local baseline
            if (wrapped) { p[i*10+2]=0x0a; p[i*10+3]=0x3e; }
        }
        return true;
    }
};
