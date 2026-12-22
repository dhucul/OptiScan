#define NOMINMAX
#include "../ProtectionCheck.h"
#include "../InterruptHandler.h"
#include "../PioneerVendor.h"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

// Execute the production workflow, SCSI decoder and report writer. No physical device is opened.
namespace {
namespace fs=std::filesystem;
enum class Fault { None, NoRaw, Hardware, Short, Recovered, Two, Uniform, Single, Repeated, C2Retry,
    Dropouts, Metadata, ZeroQ, BadCRC, InvalidBCD, Frozen, Backwards, Manipulated,
    CancelRead, CancelLead, CancelRestore, Swap, SwapUnlock, TransientLead, NoLead,
    PioneerChange, PioneerFailed, PioneerUnavailable, ValidGaps, MixedQ, CRCOnly, WeakQ,
    Balanced, C2Conflict, ProbeRetry, RetryEvery, SwapRaw, CancelProbe, CancelQ, NotReady,
    ShortLead, SwapLead, Revisited, WrongAddress };
enum class Format { None, Compact, CompactZero, Extended, D8 };
enum class Prefix { Clean, EndsAtOne, Short, NoVotes, BadAnchor, Shifted, Data, BadClock,
    WrongIndex, ContraryLastFrame, BadStart, BadCountdown, LostSector, Swap, Cancel, CancelPrescan, SwapAtCheck };
fs::path prescanRoot;
struct Device {
    Fault fault=Fault::None;
    Format format=Format::None;
    bool primed=false, noIdentity=false, changed=false, warnings=false;
    bool silentPrefix=false, oneMcn=false, freezeClock=false;
    DWORD generation=1;
    int afterChange=0, lead=0, restored=0, locks=0, probes=0;
    std::vector<DWORD> audio, raw, c2, discovery;
    DWORD start=0;
    Prefix prefix=Prefix::Clean;
    bool prescan=false;
    int prefixChecks=0;
    std::vector<DWORD> pregap;
} dev;

DiscInfo Disc() {
    dev={};
    g_interrupt.SetInterrupted(false);
    DiscInfo disc;
    disc.mediaIdentity=MediaIdentity{1,dev.generation};
    disc.leadOutLBA=10000;
    TrackInfo t;
    t.trackNumber=1;t.endLBA=9999;
    disc.tracks={t};
    return disc;
}

void AddTrack(DiscInfo& d, DWORD at, bool audio=true, int session=1) {
    auto& previous=d.tracks.back();
    TrackInfo t;
    t.trackNumber=previous.trackNumber+1;
    t.startLBA=t.pregapLBA=t.index01LBA=at;
    t.endLBA=previous.endLBA;
    previous.endLBA=at-1;
    t.isAudio=audio;t.session=session;
    d.sessionCount=session;
    d.tracks.push_back(t);
}

void WriteQ(BYTE* sub,DWORD at,size_t i) {
    if (dev.fault==Fault::ZeroQ) return;
    DWORD time=at+150;
    if (dev.fault==Fault::WrongAddress) ++time;
    if (dev.fault==Fault::Frozen || dev.freezeClock) time=151;
    if (dev.fault==Fault::Backwards) time=10150-at;
    if ((dev.fault==Fault::Manipulated && i%2) ||
        (dev.fault==Fault::WeakQ && (i==32 || i==34))) time+=800;
    BYTE q[12]{};
    BuildPositionQ(q,0,1,1,0,0,0,BYTE(time/4500),BYTE(time/75%60),BYTE(time%75));
    if (dev.fault==Fault::InvalidBCD) {
        q[9]=0x1a;
        SubchannelFillCRC(q);
    }
    if ((dev.oneMcn && i==32) || ((dev.fault==Fault::Metadata || dev.fault==Fault::MixedQ) && i%4==2))
        EncodeMCN(q,"1234567890123",BYTE(time%75));
    else if (dev.fault==Fault::Metadata || dev.fault==Fault::BadCRC ||
        dev.fault==Fault::Dropouts || (i<30 && (dev.fault==Fault::Manipulated ||
            dev.fault==Fault::CRCOnly || dev.fault==Fault::WeakQ))) q[11]^=1;
    for (int bit=0;bit<96;++bit)
        if (q[bit/8] & (0x80>>(bit%8))) sub[bit]|=0x40;
}

// Supply the raw Q packets to ReadTOC and the subsequent diagnostic. Keep
// prescan reads distinct from the exact LBAs sampled by the protection check.
void PrefixQ(BYTE* sub,DWORD at,bool anchor) {
    const bool gap=at<dev.start;
    const bool ones=dev.prefix==Prefix::EndsAtOne;
    const DWORD relative=gap ? dev.start-at-(ones ? 0u : 1u) : at-dev.start;
    DWORD absolute=at+150;
    if (anchor && dev.prefix==Prefix::Shifted) ++absolute;
    const bool wrong=dev.prefix==Prefix::WrongIndex && anchor && at==dev.start;
    // Only the independent rereads contradict the raw anchor. The first
    // INDEX 00 run and the protection scanner's sample window are intact.
    const bool noGap=!anchor && (dev.prefix==Prefix::NoVotes ||
        (dev.prefix==Prefix::ContraryLastFrame && dev.prescan && at+1==dev.start));
    const bool data=dev.prefix==Prefix::Data && anchor;
    const DWORD clock=relative+((dev.prefix==Prefix::BadClock && anchor) ||
        (dev.prefix==Prefix::BadCountdown && !dev.prescan) ? 3u : 0u);
    BYTE q[12]{};
    BuildPositionQ(q,data ? 4 : 0,1,wrong ? 2 : gap && !noGap ? 0 : 1,
        BYTE(clock/4500),BYTE((clock/75)%60),BYTE(clock%75),
        BYTE(absolute/4500),BYTE((absolute/75)%60),BYTE(absolute%75));
    if ((anchor && dev.prefix==Prefix::BadAnchor && at==dev.start) ||
        (!dev.prescan && dev.prefix==Prefix::BadStart)) q[11]^=1;
    for (int bit=0;bit<96;++bit)
        if (q[bit/8] & (0x80>>(bit%8))) sub[bit]|=0x40;
}

[[noreturn]] void Unexpected() {throw std::runtime_error("Unexpected command in menu 19 test");}
}
std::wstring GetWorkingDirectory() {return prescanRoot.wstring();}
bool OpticalDrive::DetectHiddenTrack(DiscInfo&) {return false;}
namespace Accessibility {bool IsEnabled(){return true;}}
bool PioneerVendor::IsPioneerDrive() {
    return dev.fault==Fault::PioneerChange || dev.fault==Fault::PioneerFailed || dev.fault==Fault::PioneerUnavailable;
}
PioneerPureReadOffGuard::PioneerPureReadOffGuard(ScsiDrive& drive,bool active):m_pioneer(drive) {
    m_engaged=active && dev.fault!=Fault::PioneerUnavailable;
}
PioneerPureReadOffGuard::~PioneerPureReadOffGuard()=default;
bool PioneerPureReadOffGuard::Restore() {
    if (dev.fault==Fault::PioneerChange) ++dev.generation;
    return dev.fault!=Fault::PioneerFailed;
}
bool ScsiDrive::Open(wchar_t) {
    m_handle=reinterpret_cast<HANDLE>(1);++m_openSession;
    if (dev.primed) m_c2Mode=C2Mode::ErrorPointers;
    return true;
}
void ScsiDrive::Close() {m_handle=INVALID_HANDLE_VALUE;}
bool ScsiDrive::PreventMediumRemoval(bool lock) {
    dev.locks+=lock ? 1 : -1;
    if (!lock && dev.fault==Fault::SwapUnlock) ++dev.generation;
    return true;
}
bool ScsiDrive::TestUnitReady(){return dev.fault!=Fault::NotReady;}
std::optional<MediaIdentity> ScsiDrive::ReadMediaIdentity() const {
    if (dev.noIdentity) return std::nullopt;
    return MediaIdentity{1,dev.generation};
}
bool ScsiDrive::GetDriveInfo(std::string& vendor,std::string& model) {
    vendor=dev.format==Format::D8 ? "PLEXTOR" : "TEST"; model="SIMULATED";return true;
}
bool ScsiDrive::TrySetSpeedAndVerify(int speed,int,WORD*,WORD*) {
    if (!speed) {
        ++dev.restored;
        if (dev.fault==Fault::CancelRestore) g_interrupt.SetInterrupted(true);
    }
    m_currentSpeed=speed>0 ? WORD(speed*CD_SPEED_1X) : CD_SPEED_MAX;
    return true;
}
bool ScsiDrive::SendSCSI(void* command,BYTE,void* data,DWORD bytes,bool,DWORD) {
    const auto cdb=static_cast<const BYTE*>(command);
    if (!dev.prescan || cdb[0]!=0x43) Unexpected();
    if (cdb[2]!=0) return false;
    if (bytes<20) Unexpected();
    auto b=static_cast<BYTE*>(data);
    memset(b,0,bytes);
    b[1]=18;b[2]=b[3]=1;
    for (int i=0;i<2;++i) {
        BYTE* entry=b+4+8*i;
        entry[1]=0x10;entry[2]=i ? 0xaa : 1;
        const DWORD at=i ? 10000 : dev.start;
        entry[4]=BYTE(at>>24);entry[5]=BYTE(at>>16);entry[6]=BYTE(at>>8);entry[7]=BYTE(at);
    }
    return true;
}
bool ScsiDrive::SendSCSIWithDetails(void*,BYTE,void*,DWORD,ScsiCommandSense&,bool,DWORD,DWORD*){Unexpected();}
bool ScsiDrive::SendSCSIWithSense(void* c,BYTE,void* buf,DWORD n,BYTE* key,BYTE* asc,BYTE* ascq,
    bool,DWORD,DWORD* transferred) {
    auto cmd=static_cast<BYTE*>(c);auto b=static_cast<BYTE*>(buf);
    if (cmd[0]==0x43) {
        const bool ok=SendSCSI(c,10,buf,n,true,60);
        if (transferred) *transferred=ok ? n : 0;
        return ok;
    }
    if (!buf || !transferred) Unexpected();
    if (key) *key=0;
    if (asc) *asc=0;
    if (ascq) *ascq=0;
    *transferred=n;
    memset(b,0,n);
    if (cmd[0]==0x5a && n==512) {
        b[1]=22;b[8]=0x2a;b[9]=14;b[22]=2;b[23]=192;*transferred=24;return true;
    }
    const bool d8=cmd[0]==0xd8;
    if ((!d8 && cmd[0]!=SCSI_READ_CD) || n<AUDIO_SECTOR_SIZE) Unexpected();
    const DWORD at=cmd[5]|DWORD(cmd[4])<<8|DWORD(cmd[3])<<16|DWORD(cmd[2])<<24;
    if (dev.changed) ++dev.afterChange;
    auto fail=[&](BYTE k,BYTE a) {
        if (key) *key=k;
        if (asc) *asc=a;
        *transferred=0;
        if (m_balanceReads && BalanceProbeEvidence::MediaInvalidated(k,a)) m_balanceReads->mediumChanged=true;
        return false;
    };
    b[0]=dev.silentPrefix && at<5 ? 0 : 1;
    if (dev.prescan || (dev.start && at<dev.start && cmd[10]==1)) {
        if (!cmd[10] && dev.prescan) return true; // CD-DA form discovery
        if (cmd[10]!=1 || n!=DWORD(cmd[8])*RAW_SECTOR_SIZE) Unexpected();
        if (!dev.prescan) {
            ++dev.prefixChecks;
            if (at!=dev.start-150 || cmd[8]!=3) Unexpected();
            if (dev.prefix==Prefix::SwapAtCheck) {dev.changed=true;return fail(6,0x28);}
        }
        // Distinguish the dedicated ten-sector TOC anchor from normal voted blocks.
        const bool anchor=dev.prescan && at+5==dev.start && cmd[8]==10;
        if (dev.prefix==Prefix::CancelPrescan && anchor) g_interrupt.SetInterrupted(true);
        if (dev.prefix==Prefix::Short && anchor) *transferred=n-1;
        for (DWORD i=0;i<cmd[8];++i)
            PrefixQ(b+i*RAW_SECTOR_SIZE+AUDIO_SECTOR_SIZE,at+i,anchor);
        return true;
    }
    if (at==MAXDWORD) {
        if (d8 || cmd[9]!=0x10 || cmd[10] || n!=AUDIO_SECTOR_SIZE) Unexpected();
        ++dev.lead;
        if (dev.fault==Fault::CancelLead) g_interrupt.SetInterrupted(true);
        if (dev.fault==Fault::SwapLead) {dev.changed=true;return fail(6,0x28);}
        if (dev.fault==Fault::ShortLead) *transferred=n-1;
        if (dev.fault==Fault::NoLead || (dev.fault==Fault::TransientLead && dev.lead==1)) return fail(5,0x21);
        return true;
    }
    if (d8 || (cmd[9]&6)) {
        ++dev.probes;
        if (dev.fault==Fault::CancelProbe) g_interrupt.SetInterrupted(true);
        const bool extended=!d8 && (cmd[9]&6)==4;
        if (dev.format==Format::None || (dev.format==Format::Extended && !extended)) return fail(5,0x24);
        dev.c2.push_back(at);
        if ((dev.fault==Fault::C2Retry && at==3) || (dev.fault==Fault::ProbeRetry && at==4999) ||
            (dev.fault==Fault::RetryEvery && dev.c2.size()>1)) return fail(3,0x11);
        auto* payload=b+AUDIO_SECTOR_SIZE;
        if (dev.format==Format::Compact) memset(payload,0xff,294);
        else if (at==3) {
            if (extended) {payload[0]=dev.fault==Fault::C2Conflict ? 2 : 1;payload[1]=0xff;payload[4]=1;}
            if (d8) {payload[0]=1;payload[295]=7;}
        }
        return true;
    }
    if (cmd[10]) {
        dev.raw.push_back(at);
        if (dev.fault==Fault::SwapRaw) {dev.changed=true;return fail(6,0x28);}
        if (dev.fault==Fault::CancelQ) g_interrupt.SetInterrupted(true);
        if (dev.fault==Fault::NoRaw) return fail(5,0x24);
        if ((dev.fault==Fault::Dropouts || dev.fault==Fault::ValidGaps) && (dev.raw.size()-1)%3)
            return fail(4,0x44);
        WriteQ(b+AUDIO_SECTOR_SIZE,at,dev.raw.size()-1);
        return true;
    }
    if (!m_cddaFormDiscovered && !dev.probes) dev.discovery.push_back(at);
    else dev.audio.push_back(at);
    if (at<dev.start) {
        dev.pregap.push_back(at);
        if (dev.prefix==Prefix::LostSector && at==dev.start-100) return fail(3,0x11);
        if (dev.prefix==Prefix::Cancel) g_interrupt.SetInterrupted(true);
        if (dev.prefix==Prefix::Swap) {dev.changed=true;return fail(6,0x28);}
    }
    if (at==2 && dev.fault==Fault::CancelRead) g_interrupt.SetInterrupted(true);
    if (at==4 && dev.fault==Fault::Swap) {
        dev.changed=true;++dev.generation;
        return fail(6,0x28);
    }
    if (dev.fault==Fault::Hardware) return fail(4,0x44);
    if (dev.fault==Fault::Short) {*transferred=n-1;return true;}
    if (dev.fault==Fault::Recovered && at==4) {*key=1;*asc=0x17;}
    if (dev.fault==Fault::Balanced && (at%5000<5 || at%5000==1250 || at%5000==2500))
        return fail(3,0x11);
    if ((dev.fault==Fault::Revisited || dev.fault==Fault::WrongAddress) && at%5000<3)
        return fail(3,0x11);
    if (dev.fault==Fault::Uniform || (dev.fault==Fault::Two && at<2) || (dev.fault==Fault::Single && at<5) ||
        (dev.fault==Fault::Repeated && at%5000<5)) return fail(3,0x11);
    return true;
}


