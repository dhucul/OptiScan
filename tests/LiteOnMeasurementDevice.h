#pragma once
// Test-only transport and isolated output folder. Each measurement test
// executable uses this fixture in one translation unit.
#define NOMINMAX
#include "../MainMenu.h"
#include "../GuiWorker.h"
#include "../ScsiFieldPointer.h"
#include "IhasServoDevice.h"
#include "Cl9pJitterDevice.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <cstring>
#include <algorithm>

namespace fs=std::filesystem;
namespace Accessibility { inline bool enabled=true; bool IsEnabled(){return enabled;} }

enum class Case {
    Control, Legacy, Reject, Gate, Transient, ShortTrial, Short0, Short6, Short11,
    Empty, LateEmpty, Retry, BadMSF, Jump, Rewind, Offset, SwitchOrigin, ZeroValues,
    Seek, Head, CancelInit, CancelHead, CancelLast, CancelMiddle, CancelRestore,
    Swap, Reopen, ChangeSense, FailedPoll, NoRate, Refused, BadRestore, BlockLog,
    BlockPartial, NoIdentity, Deferred, BadInit, ShortLegacy, Stale, FailProbeHead,
    OneChunk, Clamp, Ignore, NoReadback, ProbeReopen, FailedIdentity, Pioneer, Duplicate, LostDrive, CancelSet,
    BadLength80, BadLength12, BadFrame, NoSense, ClearedDuringProbe, ZeroPosition,
    CancelRestart, RejectRestart, LegacyAbsolute,
    RecoverRestore, IgnoreThenRefuse, GateSwap, MidChange, CancelChanged, ChangeDuringProbe,
    CancelEnterCommit, CancelLeaveCommit, Replay, RetryTrial, EmptyTrial, InvalidTrial, PaddingOnly,
    Qualified, BadRestartLength, Short15, Overlong, RejectTrial, CancelTrial, DeferredData, FailStartHead,
    ServoOpcode, BadTrialInit, MediumAtEnd, DeferredOpcode, IncompleteSense, FailedWithData,
    ShortHead, NoField, NoQualifier, MalformedSense, MalformedInit, RecoveredData,
    Cdr, CdrLowerWrite, CdrWriteChanged, RomWithWrite, UnknownWithWrite,
    CdrPreset, RomPreset, CdrZeroPreset, CancelAtHundred
};
struct Device {
    IhasServoDevice ihas;
    bool jitterMenu=false, shiftedOpticalQ=false;
    Cl9pJitterDevice cl9p;
    Case test=Case::Control;
    WORD read=3520,write=5280,profile=0;
    int sets=0, probes=0, trials=0, polls=0, seeks=0, gateCalls=0, postCancel=0, modes=0;
    bool changed=false, wrongWrite=false;
    DWORD gateFirst=0,gateLast=0;
    int chunks=0, readsAfterSwap=0, commandsAfterSwap=0, stopsAfterSwap=0, legacySpeedCalls=0;
    std::vector<std::pair<DWORD,DWORD>> heads;
    std::vector<DWORD> addresses, initializations, positioning;
    explicit Device(Case c):test(c){}
} dev(Case::Control);
static bool is(Case c){return dev.test==c;}

