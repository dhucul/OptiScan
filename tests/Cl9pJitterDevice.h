#pragma once

// Menu 31 transport fixture. Independent of the legacy DF trial state.
struct Cl9pJitterDevice {
    enum class S { None, Good, Hole, BadMean, BadPeak, BadCount, BadFrame, Duplicate, Short,
                   Busy, WrongEnd, Cancel, Change, SpeedChanged, OtherRate, LostMarker, FailLater,
                   CancelLater, CancelWrongSpeed, PeakWrap, BadWrappedPeak, LateOnce, LateReread,
                   PreviousAbort, AbortOnce, AbortAlways, AbortSpeed, AbortChange };
    S scenario=S::None;
    DWORD start=0,end=0;
    int starts=0, summaries=0, details=0, polls=0;
    bool running=false, aborted=false;

    bool Send(const BYTE* c,BYTE size,BYTE* p,DWORD len,ScsiCommandSense& sense,
              bool in,DWORD* got,WORD& read,bool& changed) {
        auto expect=[](bool ok) { if (!ok) throw std::runtime_error("unexpected CL9P command"); };
        expect(got && in==bool(len) && bool(p)==in && size==(c[0]==0xff ? 12 : 10));
        sense={};sense.key=0;
        if (p) memset(p,0,len);
        *got=len;
        if (c[0]==0xff && c[2]==1) {
            expect(!running && !len && c[1]==0x10 && !c[3] && !c[4] && !c[7] && !c[8] && !c[11]);
            start=c[5]*60u+c[6];
            end=c[9]*60u+c[10]+1;
            expect(start>=2 && end>start && c[5]==c[9] && c[9]<80 && c[6]<60 && c[10]<60);
            ++starts;
            running=true;
            aborted=false;
            if (scenario==S::Cancel ||
                (starts==2 && (scenario==S::CancelLater || scenario==S::CancelWrongSpeed)))
                g_interrupt.SetInterrupted(true);
            if (scenario==S::Change) changed=true;
            return true;
        }
        if (c[0]==0xff && c[2]==2) {
            expect(!c[1] && len==6);
            ++polls;
            if (scenario==S::Busy) p[0]=3;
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
            else if (running) {
                p[0]=1;
                p[3]=BYTE(end/60);
                p[4]=BYTE(end%60+(scenario==S::WrongEnd || (scenario==S::LateOnce && starts==1) ||
                                  (scenario==S::LateReread && starts==2)));
                running=false;
                if (scenario==S::SpeedChanged || (scenario==S::CancelWrongSpeed && starts==2)) read=3520;
            }
            return true;
        }
        const bool skip=(scenario==S::Hole || scenario==S::LostMarker || scenario==S::LateReread) && starts==1;
        const bool wrapped=scenario==S::PeakWrap || scenario==S::BadWrappedPeak;
        const DWORD count=end-start-skip;
        expect(starts && !running && count);
        if (c[0]==0xff && c[2]==3) {
            expect(!c[1] && c[3]==start/120 && len==22);
            ++summaries;
            p[1]=BYTE(count+(scenario==S::BadCount));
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
        if (scenario==S::Short || (scenario==S::FailLater && starts==2)) --*got;
        for (DWORD i=0;i<count;++i) {
            DWORD marker=start+i+1+(skip && i>=2);
            if (scenario==S::Duplicate && i==2) --marker;
            if (scenario==S::LostMarker && starts==2) ++marker;
            p[i*10]=BYTE(marker%60);
            p[i*10+1]=BYTE(scenario==S::BadFrame ? 75 : 2);
            p[i*10+2]=3;
            p[i*10+3]=BYTE(starts==2 ? 145 : 140); // raw 913 or 908
            if (wrapped) { p[i*10+2]=0x0a; p[i*10+3]=0x3e; }
        }
        return true;
    }
};
