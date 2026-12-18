#define NOMINMAX
#include "../ScsiDrive.h"
#include "../InterruptHandler.h"
#include "../ScsiFieldPointer.h"
#include "../ScanQualityRating.h"
#include "../ScanResults.h"
#include "../QualityScanSession.h"
#include <deque>
#include <iostream>
#include <map>
#include <utility>

// These transport doubles never open a drive or issue DeviceIoControl.
struct FakeDrive {
    std::vector<int> speedCommands;
    DWORD bytes10=0,bytes6=0,formLBA=MAXDWORD;
    int c1Checks=0;
    std::string vendor="PIONEER";
    std::deque<std::vector<BYTE>> plexPackets;
    DWORD plexStart=0, plexEnd=0;
    int plexStops=0;
    bool rejectPoll=false, rejectPlex=false;
    std::vector<DWORD> probeAddresses;
    bool cancelProbe=false, shortC2=false, errorBlockOnly=false;
    bool cancelHead=false;
    int workAfterCancel=0;
    bool oldSupported=true, failRead=false, failInit=false, failPoll=false, failStop=false;
    bool blankResponse=false, zeroCounters=false, stuckPosition=false;
    bool distinctCounterBytes=false, failReset=false;
    DWORD oldResponseBytes=256, newResponseBytes=16;
    std::deque<DWORD> pioneerReplies;
    std::deque<DWORD> pioneerWrites;
    ScsiCommandSense failure;
    bool pioneerOverflow=false;
    std::vector<unsigned> pioneerStarts;
    unsigned position=0, oldStops=0, newCommands=0;
    std::deque<unsigned> positions;
    std::vector<std::pair<unsigned,unsigned>> reads;
};
static std::map<const ScsiDrive*,FakeDrive> fake;
bool ScsiDrive::IsPlextor() { return fake[this].vendor=="PLEXTOR"; }
bool ScsiDrive::Open(wchar_t) {
    m_handle=reinterpret_cast<HANDLE>(1);
    m_balanceRestoreMax=false;
    return true;
}
bool ScsiDrive::TrySetSpeedAndVerify(int speed,int,WORD*,WORD*) {
    fake[this].speedCommands.push_back(speed);
    return true;
}
void ScsiDrive::EnsureCddaReadForm(DWORD lba) {fake[this].formLBA=lba;}
bool ScsiDrive::ProbeC1BlockErrors() {++fake[this].c1Checks;return true;}
void ScsiDrive::Close() {
    m_handle=INVALID_HANDLE_VALUE;
    LiteOnScanStop();
    m_liteonScanActive=false;
    m_liteonScanMethod=LiteOnScanMethod::Unknown;
    m_liteonScanProbed=-1;
}
bool ScsiDrive::SeekToLBA(DWORD lba) { fake[this].position=lba; return true; }
bool ScsiDrive::GetDriveInfo(std::string& vendor,std::string& model) {
    vendor=fake[this].vendor;model="BDR-S13U";return true;
}
bool ScsiDrive::ReadCdAudio(DWORD lba,DWORD count,BYTE,BYTE*,DWORD,C2ReadTrace*) {
    fake[this].reads.push_back({lba,count});
    if (fake[this].cancelHead) g_interrupt.SetInterrupted(true);
    return !fake[this].failRead;
}
bool ScsiDrive::SendSCSIWithDetails(void* raw,BYTE length,void* data,DWORD size,
    ScsiCommandSense& sense,bool input,DWORD timeout,DWORD* transferred) {
    sense={};
    if (!SendSCSIWithSense(raw,length,data,size,nullptr,nullptr,nullptr,input,timeout,transferred)) {
        sense=fake[this].failure;
        return false;
    }
    return true;
}
bool ScsiDrive::SendSCSIWithSense(void* raw,BYTE,void* data,DWORD size,
    BYTE* sk,BYTE* asc,BYTE* ascq,bool,DWORD,DWORD* transferredBytes) {
    if(transferredBytes)*transferredBytes=0;
    if(sk)*sk=0; if(asc)*asc=0; if(ascq)*ascq=0;
    auto& state=fake[this];
    const auto* cdb=static_cast<BYTE*>(raw);
    auto* out=static_cast<BYTE*>(data);
    if (cdb[0]==0xe9) {
        if (state.rejectPlex) {*sk=5;*asc=0x20;return false;}
        auto value=[](const BYTE* p) { return (DWORD(p[0])<<24)|(DWORD(p[1])<<16)|(DWORD(p[2])<<8)|p[3]; };
        if (!value(cdb+2) && !value(cdb+6)) {
            ++state.plexStops;
            return !state.failStop;
        }
        state.plexStart=value(cdb+2);
        state.plexEnd=value(cdb+6);
        return true;
    }
    if (cdb[0]==0xeb) {
        if (state.rejectPoll) {*sk=5;*asc=0x20;return false;}
        if (!transferredBytes || state.plexPackets.empty())
            throw std::runtime_error("Missing Plextor packet or transfer length");
        const auto& packet=state.plexPackets.front();
        if (packet.size()>size) throw std::runtime_error("Plextor packet too large");
        *transferredBytes=DWORD(packet.size());
        std::copy(packet.begin(),packet.end(),out);
        state.plexPackets.pop_front();
        return true;
    }
    if(cdb[0]==0x5A || cdb[0]==0x1A) {
        const bool ten=cdb[0]==0x5A;
        const DWORD n=ten ? state.bytes10 : state.bytes6;
        if (!transferredBytes || !n) return false;
        *transferredBytes=n;
        const DWORD offset=ten ? 8 : 4;
        out[ten ? 1 : 0]=static_cast<BYTE>(offset+16-(ten ? 2 : 1));
        out[offset]=0x2A;out[offset+1]=14;
        out[offset+14]=0x06;
        if (n>=offset+16) out[offset+15]=0xE4;
        return true;
    }
    if(cdb[0]==0xD8 || cdb[0]==SCSI_READ_CD) {
        state.probeAddresses.push_back((DWORD(cdb[2])<<24)|(DWORD(cdb[3])<<16)|(DWORD(cdb[4])<<8)|cdb[5]);
        if (state.cancelProbe) g_interrupt.SetInterrupted(true);
        if (!transferredBytes) throw std::runtime_error("Unvalidated C2 probe");
        *transferredBytes=state.shortC2 ? size-1 : size;
        return !state.errorBlockOnly || ((cdb[9]&6)==2 && size==AUDIO_SECTOR_SIZE+C2_POINTER_BYTES);
    }
    if(cdb[0]==0x3B && cdb[2]==0xE1 && size==32) {
        state.pioneerStarts.push_back(((unsigned(out[4])<<16)|(unsigned(out[5])<<8)|out[6])-0x6000);
        if(!transferredBytes)throw std::runtime_error("Unchecked Pioneer request");
        *transferredBytes=state.pioneerWrites.empty()?size:state.pioneerWrites.front();
        if(!state.pioneerWrites.empty())state.pioneerWrites.pop_front();
        return true;
    }
    if(cdb[0]==0x3C && cdb[2]==0xE1 && size==32) {
        if(state.pioneerReplies.empty()) throw std::runtime_error("Unexpected Pioneer read");
        const DWORD bytes=state.pioneerReplies.front();
        state.pioneerReplies.pop_front();
        if(bytes==MAXDWORD)return false;
        if(transferredBytes)*transferredBytes=bytes;
        if(bytes>=7)out[6]=2;
        if(bytes>=15){out[13]=state.pioneerOverflow?2:0;out[14]=7;}
        return true;
    }
    if(out) std::fill_n(out,size,BYTE(0));
    if(cdb[0]==0xDF) {
        if(cdb[1]==0xA3 && cdb[2]==1) {
            ++state.oldStops;
            return !state.failStop;
        }
        if(g_interrupt.IsInterrupted()) ++state.workAfterCancel;
        if(!state.oldSupported || (state.failInit && cdb[1]==0xA0)) {
            if(sk)*sk=5;
            return false;
        }
        if(cdb[1]==0x97 && state.failReset) return false;
        if(cdb[1]==0x82 && cdb[2]==5 && !state.zeroCounters) { out[1]=2; out[3]=1; out[4]=3; }
        if(cdb[1]==0x82 && cdb[2]==5 && state.distinctCounterBytes) {
            out[0]=0x01;out[1]=0x23;out[2]=0x04;out[3]=0x56;out[4]=0x78;
        }
        if(cdb[1]==0x82 && cdb[2]==5) {
            if(transferredBytes)*transferredBytes=state.oldResponseBytes;
            if(state.oldResponseBytes<size) std::fill(out+state.oldResponseBytes,out+size,BYTE(0));
        }
        return true;
    }
    if(cdb[0]==0xF3) {
        ++state.newCommands;
        if(state.failPoll) return false;
        if(transferredBytes)*transferredBytes=state.newResponseBytes;
        if(state.blankResponse) return true;
        const unsigned pos=state.positions.empty()?state.position:state.positions.front();
        if(!state.positions.empty()) state.positions.pop_front();
        if(pos==UINT32_MAX) return true; // all-zero terminal response
        const unsigned msf=pos+150;
        out[1]=static_cast<BYTE>(msf/4500);
        out[2]=static_cast<BYTE>((msf/75)%60);
        out[3]=static_cast<BYTE>(msf%75);
        out[5]=state.zeroCounters?0:4; out[7]=state.zeroCounters?0:2;
        if(state.newResponseBytes<size) std::fill(out+state.newResponseBytes,out+size,BYTE(0));
        if(!state.stuckPosition) state.position=pos+75;
        return true;
    }
    throw std::runtime_error("Unexpected command in LiteOn transport test");
}
int main() {
    int failed=0;
    auto check=[&](bool ok,const char* label) {
        std::cout<<(ok?"[PASS] ":"[FAIL] ")<<label<<"\n"; if(!ok) ++failed;
    };
    {
        ScsiDrive drive;
        drive.Open(L'X');
        auto& io=fake[&drive];
        io.vendor="PLEXTOR";
        check(drive.SupportsQCheck(65000,65037) && io.plexStart==65000 && io.plexEnd==65037 && io.plexStops==1,
            "7/10: Plextor discovery stays inside the first audio extent");
        int c1=0,c2=0,cu=0;
        DWORD lba=0;
        bool done=false;
        auto poll=[&] {return drive.PlextorQCheckPoll(c1,c2,cu,lba,done);};
        io.plexPackets.push_back({0,0,0,75,0,5,0,3});
        check(drive.PlextorQCheckStart(0,149) && !poll(),"Plextor rejects short transfers before decoding CU");
        io.rejectPoll=true;
        check(!poll(),"Plextor command rejection is a transport failure, not an empty sample");
        io.rejectPoll=false;
        io.plexPackets.push_back({0,0,0,0,0,1,0,3,0,2,0});
        check(drive.PlextorQCheckStart(0,149) && poll() && !lba && c1==1 && c2==3 && cu==2,
            "Plextor accepts address zero without interpreting counters as a position");
        io.plexPackets.push_back({0,5,0x7e,0x40,0,1,0,3,0,2,1});
        check(drive.PlextorQCheckStart(360000,374999) && poll() && lba==360000 && cu==2 && done,
            "Plextor accepts a position above the old 360000-sector cutoff");
        io.plexPackets.push_back({0,0,0,11,0,0,0,150,0,5,0,3,0,2,0});
        io.plexPackets.push_back({0,0,0,11,0,0,0,225,0,6,0,2,0,1,1});
        check(drive.PlextorQCheckStart(0,299999) && poll() && !lba && !c1 && !c2 && !cu && !done &&
            poll() && lba==150 && c1==5 && c2==3 && cu==2 && !done && drive.PlextorHasBufferedPoll() &&
            poll() && lba==225 && c1==6 && cu==1 && done,
            "Plextor uses progress to resolve an ambiguous prefix, then replays both packets once");
        check(drive.PlextorQCheckStop(),"Plextor test session stops");
    }
    {
        ScsiDrive drive; drive.Open(L'X');
        auto& io=fake[&drive];io={};io.vendor="PLEXTOR";io.rejectPlex=true;
        check(!drive.SupportsQCheck() && drive.IsOpen() && !io.plexStops && drive.SupportsLiteOnScan(),
            "A rejected Plextor opcode keeps the LiteOn backend available without stopping an unstarted session");
    }
    {
        ScsiDrive drive; drive.Open(L'X');
        auto& io=fake[&drive];io={};io.vendor="PLEXTOR";io.failStop=true;
        check(!drive.SupportsQCheck() && !drive.IsOpen() && io.plexStops==2,
            "Plextor capability cleanup is bounded and closes the handle on failure");
    }
    {
        ScsiDrive drive;
        auto& io=fake[&drive];io={};io.cancelHead=true;
        check(!drive.SupportsLiteOnScan(0,224) && io.reads.size()==1 && !io.workAfterCancel,
            "LiteOn cancellation interrupts discovery even without an evidence sink");
        g_interrupt.SetInterrupted(false);
        io={};
    }
    ScsiDrive refresh;
    auto& commands=fake[&refresh].speedCommands;
    {
        ScopedBalanceRefresh guard(refresh,24);
        refresh.Open(L'D');
        refresh.SetSpeed(4);refresh.SetSpeed(8);refresh.SetSpeed(0);refresh.SetSpeed(4);refresh.SetSpeed(0);
        check(commands==std::vector<int>{4,8,4,4,4} && refresh.BalanceRestorePending(),
            "26: TOC and hidden-track resets keep 4x through metadata, preserving explicit pregap settings");
    }
    check(commands==std::vector<int>{4,8,4,4,4,0} && !refresh.BalanceRestorePending(),
        "26: exiting preparation or cancelling at the prompt restores maximum exactly once");
    commands.clear();
    {ScopedBalanceRefresh guard(refresh,24);}
    check(commands.empty(),"26: batch reuse without a TOC refresh does not change speed");
    {ScopedBalanceRefresh guard(refresh,24);refresh.SetSpeed(0);refresh.Close();refresh.Open(L'G');}
    check(commands==std::vector<int>{4},"26: a deferred reset never transfers to another handle");
    commands.clear();
    {ScopedBalanceRefresh guard(refresh,7);refresh.SetSpeed(0);}
    check(commands==std::vector<int>{0},"Other menu operations keep their existing maximum-speed resets");
    ScsiDrive info;
    WORD read=0,write=0;
    auto& telemetry=fake[&info];
    telemetry.bytes10=23;
    check(!info.GetActualSpeed(read,write),"MODE SENSE(10) rejects a missing low speed byte despite a complete declared length");
    telemetry.bytes6=19;
    check(!info.GetActualSpeed(read,write),"MODE SENSE(6) also rejects a truncated speed field");
    telemetry.bytes6=20;
    check(info.GetActualSpeed(read,write) && read==1764,"Complete six-byte-command response can recover a short MODE SENSE(10)");
    telemetry.bytes6=0;telemetry.bytes10=24;
    check(info.GetActualSpeed(read,write) && read==1764,"Complete MODE SENSE(10) retains both speed bytes");
    telemetry.bytes10=513;telemetry.bytes6=256;
    check(!info.GetActualSpeed(read,write),"Impossible transferred lengths never confirm the current speed");
    ScsiDrive compact;
    auto& probe=fake[&compact];
    check(compact.CheckBalanceC2Support(0x012345) && compact.ActiveC2Mode()==C2Mode::ErrorBlock &&
        probe.formLBA==0x012345 && probe.probeAddresses==std::vector<DWORD>{0x012345} && !probe.c1Checks,
        "26: Pioneer MMC C2 uses the audio LBA and omits the three-zone C1 probe");
    probe.vendor="PLEXTOR";probe.probeAddresses.clear();
    check(compact.CheckBalanceC2Support(4567) && compact.ActiveC2Mode()==C2Mode::PlextorD8 &&
        probe.probeAddresses==std::vector<DWORD>{4567} && !probe.c1Checks,
        "26: Plextor D8 uses the supplied audio LBA");
    probe.vendor="PIONEER";
    check(compact.CheckBalanceC2Support(4567) && !compact.SupportsC1BlockErrors() && !probe.c1Checks,
        "26: a previous D8 mode cannot establish MMC counter reliability");
    probe.probeAddresses.clear();probe.errorBlockOnly=true;
    check(compact.CheckBalanceC2Support(4567) && compact.ActiveC2Mode()==C2Mode::ErrorBlock &&
        probe.probeAddresses==std::vector<DWORD>{4567} && !probe.c1Checks,
        "26: MMC requests just the 294-byte bitmap at the audio address");
    probe.errorBlockOnly=false;probe.shortC2=true;
    check(!compact.CheckBalanceC2Support(123) && compact.ActiveC2Mode()==C2Mode::NotSupported,
        "26: short C2 replies cannot establish a usable transport");
    probe.shortC2=false;probe.cancelProbe=true;probe.probeAddresses.clear();
    check(!compact.CheckBalanceC2Support(987) && probe.probeAddresses==std::vector<DWORD>{987},
        "26: cancellation during C2 discovery prevents further probing");
    g_interrupt.SetInterrupted(false);probe.cancelProbe=false;probe.probeAddresses.clear();
    check(compact.CheckC2Support() && probe.c1Checks==1 && probe.probeAddresses==std::vector<DWORD>{0},
        "Standard capability discovery retains its original C1 characterization");
    {
        ScsiDrive cancelled;
        auto& transport=fake[&cancelled];
        transport.cancelHead=true;
        BalanceProbeEvidence evidence;
        check(!cancelled.SupportsLiteOnScan(0,224,&evidence) && transport.reads.size()==1 &&
            !transport.workAfterCancel && !transport.newCommands && transport.oldStops==1,
            "26: cancellation in the first head chunk allows only probe cleanup");
        g_interrupt.SetInterrupted(false);
        transport.cancelHead=false;
        transport.failRead=true;
        check(cancelled.SupportsLiteOnScan(0,224,&evidence) && evidence.incompleteHead && evidence.HardwareWarning(),
            "26: valid LiteOn packets do not imply complete preliminary head reads");
        transport.reads.clear();
        transport.cancelHead=true;
        ScopedBalanceReads scope(cancelled,&evidence);
        int a=0,b=0,c=0;
        DWORD at=0;
        bool done=false;
        check(cancelled.LiteOnScanStart(0,224) && !cancelled.LiteOnScanPoll(a,b,c,at,done) &&
            cancelled.LiteOnScanStop() && transport.reads.size()==1 && !transport.workAfterCancel,
            "26: active sweep cancellation skips remaining head reads and vendor polls");
        g_interrupt.SetInterrupted(false);
    }
    for (auto positions:{std::deque<unsigned>{10000,10075},std::deque<unsigned>{0,10000},
                         std::deque<unsigned>{75,0}}) {
        ScsiDrive invalid;
        fake[&invalid]={};
        fake[&invalid].oldSupported=false;
        fake[&invalid].positions=positions;
        BalanceProbeEvidence evidence;
        check(!invalid.SupportsLiteOnScan(0,2999,&evidence) && evidence.invalidPosition &&
            evidence.HardwareWarning() && !evidence.liteOnC2 && !evidence.liteOnCu,
            "26: out-of-range or regressing F3 probe positions cannot identify disc errors");
    }
    ScsiDrive measured;
    BalanceProbeEvidence observed;
    check(measured.SupportsLiteOnScan(0,224,&observed) && measured.LiteOnScanMeasuresCu() &&
        fake[&measured].newCommands==0,
        "Actual probe chooses measured intervals before the alternate protocol");
    check(observed.liteOnCu==9 && observed.liteOnC2==3,
        "26: all three measured probe intervals retain C2 and CU");
    BalanceProbeEvidence cached;
    check(measured.SupportsLiteOnScan(0,224,&cached) && !cached.HardwareWarning(),
        "26: cached capability cannot replay earlier preliminary counters");
    ScsiDrive stopFailure;
    stopFailure.Open(L'X');
    fake[&stopFailure].failStop=true;
    BalanceProbeEvidence beforeClose;
    check(!stopFailure.SupportsLiteOnScan(0,74,&beforeClose) && !stopFailure.IsOpen() &&
        fake[&stopFailure].oldStops==2 && !fake[&stopFailure].newCommands &&
        beforeClose.liteOnCu==3 && beforeClose.liteOnC2==1,
        "26: probe stop failure retains decoded C2 and CU and closes after two attempts");
    fake[&measured].reads.clear();
    check(measured.LiteOnScanStart(0,104),"Measured scan starts with exact requested range");
    int c1=0,c2=0,cu=0; DWORD lba=0,sectors=0; bool done=false,valid=false;
    std::vector<ScanQuality::C1Interval> samples;
    check(measured.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) &&
        valid && !done && lba==0 && sectors==75 && cu==3,
        "First host-driven sample carries measured coverage and actual CU");
    samples.push_back({lba,sectors,c1});
    check(measured.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) &&
        valid && done && lba==75 && sectors==30,
        "Final partial interval ends exactly at the requested last sector");
    samples.push_back({lba,sectors,c1});
    check(ScanQuality::SummarizeC1(samples).RateAvailable() &&
        ScanQuality::SummarizeC1(samples).measuredSectors==105,
        "Actual driver samples support measured C1 rates and correct coverage");
    bool bounded=true;
    for(auto [start,count]:fake[&measured].reads) bounded &= count<=16 && start+count<=105;
    check(bounded,"No host read extends beyond the requested range");
    const auto reads=fake[&measured].reads.size();
    check(measured.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) && done && !valid &&
        sectors==0 && fake[&measured].reads.size()==reads,
        "Polling after completion cannot duplicate the final sample");
    measured.LiteOnScanStop();
    check(!measured.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) && !valid,
        "Stopped sessions cannot return stale observations");
    measured.LiteOnScanStart(0,74);
    fake[&measured].distinctCounterBytes=true;
    check(measured.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) && valid &&
        c1==0x0123 && c2==0x0456 && cu==0x78,
        "DF 82 05 preserves both bytes of C2 separately from C1 and CU (QPxTool field map)");
    fake[&measured].distinctCounterBytes=false;
    measured.LiteOnScanStop();

    for(DWORD length : {0UL, 1UL, 2UL, 3UL, 4UL, 257UL}) {
        check(measured.LiteOnScanStart(0,74),"Measured scan control commands can return no payload");
        fake[&measured].oldResponseBytes=length;
        c1=c2=cu=99; sectors=75; done=valid=true;
        check(!measured.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) &&
            !valid && !done && sectors==0 && c1==0 && c2==0 && cu==0,
            "Missing/truncated/oversized DF counter response cannot become a clean measured sample");
        measured.LiteOnScanStop();
    }
    fake[&measured].oldResponseBytes=5; fake[&measured].zeroCounters=true;
    measured.LiteOnScanStart(0,74);
    check(measured.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) &&
        valid && done && sectors==75 && c1==0 && c2==0 && cu==0,
        "A complete five-byte DF counter payload preserves genuine zero observations");
    measured.LiteOnScanStop();
    fake[&measured].oldResponseBytes=256; fake[&measured].zeroCounters=false;

    measured.LiteOnScanStart(75,149);
    fake[&measured].failReset=true;
    check(!measured.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) &&
        valid && lba==75 && sectors==75 && c2==1 && cu==3,
        "26: decoded C2 and CU survive a failed DF counter reset as raw evidence");
    fake[&measured].failReset=false;
    measured.LiteOnScanStop();

    ScsiDrive shortProbe;
    fake[&shortProbe].oldResponseBytes=4; fake[&shortProbe].newResponseBytes=7;
    check(!shortProbe.SupportsLiteOnScan(),
        "Neither truncated protocol can establish scanner support");
    fake[&shortProbe].oldResponseBytes=5;
    check(shortProbe.SupportsLiteOnScan() && shortProbe.LiteOnScanMeasuresCu(),
        "A failed short-response probe can recover when complete counters arrive");

    ScsiDrive counter; fake[&counter].oldSupported=false;
    BalanceProbeEvidence alternate;
    check(counter.SupportsLiteOnScan(0,224,&alternate) && !counter.LiteOnScanMeasuresCu() &&
        alternate.liteOnC2==4 && alternate.liteOnCu==0,
        "Fallback retains both validated F3 probe positions and has no CU");
    check(measured.LiteOnScanMeasuresCu() && measured.SupportsLiteOnScan(),
        "Probing another drive cannot change a cached drive's protocol");

    for(DWORD length : {0UL, 1UL, 2UL, 3UL, 4UL, 5UL, 6UL, 7UL, 17UL}) {
        fake[&counter].newResponseBytes=16;
        check(counter.LiteOnScanStart(0,200),"Alternate scan starts with a complete response");
        fake[&counter].newResponseBytes=length;
        c1=c2=cu=99; sectors=75; done=valid=true;
        check(!counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) &&
            !valid && !done && sectors==0 && c1==0 && c2==0 && cu==0,
            "Incomplete F3 position/counter fields cannot become a sample or completion marker");
        counter.LiteOnScanStop();
        check(!counter.LiteOnScanStart(0,200),
            "Alternate scan initialization rejects incomplete response fields");
    }
    fake[&counter].newResponseBytes=8; fake[&counter].zeroCounters=true;
    check(counter.LiteOnScanStart(0,200) &&
        counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) && valid &&
        c1==0 && c2==0 && cu==0,
        "A complete eight-byte F3 payload preserves genuine zero observations");
    counter.LiteOnScanStop();
    fake[&counter].newResponseBytes=16; fake[&counter].zeroCounters=false;
    check(counter.LiteOnScanStart(0,200),"Counter-only fallback starts");
    fake[&counter].positions={0,75,75,150,225};
    bool all=true; unsigned accepted=0;
    for(int i=0;i<5;++i) {
        all &= counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid);
        if(valid) { ++accepted; all &= lba<=200 && sectors==0 && cu==0; }
    }
    check(all && accepted==3 && done && !valid,
        "Duplicate polls and out-of-range end markers are not recorded as samples");
    counter.LiteOnScanStop();

    counter.LiteOnScanStart(0,244854);
    fake[&counter].positions={170625,170700,170626};
    counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid);
    counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid);
    check(!counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) && !done && !valid,
        "A backward position invalidates the pass instead of inflating totals or claiming completion");
    counter.LiteOnScanStop();

    counter.LiteOnScanStart(0,244854);
    fake[&counter].positions={244800,244875};
    counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid);
    check(counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) &&
        done && !valid && lba==244854,
        "The user's 244875 marker finishes without exporting an out-of-range observation");
    counter.LiteOnScanStop();

    counter.LiteOnScanStart(0,244854);
    fake[&counter].positions={300,UINT32_MAX};
    counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid);
    check(!counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) && !done,
        "An early terminal response cannot produce a clean completed recheck");
    counter.LiteOnScanStop();
    counter.LiteOnScanStart(0,1000);
    fake[&counter].failPoll=true;
    check(!counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) && !done && !valid,
        "Transport failure is distinct from successful completion");
    fake[&counter].failPoll=false;
    counter.LiteOnScanStop();

    measured.LiteOnScanStart(0,74);
    fake[&measured].failRead=true;
    DWORD attempted=0;
    check(measured.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid,&attempted) &&
        valid && sectors==0 && attempted==75 && c1==2 && cu==3,
        "Failed head reads retain observed counts without fabricating measured duration");
    fake[&measured].failRead=false;
    measured.LiteOnScanStop();

    ScsiDrive managed;
    managed.Open(L'X');
    check(managed.SupportsLiteOnScan(), "26: measured transport for managed start failure");
    auto& managedState=fake[&managed];
    managedState.failInit=managedState.failStop=true;
    managedState.oldStops=0;
    {
        QualityScanSession session([&]{return managed.LiteOnScanStop();});
        check(!managed.LiteOnScanStart(0,74,true) && !managedState.oldStops &&
            !session.Finish(), "26: failed initialization leaves cleanup to the owning session");
        managed.CloseAfterScanFailure();
    }
    check(!managed.IsOpen() && managedState.oldStops==2,
        "26: initialization, stop, close and destruction share one retry budget");
    ScsiDrive initFailure; fake[&initFailure].failInit=true;
    check(initFailure.SupportsLiteOnScan() && !initFailure.LiteOnScanMeasuresCu() &&
        fake[&initFailure].oldStops>0,
        "Partially initialized measured protocol is stopped before fallback");
    measured.LiteOnScanStart(0,74);
    fake[&measured].failStop=true;
    check(!measured.LiteOnScanStop() && !measured.LiteOnScanStart(150,224),
        "A failed stop cannot silently start a new overlapping scan");
    fake[&measured].failStop=false;
    check(measured.LiteOnScanStop() && measured.LiteOnScanStart(150,224),
        "A successful cleanup allows the next scan to start with fresh state");
    measured.LiteOnScanStop();
    ScsiDrive blank;
    fake[&blank].oldSupported=false; fake[&blank].blankResponse=true;
    check(!blank.SupportsLiteOnScan() && !blank.LiteOnScanStart(0,1000),
        "All-zero placeholder responses cannot establish scan support or start a scan");
    fake[&blank].blankResponse=false; fake[&blank].stuckPosition=true;
    check(!blank.SupportsLiteOnScan(),
        "Repeated nonzero position packets cannot establish a functioning scanner");
    fake[&blank].stuckPosition=false; fake[&blank].zeroCounters=true;
    check(blank.SupportsLiteOnScan() && !blank.LiteOnScanMeasuresCu(),
        "A failed probe remains retryable and advancing zero-error responses establish support");

    counter.LiteOnScanStart(0,244854);
    fake[&counter].positions={300,300,300};
    fake[&counter].zeroCounters=true;
    DWORD wanted=75;
    const bool clean=counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid,&wanted) && valid && !c2;
    fake[&counter].zeroCounters=false;
    check(clean && counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid,&wanted) &&
        valid && c2==2 && !sectors && !wanted && lba==300 &&
        counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) && !valid,
        "An increased F3 repeat preserves C2 once without guessing its extent");
    counter.LiteOnScanStop();
    counter.LiteOnScanStart(0,244854);
    fake[&counter].positions={300,375,450,525,300000};
    for(int i=0;i<4;++i) counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid);
    check(!counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) && !done && !valid,
        "A large jump beyond the requested end cannot complete a partial pass");
    counter.LiteOnScanStop();
    counter.LiteOnScanStart(0,244854);
    fake[&counter].positions={300,244854};
    counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid);
    check(!counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) && !done,
        "A large jump exactly onto the endpoint is also rejected");
    counter.LiteOnScanStop();
    counter.LiteOnScanStart(0,244854);
    fake[&counter].positions={300000};
    check(!counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) && !done,
        "An end marker before any in-range observation cannot complete a scan");
    counter.LiteOnScanStop();
    counter.LiteOnScanStart(0,244854);
    fake[&counter].positions={244800,UINT32_MAX};
    counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid);
    check(counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid) && done && !valid,
        "A terminal marker after reaching the final interval finishes without an extra sample");
    counter.LiteOnScanStop();
    counter.LiteOnScanStart(0,150);
    fake[&counter].positions={0,75,150};
    bool exactEnd=true;
    for(int i=0;i<3;++i) exactEnd &= counter.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid);
    check(exactEnd && done && valid && lba==150,
        "An ordinary 75-sector advance onto the exact endpoint remains valid");
    counter.LiteOnScanStop();

    measured.LiteOnScanStart(0,299);
    fake[&measured].failRead=true; fake[&measured].zeroCounters=true;
    QCheckResult coverageProof; coverageProof.totalC2=9; coverageProof.graphSectors=300;
    for(int i=0;i<4;++i) {
        measured.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid);
        if(valid) { QCheckSample s; s.lba=lba; s.measuredSectors=sectors;
            s.c1=c1; s.c2=c2; s.cu=cu; coverageProof.c2RecheckSamples.push_back(s); }
    }
    coverageProof.c2RecheckCompleted=done;
    check(!HasCompleteQCheckCoverage(coverageProof.c2RecheckSamples,0,300) &&
        ClassifyQCheckC2Stability(coverageProof)==QCheckC2Stability::RecheckIncomplete,
        "A finished loop where every head read failed cannot classify zero counters as a clean recheck");
    measured.LiteOnScanStop();
    fake[&measured].failRead=false;
    measured.LiteOnScanStart(0,299);
    coverageProof.c2RecheckSamples.clear();
    for(int i=0;i<4;++i) {
        measured.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid);
        if(valid) { QCheckSample s; s.lba=lba; s.measuredSectors=sectors;
            coverageProof.c2RecheckSamples.push_back(s); }
    }
    coverageProof.recheckStartupCacheCleared=true;
    check(HasCompleteQCheckCoverage(coverageProof.c2RecheckSamples,0,300) &&
        ClassifyQCheckC2Stability(coverageProof)==QCheckC2Stability::RecheckCountersUnverified,
        "Full coverage and fresh reads cannot validate an entirely silent decoder");
    measured.LiteOnScanStop();
    coverageProof.c2RecheckSamples[1].measuredSectors=0;
    check(ClassifyQCheckC2Stability(coverageProof)==QCheckC2Stability::RecheckIncomplete,
        "One unverified interval is enough to withhold a clean recheck");
    coverageProof.c2RecheckTotal=2;
    check(ClassifyQCheckC2Stability(coverageProof)==QCheckC2Stability::LocationUnknown,
        "Positive C2 evidence survives incomplete coverage without inventing an overlap");
    coverageProof.c2RecheckTotalCU=1;
    check(ClassifyQCheckC2Stability(coverageProof)==QCheckC2Stability::Unrecoverable,
        "Positive CU evidence survives incomplete coverage");

    measured.LiteOnScanStart(0,74);
    {
        QualityScanSession session([&]() { return measured.LiteOnScanStop(); });
        fake[&measured].failStop=true;
        const auto stopsBefore=fake[&measured].oldStops;
        check(!session.Stop() && fake[&measured].oldStops==stopsBefore+2,
            "Workflow cleanup reports failure after bounded attempts instead of marking itself stopped");
        fake[&measured].failStop=false;
        check(session.Stop() && fake[&measured].oldStops==stopsBefore+3,
            "A failed workflow stop remains retryable when transport recovers");
        check(session.Stop() && fake[&measured].oldStops==stopsBefore+3,
            "Confirmed cleanup is idempotent and sends no extra stop commands");
    }
    measured.LiteOnScanStart(0,74);
    const auto cancelStops=fake[&measured].oldStops;
    { QualityScanSession cancelled([&]() { return measured.LiteOnScanStop(); }); }
    check(fake[&measured].oldStops==cancelStops+1 &&
        !measured.LiteOnScanPoll(c1,c2,cu,lba,done,&sectors,&valid),
        "Leaving a cancelled workflow stops its active session");
    ScsiDrive failedCleanup;
    fake[&failedCleanup].failInit=true; fake[&failedCleanup].failStop=true;
    check(!failedCleanup.SupportsLiteOnScan() && fake[&failedCleanup].newCommands==0 &&
        !failedCleanup.LiteOnScanStart(0,74),
        "Failed probe cleanup closes the session and prevents unsafe protocol fallback");
    ScsiDrive pioneer;
    ScsiDrive lateProbe;
    auto& later=fake[&lateProbe];
    later.pioneerReplies={14,14,32};
    check(lateProbe.SupportsPioneerScan({{50,124},{900,1124}}) &&
        later.pioneerStarts==std::vector<unsigned>{50,50,975},
        "Pioneer confirms support in another audio region when the first window is damaged");
    ScsiDrive temporary;
    auto& fault=fake[&temporary];
    fault.pioneerReplies={14,MAXDWORD,32};
    check(!temporary.SupportsPioneerScan() && temporary.SupportsPioneerScan() &&
        fault.pioneerStarts.size()==3,
        "A transport failure during a malformed probe retry does not disable future E1 scans");
    ScsiDrive deferred;
    auto& oldError=fake[&deferred];
    oldError.failure.response=0x71;oldError.failure.key=5;oldError.failure.asc=0x20;oldError.failure.hasCodes=true;
    oldError.pioneerReplies={MAXDWORD,32};
    check(!deferred.SupportsPioneerScan() && deferred.SupportsPioneerScan(),
        "Deferred sense cannot permanently reject the current E1 probe");
    ScsiDrive rejected;
    auto& unsupported=fake[&rejected];
    unsupported.failure=oldError.failure;unsupported.failure.response=0x72;
    unsupported.pioneerReplies={MAXDWORD,32};
    check(!rejected.SupportsPioneerScan({{0,999}}) && !rejected.SupportsPioneerScan() &&
        unsupported.pioneerStarts.size()==1,
        "A definitive current unsupported opcode stops further Pioneer probes");
    ScsiDrive request;
    auto& writes=fake[&request];
    writes.pioneerWrites={14,32,31,0};writes.pioneerReplies={32};
    check(request.PioneerScanStart(150,299) &&
        request.PioneerScanPoll(c1,c2,cu,lba,done,&valid,&sectors) &&
        valid && !done && lba==150 && sectors==75 && c1==7 &&
        writes.pioneerStarts==std::vector<unsigned>{150,150} && writes.pioneerReplies.empty(),
        "Short E1 requests retry at the same address without reading stale counters");
    check(request.PioneerScanPoll(c1,c2,cu,lba,done,&valid,&sectors) && !valid &&
        done && sectors==0 && lba==225 && writes.pioneerStarts.size()==4 && !c1 && !c2,
        "Two short Pioneer requests create a gap without consuming a response");
    request.PioneerScanStop();
    ScsiDrive boundedProbe;
    check(boundedProbe.SupportsLiteOnScan(200,239) && !fake[&boundedProbe].reads.empty() &&
        std::all_of(fake[&boundedProbe].reads.begin(),fake[&boundedProbe].reads.end(),
            [](auto read){return read.first>=200 && read.first+read.second<=240;}),
        "The MediaTek capability probe stays inside the first audio extent");
    auto& e1=fake[&pioneer];
    e1.pioneerReplies={0,14,14,32};
    check(!pioneer.SupportsPioneerScan() && pioneer.SupportsPioneerScan(),
        "A truncated Pioneer probe cannot establish support or permanently disable the drive");
    e1.pioneerStarts.clear();
    e1.pioneerReplies={14,32,0,14,32};
    check(pioneer.PioneerScanStart(0,158) &&
        pioneer.PioneerScanPoll(c1,c2,cu,lba,done,&valid,&sectors) &&
        valid && !done && lba==0 && sectors==75 && c1==7 && c2==2 && cu==0 &&
        e1.pioneerStarts==std::vector<unsigned>{0,0},
        "Pioneer retries the same E1 interval after a truncated C1 field");
    check(pioneer.PioneerScanPoll(c1,c2,cu,lba,done,&valid,&sectors) &&
        !valid && !done && lba==75 && sectors==0 && c1==0 && c2==0,
        "Two truncated E1 replies leave a gap without admitting partial E22 or a clean sample");
    check(pioneer.PioneerScanPoll(c1,c2,cu,lba,done,&valid,&sectors) &&
        valid && done && lba==150 && sectors==9 && e1.pioneerReplies.empty() &&
        e1.pioneerStarts==std::vector<unsigned>{0,0,75,75,150},
        "Pioneer keeps the final short interval at its actual LBA after a missing sample");
    pioneer.PioneerScanStop();
    e1.pioneerReplies={32,32};e1.pioneerOverflow=true;
    check(pioneer.PioneerScanStart(90,100) && pioneer.PioneerScanPoll(c1,c2,cu,lba,done,&valid,&sectors) &&
        !valid && done && sectors==0 && e1.pioneerReplies.empty(),
        "Pioneer rejects repeated out-of-range counters even on the last interval");
    pioneer.PioneerScanStop();
    std::cout<<(failed?"Transport tests failed.\n":"All LiteOn and Pioneer transport tests passed.\n");
    return failed?1:0;
}