bool ScsiDrive::Open(wchar_t) {
    m_handle=nullptr;
    ++m_openSession;
    m_jitter={};m_feTe={};m_liteonScanActive=false;m_liteonScanProbed=-1;
    return true;
}
void ScsiDrive::Close(){m_handle=INVALID_HANDLE_VALUE;m_jitter={};m_feTe={};}
bool ScsiDrive::TestUnitReady(){return true;}
bool ScsiDrive::WaitForDriveReady(int){return true;}
std::optional<MediaIdentity> ScsiDrive::ReadMediaIdentity() const {
    if(is(Case::NoIdentity))return std::nullopt;
    return MediaIdentity{m_openSession,(dev.changed || dev.ihas.changed)?2u:1u};
}
bool ScsiDrive::TrySetSpeedAndVerify(int,int,WORD*,WORD*){++dev.legacySpeedCalls;return false;}
bool ScsiDrive::DetectChipset(ChipsetInfo&){throw std::runtime_error("unexpected chipset query");}
static void be16(BYTE* p,int n){p[0]=BYTE(n>>8);p[1]=BYTE(n);}
bool ScsiDrive::SendSCSI(void* cdb,BYTE size,void* data,DWORD len,bool in,DWORD timeout){
    return SendSCSIWithSense(cdb,size,data,len,nullptr,nullptr,nullptr,in,timeout);
}
bool ScsiDrive::SendSCSIWithSense(void* arg,BYTE,void* data,DWORD len,BYTE* key,BYTE* asc,BYTE*,bool,DWORD,DWORD* got){
    const BYTE* c=static_cast<BYTE*>(arg);
    BYTE* p=static_cast<BYTE*>(data);
    if(p)memset(p,0,len);
    if(got)*got=0;
    switch(c[0]){
    case 0xdf:
        if(dev.changed){
            if(c[1]==0xa3 && c[2]==1)++dev.stopsAfterSwap;
            else ++dev.commandsAfterSwap;
        }
        if(c[1]!=0xa3 && c[1]!=0xa0 && c[1]!=0x82 && c[1]!=0x97)
            throw std::runtime_error("unexpected quality command");
        if(got)*got=len;
        return !is(Case::Gate) || (c[1]==0xa3 && c[2]==1);
    case 0xf3:
        if(dev.changed)++dev.commandsAfterSwap;
        return false;
    case 0xbe: {
        // Exercise the production quality gate and 16-sector head reads.
        const DWORD at=(DWORD(c[2])<<24)|(DWORD(c[3])<<16)|(DWORD(c[4])<<8)|c[5];
        const DWORD count=c[8];
        if(!count || count>16 || len!=count*AUDIO_SECTOR_SIZE)
            throw std::runtime_error("unexpected READ CD geometry");
        *got=len;p[0]=1;
        if(dev.changed)++dev.readsAfterSwap;
        if(m_liteonScanActive){
            if(is(Case::GateSwap) && !dev.gateCalls)dev.changed=true;
            if(!dev.gateCalls++)dev.gateFirst=at;
            dev.gateLast=at+count-1;
            return true;
        }
        if(!m_jitter.active && !m_feTe.active){
            dev.positioning.push_back(at);
            if(is(Case::FailProbeHead) || (is(Case::FailStartHead) && dev.positioning.size()==2)){
                *key=3;*asc=0x11;return false;
            }
            return true;
        }
        ++dev.chunks;
        if(is(Case::MidChange) && dev.chunks==1)dev.changed=true;
        if(at==(m_feTe.active ? m_feTe.cursor : m_jitter.cursor))dev.heads.emplace_back(at,0);
        auto& [begin,n]=dev.heads.back();
        if(at!=begin+n)throw std::runtime_error("non-contiguous chunk");
        n+=count;
        if(is(Case::CancelHead))g_interrupt.SetInterrupted(true);
        if(is(Case::Reopen) && dev.chunks==6)++m_openSession;
        if(is(Case::LostDrive) && dev.chunks==6)Close();
        if(is(Case::ShortHead) && at==16)--*got;
        if(is(Case::Head) || (is(Case::OneChunk) && at==16)){
            *key=3;*asc=0x11;return false;
        }
        return true;
    }
    case 0x12:
        if(is(Case::FailedIdentity)){++m_openSession;return false;}
        if(c[1]){p[1]=0x80;p[3]=1;p[4]='X';*got=5;return true;}
        memset(p+8,' ',28);p[0]=5;p[4]=31;
        if(is(Case::Pioneer))memcpy(p+8,"PIONEER",7);else memcpy(p+8,"FAKE",4);
        memcpy(p+16,"SYNTHETIC",9);memcpy(p+32,"1.00",4);
        if(dev.ihas.scenario!=IhasServoDevice::S::None)dev.ihas.Inquiry(p);
        if(dev.cl9p.scenario!=Cl9pJitterDevice::S::None)dev.ihas.Inquiry(p);
        *got=36;return true;
    case 0x46:
        if(!dev.profile || c[2] || c[3])return false;
        // GET CONFIGURATION, Profile List with one current entry.
        p[3]=12;be16(p+6,dev.profile);
        p[10]=1;p[11]=4;be16(p+12,dev.profile);p[14]=1;
        *got=16;return true;
    case 0x1a: return false;
    case 0x5a:
        ++dev.modes;
        if (dev.cl9p.scenario==Cl9pJitterDevice::S::InitialSpeedNotice && dev.cl9p.polls) {
            if (m_balanceReads) m_balanceReads->mediumChanged=true;
            return false;
        }
        if (dev.cl9p.scenario==Cl9pJitterDevice::S::SeekNoReadback && dev.seeks) return false;
        if(is(Case::NoReadback) && dev.sets==1)return false;
        if(is(Case::CdrWriteChanged) && dev.cl9p.starts)dev.write=0;
        p[1]=38;p[8]=0x2a;p[9]=30;p[11]=1;
        be16(p+20,512);be16(p+22,dev.read);be16(p+36,is(Case::NoRate)?0:dev.write);
        *got=40;return true;
    case 0xbb:
        ++dev.sets;
        if(is(Case::RecoverRestore) && dev.sets==2)return false;
        if(is(Case::IgnoreThenRefuse))return dev.sets==1;
        dev.wrongWrite|=((int(c[4])<<8)|c[5])!=5280;
        if(is(Case::BadRestore) && dev.sets>1)return false;
        if(is(Case::CancelRestore) && dev.sets>1)g_interrupt.SetInterrupted(true);
        if(is(Case::Refused))return false;
        if(is(Case::CancelSet) && dev.sets==1)g_interrupt.SetInterrupted(true);
        if(is(Case::Ignore))return true;
        if(is(Case::Clamp) && dev.sets==1){dev.read=1760;return true;}
        dev.read=WORD((int(c[2])<<8)|c[3]);return true;
    default: throw std::runtime_error("unexpected metadata or speed command");
    }
}