int main() {
    wchar_t temp[MAX_PATH]{}, unique[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH,temp) || !GetTempFileNameW(temp,L"opc",0,unique) ||
        !DeleteFileW(unique) || !CreateDirectoryW(unique,nullptr)) return 2;
    const fs::path dir(unique), file=dir/L"protection_check.txt";
    prescanRoot=dir;
    const std::string previous="previous completed report\r\n";
    int failed=0;
    auto check=[&](bool ok,const char* name) {
        std::cout<<(ok ? "[PASS] " : "[FAIL] ")<<name<<"\n";
        if (!ok) ++failed;
    };
    std::string report,screen;
    DiscInfo d;
    auto setup=[&](Fault fault=Fault::None) {
        d=Disc();
        dev.fault=fault;
        std::ofstream(file,std::ios::binary)<<previous;
    };
    auto run=[&]() {
        OpticalDrive drive;
        drive.Open(L'X');
        std::ostringstream out;
        std::wostringstream paths;
        auto prior=std::cout.rdbuf(out.rdbuf());
        auto wide=std::wcout.rdbuf(paths.rdbuf());
        const bool ok=RunProtectionCheck(drive,d,dir.wstring(),-1,&dev.warnings);
        std::cout.rdbuf(prior);
        std::wcout.rdbuf(wide);
        screen=out.str();
        std::ifstream saved(file,std::ios::binary);
        report.assign(std::istreambuf_iterator<char>(saved),{});
        if (dev.locks) throw std::runtime_error("Unbalanced tray lock");
        return ok;
    };
    auto has=[&](const char* s) {return report.find(s)!=std::string::npos;};
    auto shown=[&](const char* s) {return screen.find(s)!=std::string::npos;};
    auto prescan=[&](DWORD start,Prefix prefix,bool skip=false) {
        dev.start=start;dev.prefix=prefix;dev.prescan=true;
        OpticalDrive reader;
        reader.Open(L'X');
        std::ostringstream text;
        std::wostringstream paths;
        auto prior=std::cout.rdbuf(text.rdbuf());
        auto wide=std::wcout.rdbuf(paths.rdbuf());
        const bool ok=reader.ReadTOC(d,skip);
        std::cout.rdbuf(prior);
        std::wcout.rdbuf(wide);
        dev.prescan=false;
        return ok;
    };
    auto incomplete=[&]() {return has("Protection likely: INCOMPLETE");};
    auto withheld=[&]() {
        return report==previous && !shown("Protection likely:") && !shown("Result:");
    };

    setup();
    check(run() && has("Protection likely: NO") && has("13/13 readable") &&
        has("50 valid positions") && dev.lead==1 && dev.restored==1 && !dev.warnings,"clean audio control");
    check(dev.probes>0 && has("C2 pointers: unavailable"),"unavailable C2 is explicit and optional");
    for (bool leadFailure : {false,true}) {
        for (bool silent : {false,true}) {
            setup(leadFailure ? Fault::NoLead : Fault::None);
            d.leadOutLBA=299110;
            d.tracks.front().endLBA=d.leadOutLBA-1;
            for (DWORD i=1;i<19;++i) AddTrack(d,i*15000);
            dev.format=Format::CompactZero;dev.silentPrefix=silent;dev.oneMcn=true;
            check(run() && !dev.warnings && has("Protection likely: NO") &&
                shown("No signs of copy protection") && shown("247 of 247") && shown("19 audio tracks") &&
                shown("No checksum errors or timing jumps") && has("49 valid positions, 1 metadata") &&
                has("C2 pointers: 0 in 247/247") && !shown("C2 LBA") && !has("Read diagnostics") &&
                !shown("[SKIPPED]") && !shown("INCOMPLETE") && shown("optional lead-in")==leadFailure,
                leadFailure ? (silent ? "19 tracks, silent start and unavailable lead-in" :
                    "optional lead-in alone cannot block the result") :
                    (silent ? "matching silent C2 replies are routine" : "19-track summary reports clean evidence"));
        }
    }
    setup(Fault::NoRaw);
    d.tocRepaired=d.tocLBAsRecovered=true;
    check(run() && incomplete() && dev.audio.size()==13 && has("13/13 readable") && dev.warnings &&
        has("0/50 readable") && has("[UNAVAILABLE] Subchannel") && has("[SKIPPED] Track gap") &&
        has("Command rejected 05/24/00") && shown("Result: Incomplete") && shown("Timing could not be checked") &&
        !shown("05/24/00"),
        "rejected raw P-W cannot corroborate a repaired TOC");
    setup(Fault::Hardware);
    d.tocRepaired=d.tocLBAsRecovered=true;
    check(run() && incomplete() && has("Hardware error") && has("04/44/00") &&
        has("0 unresolved medium errors"),"hardware faults are drive evidence");
    setup(Fault::Short);
    check(run() && incomplete() && has("Short transfer") && has("0 unresolved medium errors"),
        "short audio transfers retain their cause");
    setup(Fault::Recovered);
    check(run() && has("Recovered") && has("01/17/00") && has("13/13 readable"),
        "successful audio with recovered sense retains a warning");
    setup(Fault::Two);
    check(run() && has("1 unresolved medium error,") && has("Raw reread recovered audio at LBA 0") &&
        !has("[STRONG] Audio") && !has("Protection likely: YES"),
        "two isolated faults exceed ten percent but do not establish a pattern");
    setup(Fault::Uniform);
    AddTrack(d,5000);
    check(run() && incomplete() && has("24 unresolved medium errors") && !has("[STRONG] Audio"),
        "uniform failure is not concentration at starts");
    setup(Fault::Balanced);
    AddTrack(d,5000);
    check(run() && has("at starts 8/10 and in interiors 4/6") && !has("[STRONG] Audio"),
        "readable ends do not conceal a similarly high interior failure rate");
    setup(Fault::Single);
    check(run() && has("4 unresolved medium errors") && !has("[STRONG] Audio"),
        "a single damaged start cannot establish repetition");
    setup(Fault::Repeated);
    AddTrack(d,5000);
    check(run() && has("[STRONG] Audio") && has("Protection likely: INCONCLUSIVE"),
        "two damaged starts and clean controls require corroboration");
    setup(Fault::Repeated);
    AddTrack(d,5000);
    d.tocRepaired=d.tocLBAsRecovered=true;
    check(run() && has("Protection likely: YES") && shown("Cactus Data Shield") && shown("Heuristic") &&
        shown("Copy protection is likely") && shown("cluster at track starts"),
        "independent TOC and repeated errors can support a tentative scheme");
    setup(Fault::Revisited);
    AddTrack(d,5000);
    d.tocRepaired=d.tocLBAsRecovered=true;
    check(run() && has("Protection likely: INCONCLUSIVE") && has("4 unresolved medium errors") &&
        has("Raw reread recovered audio at LBA 5000") && !has("[STRONG] Audio") &&
        shown("Result: Inconclusive") && !shown("Cactus"),
        "successful raw rereads remove two of six failed starts before scoring");
    setup(Fault::WrongAddress);
    AddTrack(d,5000);
    check(run() && has("[STRONG] Audio") && has("6 unresolved medium errors") && !has("Raw reread recovered"),
        "a displaced Q address cannot resolve an audio failure");

    for (bool warm : {false,true}) {
        setup();
        dev.primed=warm;dev.format=Format::Extended;
        check(run() && dev.probes>=14 && has("C2 pointers: 1 in 13/13") && !has("C2 pointers: 2"),
            warm ? "re-negotiate a stale mode" : "cold MMC probe excludes summary bytes");
    }
    setup();
    dev.format=Format::Compact;
    check(run() && has("C2 pointers: 30576 in 13/13") && !has("minor") && !has("[STRONG] Audio"),
        "heavy compact bitmap is quantified without inferring intent");
    setup();
    dev.format=Format::D8;
    check(run() && has("C2 pointers: 1 in 13/13") && has("D8 blocks: 7"),
        "vendor block summary stays separate from pointer bits");
    setup(Fault::C2Retry);
    dev.format=Format::Extended;
    check(run() && has("13/13 readable") && has("03/11/00") && has("12/13") &&
        has("0 unresolved medium errors"),"plain retry keeps failed C2 evidence and its coverage");
    setup(Fault::RetryEvery);
    dev.format=Format::Extended;
    check(run() && dev.warnings && has("13/13 readable") && has("Audio-only retry succeeded") &&
        has("0/13 samples") && has("03/11/00") && !shown("03/11/00") && has("Protection likely: NO"),
        "C2 failures at every site remain visible after plain recovery");
    setup(Fault::ProbeRetry);
    dev.format=Format::Extended;
    check(run() && has("C2 probe LBA 4999") && has("C2 pointers: 1 in 13/13") && dev.warnings,
        "retry C2 discovery on a different site and separate discovery errors");
    setup(Fault::C2Conflict);
    dev.format=Format::Extended;
    check(run() && dev.warnings && !incomplete() && has("[INCOMPLETE] C2 pointers") &&
        shown("Conflicting counters on 1") && has("C2 pointers: 1 in 13/13"),
        "inconsistent MMC summary cannot override bitmap or pass silently");

    setup(Fault::Dropouts);
    check(run() && incomplete() && has("17/50 readable") && has("0 timing jumps"),
        "missing raw reads with bad CRCs provide no timing evidence");
    setup(Fault::ValidGaps);
    check(run() && incomplete() && has("17 valid positions") && has("0 timing jumps"),
        "valid positions after missing reads use the full elapsed LBA distance");
    setup(Fault::MixedQ);
    check(run() && has("38 valid positions") && has("12 metadata") && has("0 timing jumps") &&
        has("Protection likely: NO"),"MCN records between valid positions do not disturb the clock");
    setup(Fault::Metadata);
    check(run() && incomplete() && has("38 CRC failures") && has("12 metadata") && has("0 timing jumps"),
        "MCN records and bad CRC positions do not enter timing");
    setup(Fault::ZeroQ);
    check(run() && incomplete() && has("50 empty") && has("0 valid positions"),
        "empty Q buffers do not pass integrity");
    setup(Fault::BadCRC);
    check(run() && incomplete() && has("50 CRC failures") && has("0 valid positions"),
        "no usable timestamps when every CRC fails");
    setup(Fault::InvalidBCD);
    check(run() && incomplete() && has("50 invalid positions") && has("0 timing jumps"),
        "invalid BCD rejected even with a valid CRC");
    setup(Fault::Frozen);
    check(run() && has("49 timing jumps") && has("[INCOMPLETE] Subchannel") && dev.warnings &&
        incomplete() && shown("position clock never advanced"),
        "frozen Q time is detected without scoring it alone");
    setup(Fault::Backwards);
    check(run() && has("49 timing jumps") && incomplete(),"backwards distances cannot wrap unsigned");
    setup(Fault::CRCOnly);
    d.tocRepaired=d.tocLBAsRecovered=true;
    dev.freezeClock=true;
    check(run() && incomplete() && has("30 CRC failures") && has("19 timing jumps") &&
        !has("[STRONG] Subchannel") && !shown("Heuristic match"),
        "one repeated timestamp cannot supply twenty independent observations");
    setup(Fault::CRCOnly);
    check(run() && has("[CAUTION] Subchannel") && has("30 CRC failures") && has("0 timing jumps"),
        "a high CRC rate alone carries no score");
    setup(Fault::WeakQ);
    check(run() && has("[WEAK] Subchannel") && has("4 timing jumps") && has("30 CRC failures"),
        "four corroborated jumps score weakly");
    setup(Fault::Manipulated);
    check(run() && has("[STRONG] Subchannel") && has("19 timing jumps") && has("30 CRC failures"),
        "CRC rate and independently valid jumps still corroborate");


    setup();
    d.tocRepaired=true;
    d.tracks.front().startLBA=d.tracks.front().endLBA=450000;
    check(run() && incomplete() && dev.raw.empty() && dev.audio.empty() && !dev.probes && !dev.lead,
        "unrecovered track outside lead-out cannot generate read evidence");
    setup();
    d.tracks.front().isAudio=false;
    d.tracks.front().startLBA=450;
    AddTrack(d,5000);
    check(run() && dev.audio.size()==13 && dev.raw.size()==50 &&
        *std::min_element(dev.audio.begin(),dev.audio.end())>=5000 && dev.raw.front()>=5000,
        "data track one and its pregap are excluded");
    setup();
    d.tracks.front().isAudio=false;
    check(run() && incomplete() && dev.audio.empty() && dev.raw.empty() && !dev.probes && !dev.lead,
        "data-only input needs no drive probes");
    setup();
    d.tracks.front().startLBA=450;
    check(run() && dev.audio.size()==13 && dev.audio.front()==450 && dev.raw.front()==450,
        "default index zero is not evidence of an audio pregap");
    setup();
    d.tracks.front().startLBA=450;
    d.tracks.front().qIndexes=QTrackIndexes{300,450};
    check(run() && dev.audio.size()==28 && *std::min_element(dev.audio.begin(),dev.audio.end())==300 &&
        has("Pregap") && has("13/13 readable"),"verified pregap is sampled separately");
    setup();
    d.leadOutLBA=3;d.tracks.front().endLBA=2;
    check(run() && dev.audio.size()==3 && dev.raw.size()==3 && dev.audio.back()==2 && dev.raw.back()==2,
        "short track probes are unique and bounded");
    setup();
    AddTrack(d,5000,true,2);
    d.tracks.front().endLBA=1999;
    d.selectedSession=2;
    check(run() && !has("[WEAK] Track gap") && dev.audio.size()==13 && dev.audio.front()==5000 &&
        dev.raw.front()==5000,"cross-session gaps excluded and session filter honored");
    setup();
    AddTrack(d,5000);
    d.tracks.front().endLBA=1999;
    check(run() && has("[WEAK] Track gap") && has("40 seconds") && has("0 timing jumps"),
        "same-session interval still counted and Q timing follows actual LBAs");
    setup();
    AddTrack(d,5000,false,2);
    check(run() && has("CD-Extra") && has("Protection likely: NO") && dev.raw.back()<5000,
        "ordinary two-session Enhanced CD is informational");
    setup();
    AddTrack(d,5000,false,3);
    check(run() && has("[WEAK] Sessions") && !has("CD-Extra"),
        "three sessions cannot be labeled standard Enhanced CD");
    setup();
    AddTrack(d,5000,false,1);
    d.sessionCount=2;
    check(run() && !has("CD-Extra"),"a session count alone cannot establish Enhanced CD");
    setup();
    d.tocSignCorrected=true;
    check(run() && has("Firmware") && !has("[STRONG] Illegal TOC"),
        "sign correction alone stays informational");
    setup();
    d.tocSignCorrected=true;d.leadOutLBA=405100;
    check(run() && has("Firmware") && has("[STRONG] Illegal TOC") && has("405100"),
        "sign correction preserves an independent long lead-out");
    setup();
    AddTrack(d,5000);
    d.tocSignCorrected=true;d.tracks.front().endLBA=5000;
    check(run() && has("overlaps") && incomplete() && dev.raw.empty(),
        "sign correction preserves an independent overlap");
    setup();
    AddTrack(d,5000);AddTrack(d,7000,true,2);AddTrack(d,8500,true,3);
    d.tracks.front().startLBA=4500;d.tracks.front().endLBA=500;
    check(run() && incomplete() && has("[STRONG] Illegal TOC") && has("[SKIPPED] Track gap") &&
        !has("[WEAK] Track gap") && dev.raw.empty(),
        "inverted track endpoints cannot corroborate their own TOC anomaly");
    setup(Fault::TransientLead);
    check(run() && dev.lead==2 && has("retry succeeded") && has("Protection likely: NO"),
        "intermittent lead-in access adds no protection evidence");
    setup(Fault::NoLead);
    check(run() && dev.lead==2 && has("[UNAVAILABLE] Lead-in") && has("unknown") &&
        has("Protection likely: NO") && !dev.warnings,
        "failed probes cannot establish drive support or disc intent");
    setup(Fault::NoLead);
    d.tocRepaired=d.tocLBAsRecovered=true;
    check(run() && has("Protection likely: INCONCLUSIVE") && shown("Original TOC required recovery") &&
        !has("Protection likely: INCOMPLETE"),"optional lead-in failure preserves a real TOC finding");
    setup(Fault::ShortLead);
    check(run() && dev.lead==2 && !incomplete() && has("[UNAVAILABLE] Lead-in"),
        "a short lead-in reply cannot establish a successful read");
    setup(Fault::SwapLead);
    dev.noIdentity=true;d.mediaIdentity.reset();
    check(!run() && withheld() && dev.lead==1 && d.tracks.empty(),
        "lead-in disc change suppresses the retry and invalidates the TOC");

    setup();
    ++dev.generation;
    check(!run() && withheld() && d.tracks.empty() && dev.audio.empty() && !dev.probes,
        "stale prescan is rejected before any probe");
    for (bool noIdentity : {false,true}) {
        setup(Fault::Swap);
        dev.noIdentity=noIdentity;
        if (noIdentity) d.mediaIdentity.reset();
        check(!run() && withheld() && d.tracks.empty() && !dev.afterChange && !dev.lead,
            noIdentity ? "unit attention stops reads without a counter" : "unit attention stops reads immediately");
    }
    setup(Fault::SwapUnlock);
    check(!run() && withheld() && d.tracks.empty(),"identity checked after tray release");
    setup(Fault::SwapRaw);
    dev.noIdentity=true;d.mediaIdentity.reset();
    check(!run() && withheld() && dev.raw.size()==1 && !dev.afterChange && d.tracks.empty(),
        "raw P-W change notification cannot be lost without a counter");
    setup(Fault::NotReady);
    dev.noIdentity=true;d.mediaIdentity.reset();
    check(!run() && withheld() && !dev.probes && d.tracks.empty(),"missing disc invalidates the TOC");
    setup(Fault::PioneerChange);
    check(!run() && withheld() && d.tracks.empty(),"identity checked after Pioneer settings restoration");
    setup(Fault::PioneerFailed);
    check(!run() && withheld() && !d.tracks.empty(),"Pioneer restoration failure prevents publication");
    setup(Fault::PioneerUnavailable);
    check(!run() && withheld() && !dev.probes,"unconfirmed PureRead blocks measurement");
    setup(Fault::CancelRead);
    check(!run() && withheld() && dev.audio.size()==3 && dev.raw.empty() && dev.restored==1,
        "early cancellation preserves prior bytes and restores speed");
    setup(Fault::CancelProbe);
    check(!run() && withheld() && dev.probes==1 && dev.raw.empty(),"cancellation ends C2 negotiation");
    setup(Fault::CancelQ);
    check(!run() && withheld() && dev.raw.size()==1 && !dev.lead,"cancellation stops subchannel reads");
    setup(Fault::CancelLead);
    check(!run() && withheld() && dev.lead==1,"late cancellation suppresses verdict");
    setup(Fault::CancelRestore);
    check(!run() && withheld(),"cancellation during cleanup prevents publication");
    setup();
    HANDLE lock=CreateFileW(file.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    if (lock==INVALID_HANDLE_VALUE) throw std::runtime_error("cannot hold report lock");
    check(!run() && report==previous && screen.find("save")!=std::string::npos,
        "locked report returns failure and preserves old bytes");
    CloseHandle(lock);
    check(std::distance(fs::directory_iterator(dir),fs::directory_iterator{})==1,
        "aborted transaction leaves no staging artifacts");
    for (DWORD start : {300u,450u,750u}) {
        setup();
        std::vector<DWORD> expected;
        for (DWORD offset=150;offset;offset-=10) expected.push_back(start-offset);
        check(prescan(start,start==450 ? Prefix::EndsAtOne : Prefix::Clean) &&
            d.tracks.size()==1 && d.tracks.front().pregapLBA==0 && d.tracks.front().startLBA==start &&
            d.tracks.front().index01LBA==start && !d.tracks.front().qIndexes && run() &&
            dev.prefixChecks==1 && dev.pregap==expected && !dev.raw.empty() && dev.raw.front()==start &&
            has("15/15 readable") && shown("15/15 readable in the two seconds before track 1") &&
            has("13/13 readable") && has("Protection likely: NO") && !dev.warnings,
            start==300 ? "prescan enables the exact minimum track 1 prefix" :
            start==450 ? "prescan accepts a countdown ending at one" :
                         "a long hidden-audio prefix retains the original TOC origin");
    }
    auto skipped=[&](Prefix prefix,DWORD start=450,int expectedChecks=0) {
        setup();
        return prescan(start,prefix) && run() && dev.prefixChecks==expectedChecks && dev.pregap.empty() &&
            has("[SKIPPED] Pregap") && has("13/13 readable") && has("Protection likely: NO");
    };
    check(skipped(Prefix::Clean,299),"a shorter track 1 prefix retains the existing eligibility cutoff");
    check(skipped(Prefix::NoVotes),"an anchor alone cannot authorize a pregap without a voted INDEX 00");
    check(skipped(Prefix::Short),"a short raw anchor reply cannot verify the pregap");
    check(skipped(Prefix::BadAnchor),"bad anchor CRC cannot verify the pregap");
    check(skipped(Prefix::Shifted),"displaced Q cannot verify the track 1 transition");
    check(skipped(Prefix::Data),"a data control bit vetoes a track 1 audio pregap");
    check(skipped(Prefix::BadClock),"a bad relative clock vetoes the track 1 anchor");
    check(skipped(Prefix::WrongIndex),"INDEX 02 cannot substitute for the program transition");
    check(skipped(Prefix::ContraryLastFrame) && !d.track1PregapAnchor &&
        d.pregapDiagnostics.find("TOC anchor 450 Q indexes 0 -> 1")!=std::string::npos &&
        d.pregapDiagnostics.find("First track Q verification: 0 matching passes")!=std::string::npos,
        "contradictory Track 1 rereads prevent the protection scan from sampling the prefix");
    check(skipped(Prefix::BadStart,450,1),"bad CRC at the start of the sample window blocks audio reads");
    check(skipped(Prefix::BadCountdown,450,1),"an inconsistent countdown blocks pregap samples");
    setup();
    check(prescan(450,Prefix::Clean) && d.track1PregapAnchor && prescan(450,Prefix::Clean,true) &&
        !d.track1PregapAnchor && run() && dev.pregap.empty() && !dev.prefixChecks,
        "a TOC-only refresh cannot reuse a previous track 1 anchor");
    setup();
    check(prescan(450,Prefix::Clean) && d.track1PregapAnchor && !prescan(450,Prefix::CancelPrescan) &&
        !d.track1PregapAnchor,"cancelled prescan cannot retain or publish a track 1 anchor");
    setup();
    check(prescan(450,Prefix::LostSector) && run() && dev.pregap.size()==15 && dev.warnings &&
        has("[INCOMPLETE] Pregap") && shown("Pregap read incomplete") && has("14/15 readable") && has("13/13 readable") &&
        has("0 unresolved medium errors") && has("Protection likely: NO"),
        "a failed pregap sample stays separate from program audio and protection scoring");
    setup();
    check(prescan(450,Prefix::Cancel) && !run() && withheld() && dev.pregap.size()==1 &&
        dev.raw.empty() && !dev.lead,"cancelling a pregap sample preserves the previous report");
    setup();
    check(prescan(450,Prefix::SwapAtCheck) && !run() && withheld() && d.tracks.empty() &&
        !dev.afterChange && dev.pregap.empty(),"media change during window verification stops before sampling");
    setup();
    check(prescan(450,Prefix::Swap) && !run() && withheld() && d.tracks.empty() &&
        !dev.afterChange && dev.pregap.size()==1,"media change during pregap sampling invalidates the TOC");
    const auto logs=dir/L"PregapLogs";
    if (fs::exists(logs)) {
        for (const auto& log : fs::directory_iterator(logs)) fs::remove(log.path());
        fs::remove(logs);
    }
    fs::remove(file);
    fs::remove(dir);
    return failed ? 1 : 0;
}
