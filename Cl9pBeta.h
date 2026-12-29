#pragma once
#include "LiteOnMeasurementWorkflow.h"
#include <span>

namespace Cl9pJitter {
// Only called after a verified CL9P interval and explicit opt-in. CL99
// 1B:BC60..BDFC and 1C:EA93. No FIFO, RF routing or calibration commands.
class BetaReader {
    ScsiDrive& drive;
    const std::function<bool()>& unchanged;
    JitterResult& result;
    struct Setting { WORD reg; BYTE idle, active; };
    static constexpr Setting gate{0x5252,0,1};
    static constexpr Setting parameters[]={
        {0x5210,0x19,0xd9},{0x5211,0xf0,0xd0},gate,{0x5248,0,0x80},{0x5249,0,7}
    };
    static constexpr Setting trigger{0x5247,0,1};
    size_t armed=0;
    bool triggered=false, cdrMode=false, preset=false;
    using Image=std::array<BYTE,8>;

    // After FF on a recorded CD-R the firmware can already own the other
    // four settings. Verify them throughout but never write or undo them.
    std::span<const Setting> Changes() const {
        if (preset) return {&gate,1};
        return parameters;
    }

    template<size_t N>
    bool Command(BYTE (&cmd)[N],BYTE* data,DWORD size) {
        if (!unchanged()) return false;
        ScsiCommandSense sense{};
        DWORD got=0;
        const bool ok=drive.SendSCSIWithDetails(cmd,BYTE(N),data,size,sense,size!=0,6,&got);
        if (sense.key==2 || sense.key==6) result.mediumChanged=true;
        return unchanged() && ok && !sense.response && got==size;
    }
    int Read(WORD reg) {
        BYTE cmd[10]{0xf1,2,0,0,BYTE(reg>>8),BYTE(reg),1};
        alignas(64) BYTE data[4]{};
        if (!Command(cmd,data,4) || data[0] || data[1] || data[2]) return -1;
        return data[3];
    }
    bool Set(Setting s,bool enable) {
        const BYTE value=enable ? s.active : s.idle;
        if (Read(s.reg)!=(enable ? s.idle : s.active) || Read(0x5220)!=0 ||
            (enable && g_interrupt.IsInterrupted())) return false;
        if (enable) { // even a failed transport may have applied the write
            if (s.reg==trigger.reg) triggered=true;
            else ++armed;
        }
        BYTE cmd[12]{0xf1,1,0,0,BYTE(s.reg>>8),BYTE(s.reg),0,0,0,value};
        return Command(cmd,nullptr,0) && ((enable && s.reg==trigger.reg) || Read(s.reg)==value);
    }
    bool State(bool active,bool detectCdr=false) {
        // Verify the XDATA address echo and idle engines before allowing a write.
        if (Read(0x8960)!=0x89 || Read(0x8961)!=0x61 || Read(0x895c)!=0xf1 ||
            Read(0x895d)!=2 || Read(0x8962)!=1 || Read(0x5220)!=0) return false;
        const int mode=Read(0x5221);
        // CD-R mode can have either the standard idle values or four
        // firmware-owned settings. Pin both choices on the first check.
        if (detectCdr && mode==0x14) cdrMode=true;
        if (mode!=(cdrMode ? 0x14 : 0x10) || Read(0x5225)!=(cdrMode ? 1 : 0) ||
            Read(0x520a)!=(cdrMode ? 8 : 0) || Read(0x5426)!=0x5f || Read(trigger.reg)!=0)
            return false;
        for (auto s:parameters) {
            const int value=Read(s.reg);
            if (detectCdr && cdrMode && s.reg==parameters[0].reg) preset=value==s.active;
            const bool enabled=active || (preset && s.reg!=gate.reg);
            if (value!=(enabled ? s.active : s.idle)) return false;
        }
        return true;
    }
    // Until bit 1 clears, only observe the trigger. Never change the
    // configuration of a busy engine or overwrite a third party's settings.
    int Wait() {
        const auto start=GetTickCount64();
        do {
            int state=Read(trigger.reg);
            if (state<0 || state>3) return -1;
            if (!(state&2)) return state;
            Sleep(12);
        } while (GetTickCount64()-start<2300);
        return -1;
    }
    bool Restore() {
        if (!armed) return true;
        int state=Wait();
        if (state<0 || (state && !triggered)) return false;
        bool ok=!state || Set(trigger,false);
        while (armed && unchanged()) {
            const auto s=Changes()[--armed];
            const int v=Read(s.reg);
            if (v!=s.idle && (v!=s.active || !Set(s,false))) ok=false;
        }
        if (!State(false)) return false;
        Sleep(50);
        return State(false) && ok;
    }
    bool Capture(Image& bytes) {
        for (size_t i=0;i<bytes.size();++i) {
            int value=Read(WORD(0x5234+i));
            if (value<0) return false;
            bytes[i]=BYTE(value);
        }
        return true;
    }
    bool Measure(Image& before,Image& after) {
        for (auto s:Changes()) {
            if (!Set(s,true)) return false;
        }
        if (!State(true) || !Capture(before) || g_interrupt.IsInterrupted()) return false;
        if (!Set(trigger,true) || Wait()!=1) return false;
        Sleep(25);
        if (Wait()!=1 || !Capture(after)) return false;
        Sleep(45);
        Image repeat{};
        return Wait()==1 && Capture(repeat) && after==repeat;
    }
public:
    BetaReader(ScsiDrive& d,const std::function<bool()>& same,JitterResult& r)
        : drive(d),unchanged(same),result(r) {}

    bool Snapshot(Cl9pJitterBlock& block,bool detectCdr) {
        triggered=false;
        if (g_interrupt.IsInterrupted() || !State(false,detectCdr) || !State(false)) {
            if (result.reason.empty() && !g_interrupt.IsInterrupted())
                result.reason="CL9P beta idle controls could not be verified. No beta settings changed.";
            return false;
        }
        Image before{},after{};
        DriveSettingsGuard undo([&] { return Restore(); });
        const bool measured=Measure(before,after);
        if (!undo.Finish()) {
            result.cleanupFailed=true;
            Console::Error("\nCould not verify CL9P beta control restoration. Stop using the drive until power cycled.\n");
            return false;
        }
        if (!measured || g_interrupt.IsInterrupted() || !unchanged()) return false;
        const auto level=[&](int i) { return ((after[i]*256+after[i+1]+512)&1023)-512; };
        Cl9pBeta b{after[0]*256+after[1],level(2),level(4),level(6)};
        // A latched tuple can survive an entire FF scan. A successful
        // command alone cannot establish that an identical result is fresh.
        // Only the low ten bits of each level belong to the measurement.
        // Changes in the unused bits cannot distinguish a retained tuple.
        for (unsigned i:{2u,4u,6u}) {
            before[i]&=3;
            after[i]&=3;
        }
        if (after!=before && b.Valid()) block.beta=b;
        return true;
    }
};
} // namespace Cl9pJitter