bool ScsiDrive::SendSCSIWithDetails(void* arg,BYTE size,void* data,DWORD len,ScsiCommandSense& sense,
                                    bool in,DWORD,DWORD* got){
    auto* command=static_cast<BYTE*>(arg);
    const bool ihas=!dev.jitterMenu && dev.ihas.scenario!=IhasServoDevice::S::None;
    if (dev.jitterMenu && command[0]==0x2b && dev.cl9p.scenario!=Cl9pJitterDevice::S::None) {
        using S=Cl9pJitterDevice::S;
        const auto scenario=dev.cl9p.scenario;
        const bool late=scenario==S::ExtraAt1806;
        const bool gap=scenario>=S::TwoGaps && scenario<=S::TooManyGaps;
        const DWORD at=(DWORD(command[2])<<24)|(DWORD(command[3])<<16)|(DWORD(command[4])<<8)|command[5];
        ++dev.seeks;
        if (scenario<S::ExtraTwice || scenario>S::TooManyGaps ||
            dev.cl9p.running || !dev.cl9p.Restored() || dev.profile!=9 ||
            (!gap && (dev.seeks!=1 || dev.cl9p.starts!=(late ? 1806 : 5) ||
                      dev.cl9p.details!=dev.cl9p.starts-2)) ||
            dev.cl9p.summaries!=dev.cl9p.starts ||
            size!=10 || len || data || in || got || at!=(late ? 126300u : 0u))
            throw std::runtime_error("unexpected CL9P retry seek");
        sense={};
        if (scenario==S::SeekSwap) dev.changed=true;
        if (scenario==S::SeekNotice) {
            // A failed seek consumes unit attention without a counter change.
            sense={0x70,6,0x28,0,true,{}};
            if (m_balanceReads) m_balanceReads->mediumChanged=true;
            return false;
        }
        if (scenario==S::SeekRate) dev.read=3520;
        if (scenario==S::SeekCancel) g_interrupt.SetInterrupted(true);
        return scenario!=S::SeekError;
    }
    // The servo configuration read starts the optical stage even on a
    // peak-free disc. Tests without a servo fixture can decline that stage.
    const bool config=size==10 && len==8192 && !memcmp(command,"\xf1\x06\0\x07\x40\0\0\0\x20\0",10);
    if (dev.jitterMenu && (config || dev.ihas.config || dev.cl9p.audioReads) && dev.cl9p.scenario!=Cl9pJitterDevice::S::None) {
        if (config && !dev.cl9p.audioReads && dev.ihas.scenario==IhasServoDevice::S::None) {
            sense={};
            if (got) *got=0;
            return false;
        }
        if (command[0]==0xbe && command[9]) {
            if (dev.ihas.enabled) throw std::runtime_error("audio read in PLDS mode");
        } else {
            if (dev.cl9p.running || !dev.cl9p.Restored() || !dev.cl9p.details ||
                (command[0]==0xdf && (command[4]!=0xa0 || command[5]!=0x22)))
                throw std::runtime_error("unsafe menu 31 optical command");
            const auto at=dev.ihas.head;
            auto bytes=static_cast<BYTE*>(data);
            const bool ok=dev.ihas.Send(command,size,bytes,len,sense,in,got);
            // An otherwise valid Q record belongs to the next sector. Only
            // the replacement 75-sector packet should contribute a visit.
            if (ok && dev.ihas.scenario==IhasServoDevice::S::RepeatQRetry &&
                command[0]==0xbe && command[10]==2 && command[8]==75 && !dev.shiftedOpticalQ) {
                std::copy_n(bytes+16,16,bytes);
                dev.shiftedOpticalQ=true;
            }
            if (ok && dev.ihas.rescan && dev.ihas.scenario==IhasServoDevice::S::SilentRun) {
                // One stale raw Q address in menu 31's first positioning packet.
                if (command[0]==0xbe && command[10]==1 && dev.ihas.rawReads==1 && len>=192)
                    std::copy_n(bytes+96,96,bytes);
                if (command[0]==0xdf && command[6]==0x88 && at>=825 && at<1050) bytes[1]=210;
                if (command[0]==0xbe && command[10]==2 && command[8]==75 &&
                    dev.ihas.head>=900 && dev.ihas.head<=1050) bytes[10]^=1;
            }
            return ok;
        }
    }
    const bool timing=command[0]==0xff || !memcmp(command,"\xf1\x06\0\x06\xe6\x6c",6);
    if (dev.jitterMenu && command[0]==0xff && command[2]==1 &&
        (command[5]!=command[9] || command[6]!=command[10]))
        throw std::runtime_error("menu 31 requested more than one CD second");
    if(ihas && timing && (dev.ihas.enabled || dev.ihas.focus || dev.ihas.disables!=1 ||
                           !dev.ihas.audioCommands || dev.ihas.restored!=3))
        throw std::runtime_error("jitter before monitor restoration, PLDS cleanup or audio checks");
    if((!ihas && dev.cl9p.scenario!=Cl9pJitterDevice::S::None) || (ihas && timing))
        return dev.cl9p.Send(static_cast<BYTE*>(arg),size,static_cast<BYTE*>(data),len,sense,
                             in,got,dev.read,dev.changed);
    if(dev.ihas.scenario!=IhasServoDevice::S::None){
        auto* cmd=static_cast<BYTE*>(arg);
        bool ok=dev.ihas.Send(cmd,size,static_cast<BYTE*>(data),len,sense,in,got);
        if(dev.ihas.scenario==IhasServoDevice::S::Reopen && cmd[0]==0xdf && ok)++m_openSession;
        return ok;
    }
    if(g_interrupt.IsInterrupted())++dev.postCancel;
    const BYTE* c=static_cast<BYTE*>(arg);
    sense={};sense.key=0;
    if(c[0]==0x2b)return !(++dev.seeks==3 && is(Case::Seek));
    if(c[0]!=0xdf || (c[1]!=0x1b && c[1]!=8) || size!=12 || !in || !got)
        throw std::runtime_error("unexpected vendor command");
    auto reject=[&](BYTE key,BYTE asc){
        *got=0;sense={0x70,key,asc,0,true,{true,4,2}};
        return false;
    };
    auto* p=static_cast<BYTE*>(data);
    memset(p,0,len);*got=len;
    const bool servo=c[1]==8;
    const bool init=servo ? c[2]==1 : c[2]==0xa1;
    const DWORD at=(servo && init ? 0 : DWORD(c[4])<<24)|(DWORD(c[5])<<16)|(DWORD(c[6])<<8)|c[7];
    if(servo){
        if(!at || len!=16 || c[8] || c[9] || c[10] || c[11] ||
            (init ? (c[3]!=0 || c[4]!=2) : (c[2]!=2 || c[3]!=1)))
            throw std::runtime_error("invalid FE/TE variant, CD mode, address or length");
        if(init)dev.initializations.push_back(at);
    }
    const bool legacy=is(Case::Legacy)||is(Case::ShortLegacy)||is(Case::BadLength12)||
        is(Case::CancelRestart)||is(Case::RejectRestart)||is(Case::LegacyAbsolute);
    if(init){
        if(!servo && (len!=12 || at))throw std::runtime_error("bad initialization");
        ++dev.probes;
        if(is(Case::ChangeDuringProbe) || is(Case::CancelChanged)){
            if(m_balanceReads)m_balanceReads->mediumChanged=true;
            if(is(Case::CancelChanged))g_interrupt.SetInterrupted(true);
            return reject(6,0x28);
        }
        if(is(Case::CancelInit))g_interrupt.SetInterrupted(true);
        if(is(Case::ClearedDuringProbe)){dev.changed=true;return reject(2,4);}
        if(is(Case::ProbeReopen)){++m_openSession;return reject(2,4);}
        if(is(Case::NoSense))return false;
        if(is(Case::Transient))return reject(2,4);
        if(is(Case::Deferred)){reject(5,0x24);sense.response=0x71;return false;}
        if(is(Case::MalformedInit)){reject(5,0x24);sense.malformed=true;return false;}
        if(is(Case::BadInit)){*got=0;return true;}
        if(dev.probes==2 && is(Case::CancelRestart))g_interrupt.SetInterrupted(true);
        if(dev.probes==2 && is(Case::RejectRestart))return reject(5,0x24);
        if(servo){
            if(is(Case::Reject))return reject(5,0x24);
            if(is(Case::Qualified)){reject(5,0x20);sense.ascq=2;return false;}
            if(is(Case::ServoOpcode))return reject(5,0x20);
            if(is(Case::DeferredOpcode)){reject(5,0x20);sense.response=0x71;return false;}
            if(is(Case::NoField)){reject(5,0x24);sense.field={};return false;}
            if(is(Case::NoQualifier)){reject(5,0x20);sense.hasCodes=false;return false;}
            if(is(Case::BadRestartLength) && dev.probes==2)*got=15;
            if(is(Case::BadTrialInit))*got=17;
            return true;
        }
        if(legacy)return true;
        return reject(5,0x24);
    }
    if(!servo && (legacy ? (len!=12 || c[2]!=0xa2) : (len!=16 || c[2]!=0x80 || !at)))
        throw std::runtime_error("variant, length or address mismatch");
    dev.addresses.push_back(at);
    if(is(Case::Reject))return reject(5,0x24);
    if(!m_jitter.active && !m_feTe.active){
        ++dev.trials;
        if(is(Case::RejectTrial))return reject(5,0x24);
        if(is(Case::CancelTrial))g_interrupt.SetInterrupted(true);
        if(is(Case::EmptyTrial))return true;
        if(is(Case::InvalidTrial)){p[2]=60;return true;}
        if(is(Case::ShortTrial)){*got=6;return true;}
    } else {
        ++dev.polls;
        if(dev.polls>20)throw std::runtime_error("unbounded polling");
        if(is(Case::CancelLast)&&dev.polls==5)g_interrupt.SetInterrupted(true);
        if(is(Case::CancelMiddle)&&dev.polls==3)g_interrupt.SetInterrupted(true);
        if(is(Case::Swap)&&dev.polls==3)dev.changed=true;
        if(is(Case::ChangeSense)&&dev.polls==3){
            if(m_balanceReads)m_balanceReads->mediumChanged=true;
            return reject(6,0x28);
        }
        if((is(Case::FailedPoll)||is(Case::BlockPartial))&&dev.polls==3)return reject(3,0x11);
        if(is(Case::Empty)||(is(Case::LateEmpty)&&dev.polls>=4)||(is(Case::Retry)&&dev.polls==2))
            return true;
        if(is(Case::MediumAtEnd)&&dev.polls==5){
            if(m_balanceReads)m_balanceReads->mediumChanged=true;
            return reject(6,0x28);
        }
        if(dev.polls==4){
            if(is(Case::Short15))*got=15;
            if(is(Case::Overlong))*got=17;
            if(is(Case::DeferredData))sense={0x71,1,0x17,0,true,{}};
            if(is(Case::IncompleteSense))sense={0x70,1,0x17,0,false,{}};
            if(is(Case::MalformedSense) || is(Case::RecoveredData))
                sense={0x70,1,0x17,0,true,{},is(Case::MalformedSense)};
            if(is(Case::FailedWithData)){
                reject(3,0x11);*got=len;p[2]=3;be16(p+4,901);return false;
            }
            if(is(Case::BadLength80))*got=12;
            if(is(Case::BadLength12))*got=13;
            if(is(Case::Short0))*got=0;
            if(is(Case::Short6))*got=6;
            if(is(Case::Short11)||is(Case::ShortLegacy))*got=11;
        }
    }
    DWORD pos=is(Case::ZeroPosition) && (m_jitter.active || m_feTe.active) ? 0 : at;
    if(is(Case::Replay)||(is(Case::RetryTrial) && dev.polls==1))pos=dev.addresses.front();
    if(is(Case::Offset)||is(Case::LegacyAbsolute)||(is(Case::SwitchOrigin)&&dev.polls>1))pos+=150;
    if(is(Case::Rewind)&&dev.polls==4)pos=75;
    if(is(Case::Jump)&&dev.polls==1)pos=3000;
    if(is(Case::Duplicate)&&dev.polls==4)pos=150;
    p[1]=BYTE(pos/4500);p[2]=BYTE(pos/75%60);p[3]=BYTE(pos%75);
    if(is(Case::BadFrame)&&dev.polls==3)p[3]=75;
    if(is(Case::BadMSF)&&dev.polls==3){p[2]=73;p[3]=91;}
    if(is(Case::Replay)||is(Case::RetryTrial)||is(Case::PaddingOnly)){
        be16(p+4,401);be16(p+6,-4);
        if(is(Case::PaddingOnly))p[15]=BYTE(dev.polls);
        return true;
    }
    if(!is(Case::ZeroValues)){
        be16(p+4,dev.polls==1?900:10+dev.polls);
        be16(p+6,servo ? (dev.polls==1?800:20+dev.polls) : (dev.polls==1?-300:-dev.polls));
    }
    return true;
}

namespace {
int failures=0;
void check(bool ok,const std::string& label) {
    std::cout << (ok?"[PASS] ":"[FAIL] ") << label << '\n';
    if(!ok)++failures;
}
void track(DiscInfo& disc,int n,DWORD first,DWORD last,bool audio=true,int session=1){
    auto& t=disc.tracks.emplace_back();
    t.trackNumber=n;t.startLBA=t.pregapLBA=t.index01LBA=first;t.endLBA=last;
    t.session=session;t.isAudio=audio;
    disc.leadOutLBA=last+1;
    disc.sessionCount=session;
}
DiscInfo plain(DWORD length=375){
    DiscInfo d;track(d,1,0,length-1);d.mediaIdentity=MediaIdentity{1,1};return d;
}
fs::path root;
std::string contents(const fs::path& path){
    if(!fs::is_regular_file(path))return {};
    std::ifstream input(path);
    return std::string(std::istreambuf_iterator<char>(input),{});
}
struct Report {
    int status=0;
    bool hasTOC=true, stopped=false;
    std::string text,normal,partial,snapshot,sweep,sweepPartial;
    bool has(const char* s)const{return text.find(s)!=std::string::npos;}
    bool preserved()const{return normal=="old";}
    bool complete()const{return status==0 && normal.starts_with("# completed=true") && partial.empty();}
};
// Inject a stop on either side of the actual atomic Windows operation.
BOOL WINAPI replaceWithCancel(LPCWSTR from,LPCWSTR to,DWORD flags){
    if(is(Case::CancelEnterCommit))GuiWorker::RequestCancel();
    const BOOL saved=MoveFileExW(from,to,flags);
    if(is(Case::CancelLeaveCommit) && saved)GuiWorker::RequestCancel();
    return saved;
}
template<int Operation>
Report runMeasurement(Case test, DiscInfo disc=plain(), IhasServoDevice::S scenario=IhasServoDevice::S::None,
                      Cl9pJitterDevice::S jitter=Cl9pJitterDevice::S::None,Cl9pBetaCadence beta=Cl9pBetaCadence::Off,
                      const std::string& peerLog={}) {
    constexpr bool servo=Operation==FeTeMenuOperation;
    // Simulated discs use only their supplied AccurateRip records. Even a
    // jitter scan with zero peaks now checks for references on every track.
    if constexpr (Operation==JitterMenuOperation) disc.accurateRipLookupAttempted=true;
    static int number=0;
    auto folder=root/std::to_wstring(++number);
    fs::create_directory(folder);
    auto normal=folder/(servo ? L"fete_scan.csv" : L"jitter_scan.csv");
    auto partial=folder/(servo ? L"fete_scan_partial.csv" : L"jitter_scan_partial.csv");
    if(test==Case::BlockLog)fs::create_directory(normal);
    else std::ofstream(normal)<<"old";
    if(test==Case::BlockPartial)fs::create_directory(partial);
    if(test==Case::NoIdentity)disc.mediaIdentity.reset();
    if(test==Case::Stale)disc.mediaIdentity=MediaIdentity{1,0};
    dev=Device(test);
    dev.jitterMenu=!servo;
    dev.ihas.scenario=scenario;
    dev.cl9p.scenario=jitter;
    if(jitter!=Cl9pJitterDevice::S::None && jitter!=Cl9pJitterDevice::S::OtherRate){
        dev.read=8468;
        dev.write=0;
        if(is(Case::Cdr) || is(Case::CdrLowerWrite) || is(Case::CdrWriteChanged)){
            dev.profile=0x0009;
            dev.write=is(Case::CdrLowerWrite)?7057:8468;
        }
        if(is(Case::RomWithWrite) || is(Case::UnknownWithWrite)){
            dev.profile=is(Case::RomWithWrite)?0x0008:0;
            dev.write=8468;
        }
        if(is(Case::CdrPreset) || is(Case::RomPreset) || is(Case::CdrZeroPreset)){
            dev.profile=is(Case::RomPreset)?0x0008:0x0009;
            dev.write=is(Case::CdrPreset)?8468:0;
            dev.cl9p.SetPreset();
        }
    }
    auto snapshot=folder/L"fete_snapshot.csv";
    auto sweep=folder/L"fete_sweep.csv";
    if(scenario!=IhasServoDevice::S::None)std::ofstream(snapshot)<<"prior";
    if(scenario==IhasServoDevice::S::BlockLog)fs::create_directory(sweep);
    else if(scenario!=IhasServoDevice::S::None)std::ofstream(sweep)<<"prior";
    if (!peerLog.empty()) std::ofstream(servo ? folder/L"jitter_scan.csv" : sweep)<<peerLog;
    g_interrupt.SetInterrupted(false);
    OpticalDrive o;
    ScopedMeasurementPrescan prescan(o.GetDriveRef(),Operation);
    o.Open(L'X');
    o.GetDriveRef().SetSpeed(4);
    o.GetDriveRef().SetSpeed(0);
    Report r;
    struct Capture : std::stringbuf {
        std::streamsize xsputn(const char* text,std::streamsize count) override {
            if (is(Case::CancelAtHundred) && std::string_view(text,count).find("100.0%")!=std::string_view::npos)
                g_interrupt.SetInterrupted(true);
            return std::stringbuf::xsputn(text,count);
        }
    } output;
    std::wostringstream wide;
    auto old=std::cout.rdbuf(&output);auto oldWide=std::wcout.rdbuf(wide.rdbuf());
    int status;
    if constexpr(servo)status=o.RunFeTeWorkflow(disc,r.hasTOC,folder.wstring(),replaceWithCancel);
    else status=o.RunJitterWorkflow(disc,r.hasTOC,folder.wstring(),replaceWithCancel,[=] {
        if (jitter==Cl9pJitterDevice::S::PromptRate) dev.read=3520;
        return beta;
    });
    r.stopped=g_interrupt.IsInterrupted();
    r.status=MenuOutcome::Finish(status,true,r.stopped,Operation);
    std::cout.rdbuf(old);std::wcout.rdbuf(oldWide);
    r.text=output.str();r.normal=contents(normal);r.partial=contents(partial);r.snapshot=contents(snapshot);
    r.sweep=contents(sweep);r.sweepPartial=contents(folder/L"fete_sweep_partial.csv");
    g_interrupt.SetInterrupted(false);
    return r;
}
}
