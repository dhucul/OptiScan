#define NOMINMAX
#include "../OpticalDrive.h"
#include "../QRecoverySpeed.h"
#include "../ScsiFieldPointer.h"
#include "IhasServoDevice.h"
#include "../PioneerVendor.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <cstring>
#include <array>
#include <iomanip>
#include "../MainMenu.h"

namespace fs=std::filesystem;
enum class Test {Ihas, IhasStale, IhasRestoreFailure, Control, Truncated, Mixed, Compact, ShortC2, ShortTOC, ShortEdge, BadQ, MissingPage,
    Interrupted, Removed, D8Only, BadRestore, IncompleteRW, Writer, ZeroInquiry, Dvd, Drift, FakeQ, NoC2,
    RefuseReads, LiteOnBad, D8C2, QCheckAndLiteOn, SaveDenied, ShortPerf, Cached, DefaultRW, Extended, ExtendedSub, ShortCombined, Ambiguous, Contradictory, Blank,
    Empty, Data, Swap, LateSwap, CancelSpeed, CancelMode, IgnoreSpeed, Recovery, KnownBad, Confirmed,
    Activity, BadDescriptor, BadLength, NoSeek, SkipSpeed, Pioneer, SessionLost, MissingFirmware, BadFeature,
    Dual, SingleQ, CancelLead, CancelCommit, AllRejected, OnlyRWUnknown, ShortInquiry, ShortD8, NoWriteSpeed,
    StableModel, Edge, NoCombined, BadWriteReadback, Bdr, LateWriter, LegacyRate, ChangedRate, IgnoredRate,
    CancelRate, UnknownIdentity, RetryIdentity, RetrySwap, SessionGap, NoSessionInfo, ShortSession,
    ServoZero, ServoShort, ServoUnsupported, ServoCancel, LaterCompact, LaterReversed, LaterExtended,
    LaterExtendedReversed, LaterStandalone, BadSummary, PadOnly, InvalidSession, MissingWriteDrift, LateSessionLoss};
struct Fake {
    IhasServoDevice ihas;
    Test t=Test::Control;
    int selects=0, restores=0, buffers=0, sets=0, combined=0, compact=0;
    int dataReads=0, ready=0, hits=0;
    int ids=0, modeReads=0, maxWrite=0, gapAccess=0, trials=0, jitterTrials=0;
    int mark=-1;
    BYTE markMask=1, compactSubError=0;
    bool nonPosition=false, differentReference=false;
    DWORD servoAt=MAXDWORD, hardwareAt=0, hardwareEnd=0;
    WORD writeRate=3520;
    std::vector<WORD> qRequests;
    std::vector<DWORD> qRates;
    int qReports=0, perfRequests=0;
    std::map<WORD,WORD> acceptedRates;
    uint32_t medium=1;
    bool qReject=false, qIgnore=false;
    int calls=0, afterCancel=0, reads=0, readsAfterChange=0, cacheHits=0;
    WORD speed=1760;
    bool lost=false;
    std::array<BYTE,52> page{};
    Fake(Test k):t(k) {
        if(t==Test::Ihas)ihas.scenario=IhasServoDevice::S::Live;
        if(t==Test::IhasStale)ihas.scenario=IhasServoDevice::S::Stale;
        if(t==Test::IhasRestoreFailure)ihas.scenario=IhasServoDevice::S::RestoreFailure;
        page[0]=5;page[1]=50;page[2]=0x42;page[3]=0x24;
        if(t==Test::DefaultRW)page[4]=3;}
} dev{Test::Control};
// No device handles. Provide only the commands that this inspection can issue.
bool ScsiDrive::Open(wchar_t) {
    m_handle=nullptr;
    ++m_openSession;
    LoadCachedCharacterization();
    return true;
}
std::optional<MediaIdentity> ScsiDrive::ReadMediaIdentity() const {
    ++dev.ids;
    if(dev.t==Test::UnknownIdentity ||
       ((dev.t==Test::RetryIdentity || dev.t==Test::RetrySwap) && dev.ids==1)) return std::nullopt;
    if(dev.t==Test::CancelCommit && dev.ready>1 && ++dev.hits==3)g_interrupt.SetInterrupted(true);
    if(dev.t==Test::Removed) return std::nullopt; // Sense alone must stop the scan.
    const bool swapped=((dev.t==Test::Swap || dev.t==Test::RetrySwap) && dev.combined>0) ||
        (dev.t==Test::LateSwap && dev.ready>1);
    return MediaIdentity{m_openSession,swapped?2u:dev.medium};
}
QuickC2::Reporting OpticalDrive::C2Profile(C2Mode) {
    if(dev.t==Test::KnownBad)return QuickC2::Reporting::Unreliable;
    if(dev.t==Test::Confirmed)return QuickC2::Reporting::Confirmed;
    return QuickC2::Reporting::Unknown;
}
PioneerPureReadOffGuard::PioneerPureReadOffGuard(ScsiDrive& d,bool active):m_pioneer(d){m_engaged=active;}
PioneerPureReadOffGuard::~PioneerPureReadOffGuard()=default;
bool PioneerPureReadOffGuard::Restore(){return dev.t!=Test::Pioneer;}
namespace Accessibility {bool IsEnabled(){return true;}}
void ScsiDrive::Close(){m_handle=INVALID_HANDLE_VALUE;}
bool ScsiDrive::TrySetSpeedAndVerify(int,int,WORD*,WORD*){throw std::runtime_error("unexpected speed method");}
bool ScsiDrive::DetectChipset(ChipsetInfo&){throw std::runtime_error("unexpected chipset query");}
bool ScsiDrive::TestUnitReady(){++dev.ready;return dev.t!=Test::Empty;}
bool ScsiDrive::WaitForDriveReady(int){return true;}
bool ScsiDrive::SupportsQCheck(DWORD at,DWORD last){dev.hardwareAt=at;dev.hardwareEnd=last;return dev.t==Test::QCheckAndLiteOn;}
bool ScsiDrive::SupportsPioneerScan(const std::vector<std::pair<DWORD,DWORD>>&){return false;}
bool ScsiDrive::SupportsLiteOnScan(DWORD,DWORD,BalanceProbeEvidence*,const std::function<bool()>&){
    return dev.t==Test::LiteOnBad || dev.t==Test::QCheckAndLiteOn || dev.t==Test::ServoZero ||
        dev.t==Test::ServoShort || dev.t==Test::ServoUnsupported || dev.t==Test::ServoCancel;
}
bool ScsiDrive::LiteOnScanDriveHead(DWORD,DWORD,const std::function<bool()>&){return true;}
std::string ScsiDrive::GetSenseDescription(BYTE,BYTE,BYTE){return "probe failure";}
bool PioneerVendor::IsPioneerDrive(){return dev.t==Test::Pioneer || dev.t==Test::Bdr;}
bool PioneerVendor::ReadCapabilities(PioneerCapabilities&){return false;}
void PioneerVendor::PrintCapabilitiesReport(){}
void write16(BYTE* b,WORD x){b[0]=BYTE(x>>8);b[1]=BYTE(x);}
void qframe(BYTE* sub,DWORD lba){
    BYTE q[12]{};
    DWORD a=lba+150;
    BuildPositionQ(q,0,1,1,0,0,0,BYTE(a/4500),BYTE((a/75)%60),BYTE(a%75));
    for(int i=0;i<96;++i) if(q[i/8] & (0x80>>(i%8))) sub[i]|=0x40;
}
bool ScsiDrive::SendSCSI(void* cdb,BYTE n,void* buf,DWORD len,bool in,DWORD timeout){
    return SendSCSIWithSense(cdb,n,buf,len,nullptr,nullptr,nullptr,in,timeout);
}
bool sessionCase(){
    return dev.t==Test::SessionGap || dev.t==Test::NoSessionInfo || dev.t==Test::ShortSession || dev.t==Test::InvalidSession;
}
void trackGap(const BYTE* c){
    if(!sessionCase())return;
    DWORD at=(DWORD(c[2])<<24)|(DWORD(c[3])<<16)|(DWORD(c[4])<<8)|c[5];
    if(at>=5000 && at<15000)++dev.gapAccess;
}
bool ScsiDrive::SendSCSIWithDetails(void* arg,BYTE size,void* data,DWORD len,ScsiCommandSense& s,bool in,DWORD timeout,DWORD* got){
    if(dev.ihas.scenario!=IhasServoDevice::S::None && *static_cast<BYTE*>(arg)!=0x2b)
        return dev.ihas.Send(static_cast<BYTE*>(arg),size,static_cast<BYTE*>(data),len,s,in,got);
    if(*static_cast<BYTE*>(arg)==0xdf){
        return SendSCSIWithSense(arg,size,data,len,&s.key,&s.asc,&s.ascq,in,timeout,got);
    }
    if(*static_cast<BYTE*>(arg)!=0x2B) throw std::runtime_error("expected SEEK");
    trackGap(static_cast<BYTE*>(arg));
    s={};s.key=0;return dev.t!=Test::NoSeek;
}
bool ScsiDrive::SendSCSIWithSense(void* arg,BYTE,void* buffer,DWORD len,BYTE* key,BYTE* asc,BYTE* ascq,bool in,DWORD,DWORD* xfer){
    if(key) *key=0; if(asc) *asc=0; if(ascq) *ascq=0;
    const BYTE* c=static_cast<BYTE*>(arg);
    auto respond=[&](DWORD count){if(count>len) throw std::runtime_error("length");if(xfer)*xfer=count;return true;};
    auto reject=[&](BYTE k=5,BYTE a=0x24){if(xfer)*xfer=0;if(key)*key=k;if(asc)*asc=a;return false;};
    BYTE* b=static_cast<BYTE*>(buffer);
    Test t=dev.t;
    if(in && b) memset(b,0,len);
    ++dev.calls;
    if(g_interrupt.IsInterrupted()) ++dev.afterCancel;
    if(dev.lost){++dev.readsAfterChange;return reject(2,0x3a);}
    switch(c[0]){
    case 0x12:
        if(c[1]) {b[1]=0x80;b[3]=1;b[4]=65;return respond(5);}
        if(t==Test::ZeroInquiry)return respond(0);
        b[0]=5;b[4]=t==Test::ShortInquiry?30:31;
        memset(b+8,32,28);
        if(t==Test::Drift || t==Test::StableModel || t==Test::Bdr){memcpy(b+8,"PIONEER",7);memcpy(b+16,"BDR-S13U",8);}
        else if(t==Test::D8C2){memcpy(b+8,"PLEXTOR",7);memcpy(b+16,"SIMULATION",10);}
        else{memcpy(b+8,"FAKE",4);memcpy(b+16,"REVIEW",6);}
        if(t!=Test::MissingFirmware)memcpy(b+32,"1.00",4);
        if(dev.ihas.scenario!=IhasServoDevice::S::None)dev.ihas.Inquiry(b);
        return respond(36);
    case 0x46:
        if(t==Test::BadFeature && !c[2] && c[3]==0x1e) {
            b[3]=12;b[9]=0x1e;b[11]=4;b[12]=3;return respond(13);
        }
        if(c[2]||c[3])return reject();
        b[3]=12;b[7]=t==Test::Dvd?0x10:t==Test::Blank?9:t==Test::Empty?0:8;b[11]=4;b[13]=b[7];
        return respond(16);
    case 0x5a:
        if(c[2]==5){
            if(t==Test::IncompleteRW && dev.selects==2 && dev.hits++==0)return reject();
            if(t==Test::OnlyRWUnknown && dev.selects>0 && dev.selects<7 && dev.hits++%2==0)return reject();
            if(t==Test::BadWriteReadback && dev.selects==7)return reject();
            b[1]=t==Test::BadLength?11:58;memcpy(b+8,dev.page.data(),52);
            return respond(t==Test::Truncated?13:60);
        }
        if(c[2]!=0x2a || t==Test::MissingPage)return reject();
        ++dev.qReports;
        if(t==Test::LateWriter && ++dev.modeReads==1)return reject(4,0x44);
        b[1]=38;b[8]=0x2a;b[9]=30;
        if(t==Test::Writer || t==Test::IncompleteRW || t==Test::Truncated || t==Test::ShortPerf || t==Test::DefaultRW || t==Test::CancelMode || t==Test::BadLength || t==Test::Blank ||
            t==Test::AllRejected || t==Test::OnlyRWUnknown || t==Test::NoWriteSpeed || t==Test::BadWriteReadback ||
            t==Test::LateWriter || t==Test::LegacyRate || t==Test::ChangedRate ||
            t==Test::IgnoredRate || t==Test::CancelRate || t==Test::MissingWriteDrift || t==Test::LateSessionLoss)b[11]=1;
        b[13]=7;write16(b+20,2048);write16(b+22,t==Test::SkipSpeed?0:dev.speed);
        if(t==Test::LegacyRate)write16(b+28,3520);
        else if(b[11] && t!=Test::NoWriteSpeed && t!=Test::LateWriter && t!=Test::MissingWriteDrift)write16(b+36,dev.writeRate);
        return respond(40);
    case 0xac:
        ++dev.perfRequests;
        if (!dev.qRates.empty() && c[10]==3) {
            const DWORD total=8+16*DWORD(dev.qRates.size());
            if (total>len || c[9]<dev.qRates.size()) throw std::runtime_error("short speed buffer");
            b[3]=BYTE(total-4);
            for (size_t i=0; i<dev.qRates.size(); ++i) {
                BYTE* field=b+16+16*i;
                write16(field,WORD(dev.qRates[i]>>16));
                write16(field+2,WORD(dev.qRates[i]));
                write16(field+6,176); // write speed must never become a read target
            }
            return respond(total);
        }
        if(t!=Test::ShortPerf)return reject();
        b[3]=20;b[22]=0x1b;return respond(23);
    case 0xdf:
        if(c[1]==0x1b && c[2]==0xa2) {
            ++dev.jitterTrials;
            const DWORD at=(DWORD(c[5])<<16)|(DWORD(c[6])<<8)|c[7];
            b[1]=BYTE(at/4500);b[2]=BYTE(at/75%60);b[3]=BYTE(at%75);
        }
        if(c[1]==8 && (t==Test::ServoZero || t==Test::ServoShort ||
                      t==Test::ServoUnsupported || t==Test::ServoCancel)){
            const DWORD at=(DWORD(c[5])<<16)|(DWORD(c[6])<<8)|c[7];
            if(c[2]==1){++dev.trials;dev.servoAt=at;}
            if(t==Test::ServoUnsupported)return reject(5,0x20);
            if(t==Test::ServoCancel){g_interrupt.SetInterrupted(true);return reject();}
            if(!at || at>=(t==Test::ServoShort ? 4u : 20000u))return reject();
        }
        if(t==Test::LiteOnBad && c[2]==0xa2){b[4]=1;return reject(4,0x44);}
        if(t==Test::LiteOnBad && c[2]==2)return respond(0);
        if(c[1]==8 && c[2]==2){
            const DWORD at=(DWORD(c[5])<<16)|(DWORD(c[6])<<8)|c[7];
            b[1]=BYTE(at/4500);b[2]=BYTE(at/75%60);b[3]=BYTE(at%75);
        }
        return respond(len);
    case 0x55:
        ++dev.selects;
        if((t==Test::ChangedRate || t==Test::IgnoredRate || t==Test::CancelRate) && dev.selects==2){
            dev.speed=9152;dev.writeRate=5280;
            if(t==Test::CancelRate)g_interrupt.SetInterrupted(true);
        }
        if(t==Test::MissingWriteDrift && dev.selects==2)dev.speed=9152;
        if(t==Test::LateSessionLoss && dev.selects==2){++m_openSession;dev.speed=9152;}
        if(t==Test::AllRejected)return reject();
        if(t==Test::CancelMode && dev.selects==1)g_interrupt.SetInterrupted(true);
        if(dev.selects==7){
            ++dev.restores;
            if(t==Test::Writer) return respond(len); // GOOD status, retained last setting
        }
        if(t==Test::IncompleteRW && dev.selects==1)return reject();
        if(t==Test::DefaultRW && dev.selects!=1 && dev.selects!=3 && dev.selects!=7)return reject();
        memcpy(dev.page.data(),b+8,52);return respond(len);
    case 0x3b:++dev.buffers;return reject();
    case 0xbb:
        if (!dev.qRates.empty()) {
            dev.qRequests.push_back(WORD(c[2]<<8 | c[3]));
            if (dev.qReject) return reject();
            if (dev.qIgnore) return respond(0);
            if (!dev.acceptedRates.empty() && !dev.acceptedRates.contains(dev.qRequests.back()))
                return reject();
        }
        if(c[4]==255 && c[5]==255)++dev.maxWrite;
        if(t==Test::IgnoredRate && dev.selects)return respond(0);
        dev.writeRate=WORD((WORD(c[4])<<8)|c[5]);
        if(t==Test::Blank || t==Test::Dvd)throw std::runtime_error("unexpected speed request");
        if(++dev.sets==14 && t==Test::BadRestore)return reject();
        if(dev.sets==14 && t==Test::IgnoreSpeed)return respond(0);
        if(t==Test::CancelSpeed && dev.sets==1)g_interrupt.SetInterrupted(true);
        dev.speed=WORD((c[2]<<8)|c[3]);
        if (!dev.acceptedRates.empty()) dev.speed=dev.acceptedRates.at(dev.speed);
        return respond(0);
    case 0x43:
        if(sessionCase() && c[2]==2 && t!=Test::NoSessionInfo){
            // Full TOC, two single-track sessions. Ends are exclusive.
            if(len<92)throw std::runtime_error("short full TOC allocation");
            b[1]=90;b[2]=1;b[3]=2;
            for(int i=0;i<2;++i){
                BYTE* p=b+4+i*44;
                for(int j=0;j<4;++j){
                    p[11*j]=BYTE(i+1);p[11*j+1]=BYTE(i?0x14:0x10);
                    p[11*j+3]=BYTE(j==3?i+1:0xa0+j);
                }
                p[8]=p[19]=BYTE(i+1);
                auto msf=[](BYTE* out,DWORD at){
                    at+=150;out[0]=BYTE(at/4500);out[1]=BYTE((at/75)%60);out[2]=BYTE(at%75);
                };
                // Conflicting last-session lead-out and track control must
                // invalidate the entire proposed Full TOC, including its tail.
                msf(p+30,i?(t==Test::InvalidSession?19900:20000):5000);msf(p+41,i?15000:0);
            }
            return respond(t==Test::ShortSession?91:92);
        }
        if(c[2]!=0 || t==Test::Blank)return reject();
        if(t==Test::ShortTOC)return respond(4);
        if(c[6]==0xaa){b[1]=10;b[6]=0xaa;write16(b+10,20000);return respond(12);}
        if(sessionCase()){
            b[1]=26;b[2]=1;b[3]=2;b[6]=1;b[13]=t==Test::InvalidSession?0:4;b[14]=2;
            write16(b+18,15000);b[22]=0xaa;write16(b+26,20000);return respond(28);
        }
        if(t==Test::Mixed) {
            b[1]=26;b[2]=1;b[3]=2;b[5]=4;b[6]=1;b[14]=2;
            write16(b+18,5000);b[22]=0xaa;write16(b+26,20000);return respond(28);
        }
        b[1]=18;b[2]=1;b[3]=1;b[5]=t==Test::Data?4:0;b[6]=1;
        b[14]=t==Test::BadDescriptor?2:0xaa;write16(b+18,t==Test::ServoShort?4:20000);return respond(20);
    case 0xd8:
        trackGap(c);
        if(t==Test::ShortD8 && len==RAW_SECTOR_SIZE){qframe(b+2352,0);return respond(2447);}
        if(t==Test::D8C2 && len==SECTOR_WITH_C2_SIZE){b[0]=1;return respond(len);}
        if(t!=Test::D8Only || len!=RAW_SECTOR_SIZE)return reject();
        b[0]=1;qframe(b+2352,0);return respond(len);
    case 0xbe:trackGap(c);break;
    default:return reject();
    }
    DWORD lba=(DWORD(c[2])<<24)|(DWORD(c[3])<<16)|(DWORD(c[4])<<8)|DWORD(c[5]);
    if(t==Test::Mixed && lba<5000)++dev.dataReads;
    if(t==Test::Recovery && !lba)return reject(3,0x11);
    if(t==Test::RefuseReads || t==Test::D8Only || (t==Test::Mixed && lba<5000))return reject();
    if(lba>=20000){
        if(t==Test::CancelLead){g_interrupt.SetInterrupted(true);return respond(len);}
        if(t==Test::Edge && (lba==MAXDWORD || lba==20000)){b[0]=1;return respond(len);}
        if(t==Test::ShortEdge)return respond(0);
        if(t!=Test::Drift)return reject();
    }
    if(c[10]==2){if(t==Test::FakeQ){b[0]=1;return respond(16);}
        BuildPositionQ(b,0,1,1,0,0,0,BYTE((lba+150)/4500),BYTE(((lba+150)/75)%60),BYTE((lba+150)%75));return respond(16);}
    if(c[9]&6){
        if(t==Test::NoC2 || t==Test::D8C2)return reject();
        if((t==Test::Compact && (c[9]&6)==4) ||
            ((t==Test::Extended || t==Test::ExtendedSub) && (c[9]&6)==2))return reject();
        const DWORD wanted=2352+((c[9]&6)==2?294:296)+(c[10]?96:0);
        if(t==Test::Compact && !c[10])++dev.compact;
        const bool extended=(c[9]&6)==4;
        if(!extended && c[10] && dev.compactSubError)
            return dev.compactSubError==0x11 ? reject(3,0x11) : reject(5,dev.compactSubError);
        const bool subFirst=t==Test::LaterReversed || t==Test::LaterExtendedReversed ||
            t==Test::ExtendedSub || t==Test::Compact || (t==Test::Dual && extended);
        BYTE* field=b+2352+(c[10] && subFirst?96:0);
        if(dev.mark>=0){
            if(extended){field[0]=dev.markMask;field[1]=0x40;}
            field[(extended?2:0)+dev.mark]=dev.markMask;
        }
        if(c[10] && !extended && (t==Test::LaterCompact || t==Test::LaterReversed ||
           t==Test::Contradictory || t==Test::SingleQ)) field[10]=1;
        if(extended && ((c[10] && (t==Test::LaterExtended || t==Test::LaterExtendedReversed)) ||
            (!c[10] && t==Test::LaterStandalone))) field[0]=field[295]=1;
        if(extended && c[10] && t==Test::PadOnly)field[1]=0x40;
        if(extended && c[10] && t==Test::BadSummary)field[0]=2;
        if(t==Test::Activity && !extended)b[2352]=1;
        if(c[10])++dev.combined;
        if(c[10] && (t==Test::NoCombined || (t==Test::SingleQ && lba)))return reject();
        if(t==Test::ShortC2 && !c[10])return respond(2352);
        if(c[10] && t==Test::ShortCombined){qframe(b+2352,lba);return respond(2448);}
        if(c[10] && t==Test::Ambiguous)qframe(b+2352,lba);
        if(c[10] && (t==Test::ShortC2 || subFirst || t==Test::BadQ ||
            (t==Test::Contradictory && lba==1)))qframe(b+2352,t==Test::BadQ?11111:lba);
        else if(c[10])qframe(b+wanted-96,lba);
        if (dev.nonPosition && c[10]) {
            b[0]=1;
            BYTE* pw=subFirst ? b+2352 : b+wanted-96;
            memset(pw,0x80,96);
        }
        return respond(t==Test::ShortC2?2448:wanted);
    }
    ++dev.reads;
    if(t==Test::Cached && dev.reads>1 && !c[10]){++dev.cacheHits;b[0]=1;return respond(len);}
    if(t==Test::SessionLost && dev.reads==1)++m_openSession;
    if(t==Test::Interrupted && dev.reads==1)g_interrupt.SetInterrupted(true);
    if(t==Test::Removed && dev.reads==2){dev.lost=true;return reject(6,0x28);}
    b[0]=t==Test::Drift?BYTE(dev.reads):1;
    if(c[10])qframe(b+2352,lba);
    if(c[10] && dev.nonPosition) {
        if (dev.differentReference) b[0]=2;
        memset(b+2352,0x80,96);
    }
    return respond(len);
}

namespace {
int failed=0;
void check(bool condition,const char* label){
    std::cout<<(condition?"[PASS] ":"[FAIL] ")<<label<<'\n';
    if(!condition)++failed;
}

struct Report {
    int status=0;
    std::string text;
    bool saved=false;
    DriveCharacterization profile;
    bool has(const char* part)const{return text.find(part)!=std::string::npos;}
};
fs::path root;
Report run(Test test,bool reuse=false) {
    static int n=0;
    g_interrupt.SetInterrupted(false);
    if(!reuse) {
        const auto folder=root/std::to_wstring(++n);
        fs::create_directories(folder);
        if(!SetEnvironmentVariableW(L"LOCALAPPDATA",folder.c_str()))
            throw std::runtime_error("test profile directory unavailable");
    }
    dev=Fake(test);
    if(test==Test::SaveDenied)fs::create_directories(GetDriveCharacterizationProfilePath());
    OpticalDrive o;
    o.Open(L'X');
    Report out;
    std::ostringstream text;
    std::wostringstream wide;
    auto* previous=std::cout.rdbuf(text.rdbuf());
    auto* widePrevious=std::wcout.rdbuf(wide.rdbuf());
    const int status=o.RunDriveCapabilities();
    out.status=MenuOutcome::Finish(status,true,g_interrupt.IsInterrupted());
    std::cout.rdbuf(previous);
    std::wcout.rdbuf(widePrevious);
    g_interrupt.SetInterrupted(false);
    out.text=text.str();
    out.saved=LoadDriveCharacterizationProfile("FAKE","REVIEW","1.00",out.profile);
    return out;
}

void verifySector(Test format, RawSectorLayout expected){
    dev=Fake(format);
    ScsiDrive d;
    d.Open(L'X');
    BalanceProbeEvidence evidence;
    BYTE pcm[2352]{}, sub[96]{}, expectedQ[96]{};
    qframe(expectedQ,0);
    int pointers=0;
    check(d.CheckBalanceC2Support(0,&evidence) && d.GetRawSectorLayout()==expected &&
        d.ReadSectorWithC2(0,pcm,sub,pointers) && pointers==0 && !memcmp(sub,expectedQ,sizeof(sub)),
        "fresh drive uses the correct ordering and returns clean pointers and intact Q");
}
}

void testDiscCheckSpeeds() {
    ScsiDrive drive;
    drive.Open(L'X');
    dev = Fake(Test::Writer);
    dev.speed = 4234;
    {
        ScopedMeasurementPrescan hold(drive, 34);
        drive.SetSpeed(4);
        drive.SetSpeed(0);
        check(!dev.sets && dev.speed == 4234 && dev.writeRate == 3520,
            "disc check prescan skips legacy speed changes");
        DriveCapabilities caps;
        const bool identified = drive.ReadDriveMetadata(caps);
        const auto saved = drive.CaptureInspectionSpeeds(caps);
        check(identified && saved.CanRestore() && saved.read == 4234 && saved.write == 3520 &&
            drive.RequestInspectionSpeed(saved, CD_SPEED_1X) && dev.speed == CD_SPEED_1X &&
            dev.writeRate == 3520 && !dev.maxWrite, "disc check 1x command preserves exact writer speed");
        g_interrupt.SetInterrupted(true);
        check(drive.RequestInspectionSpeed(saved, saved.read) && drive.VerifyInspectionSpeeds(saved, caps) &&
            dev.speed == 4234 && dev.writeRate == 3520 && !dev.maxWrite,
            "disc check restores and confirms both original speeds on cancellation");
        g_interrupt.SetInterrupted(false);
    }
}

void testQPasses() {
    ScsiDrive drive;
    drive.Open(L'X');
    const auto running=[] { return false; };
    // Learn supported commands only through the production capability sweep.
    // The simulated descriptors deliberately include unselectable rates.
    constexpr WORD ten=1760, tenReported=1764, sixteen=2816, sixteenReported=2823;
    auto prepare=[&](Test device, std::map<WORD,WORD> rates) {
        drive.Open(L'X');
        dev=Fake(device);
        dev.speed=4234;
        dev.qRates={706,1411,1764,2823};
        dev.acceptedRates=std::move(rates);
        dev.acceptedRates[4234]=4234;
        DriveCapabilities caps;
        if(!drive.ReadDriveMetadata(caps)) throw std::runtime_error("speed test metadata");
        drive.ReadDrivePerformance(caps,true);
        if(caps.speedRestoreFailed || dev.speed!=4234) throw std::runtime_error("speed test setup");
        dev.qRequests.clear();
        dev.sets=dev.calls=dev.qReports=dev.perfRequests=0;
    };
    dev=Fake(Test::Writer);
    dev.speed=4234;
    dev.qRates={1764,2823};
    {
        CopyQRecovery::PassSpeeds speed(drive,16);
        check(dev.calls==0,"Q recovery does no probing until the first bad sector");
        const auto line=speed.Begin(0,running);
        check(!dev.perfRequests && dev.qRequests.empty() && line.find("no eligible")!=std::string::npos &&
            line.find("actual read speed 24.0x")!=std::string::npos,
            "Q recovery never treats recording performance descriptors as selectable read speeds");
    }
    prepare(Test::Writer,{{ten,tenReported},{sixteen,sixteenReported},{WORD{704},WORD{2117}}});
    {
        CopyQRecovery::PassSpeeds speed(drive,16);
        const auto first=speed.Begin(0,running);
        const int reports=dev.qReports;
        const auto duplicate=speed.Begin(0,running);
        const auto second=speed.Begin(1,running);
        const auto third=speed.Begin(2,running);
        const auto fourth=speed.Begin(3,running);
        check(first.find("actual read speed 16.0x (2823 kB/s)")!=std::string::npos &&
            duplicate.empty() && second.find("10.0x (1764 kB/s)")!=std::string::npos &&
            third==fourth && fourth.find("actual read speed 10.0x")!=std::string::npos &&
            dev.qReports==reports+3 && dev.qRequests==std::vector<WORD>{2816,1760} && !dev.perfRequests,
            "Q recovery replays only verified commands, excludes clamped rates and checks all four passes");
    }
    check(dev.speed==4234 && dev.writeRate==3520 && dev.qRequests.back()==4234,
        "Q recovery restores original read and retains selected write rate");
    prepare(Test::Control,{{ten,tenReported}});
    {
        CopyQRecovery::PassSpeeds speed(drive,10);
        const auto line=speed.Begin(0,running);
        check(dev.qRequests==std::vector<WORD>{1760} && line.find("actual read speed 10.0x")!=std::string::npos,
            "Q recovery accepts a verified read-only drive without a write speed");
    }
    check(dev.speed==4234,"Q recovery restores the read-only drive");
    prepare(Test::Writer,{{ten,tenReported}});
    dev.t=Test::NoWriteSpeed;
    {
        CopyQRecovery::PassSpeeds speed(drive,10);
        check(speed.Begin(0,running).find("initial settings unavailable")!=std::string::npos && !dev.sets,
            "Q recovery leaves unknown writer settings untouched");
    }
    prepare(Test::Writer,{{ten,tenReported}});
    dev.medium=2;
    {
        CopyQRecovery::PassSpeeds speed(drive,10);
        speed.Begin(0,running);
        check(dev.qRequests.empty(),"Q recovery rejects read settings verified on another disc");
    }
    dev.t=Test::UnknownIdentity;
    {
        CopyQRecovery::PassSpeeds speed(drive,10);
        speed.Begin(0,running);
        check(dev.qRequests.empty(),"Q recovery makes no speculative requests without media identity");
    }
    prepare(Test::Writer,{{sixteen,sixteenReported}});
    dev.speed=2823;
    {
        CopyQRecovery::PassSpeeds speed(drive,0);
        speed.Begin(0,running);
        const int reports=dev.qReports;
        for(unsigned p=1;p<4;++p) speed.Begin(p,running);
        check(dev.qRequests.empty() && dev.qReports==reports+3,
            "Single-speed Q recovery reads back all four passes without any SET");
    }
    prepare(Test::Writer,{{ten,tenReported}});
    dev.qReject=true;
    {
        CopyQRecovery::PassSpeeds speed(drive,0);
        const auto line=speed.Begin(0,running);
        speed.Begin(1,running);
        check(line.find("rejected")!=std::string::npos && line.find("actual read speed 24.0x")!=std::string::npos &&
            dev.qRequests==std::vector<WORD>{1760},"Q recovery reports rejection and drops the failed setting");
    }
    {
        CopyQRecovery::PassSpeeds speed(drive,0);
        speed.Begin(0,running);
        check(dev.qRequests.size()==1,"Q recovery forgets rejected rates for subsequent scans");
    }
    prepare(Test::Writer,{{ten,tenReported}});
    dev.qIgnore=true;
    {
        CopyQRecovery::PassSpeeds speed(drive,10);
        const auto line=speed.Begin(0,running);
        check(line.find("actual read speed 24.0x")!=std::string::npos &&
            line.find("differs")!=std::string::npos && line.find("above configured limit")!=std::string::npos,
            "Q recovery exposes ignored requests and actual speed above the cap");
    }
    prepare(Test::Writer,{{ten,tenReported}});
    std::ostringstream warning;
    auto old=std::cerr.rdbuf(warning.rdbuf());
    {
        CopyQRecovery::PassSpeeds speed(drive,10);
        speed.Begin(0,running);
        dev.qIgnore=true;
    }
    std::cerr.rdbuf(old);
    check(dev.qRequests==std::vector<WORD>{1760,4234,4234} && dev.speed==1764 &&
        drive.GetCurrentSpeed()==1764 && warning.str().find("Could not verify")!=std::string::npos,
        "Q recovery retries and warns when restoration returns GOOD but the original speed is not restored");
    prepare(Test::Writer,{{ten,tenReported}});
    warning.str("");
    old=std::cerr.rdbuf(warning.rdbuf());
    {
        CopyQRecovery::PassSpeeds speed(drive,10);
        speed.Begin(0,running);
        dev.medium=2;
    }
    std::cerr.rdbuf(old);
    check(dev.qRequests==std::vector<WORD>{ten} && warning.str().find("Skipping")!=std::string::npos,
        "Q recovery skips restoration on replacement media");
    dev=Fake(Test::SkipSpeed);
    {
        CopyQRecovery::PassSpeeds speed(drive,0);
        check(speed.Begin(0,running).find("actual read speed unavailable")!=std::string::npos && !dev.sets,
            "Q recovery never claims a requested speed when the device returns zero");
    }
    prepare(Test::Writer,{{ten,tenReported}});
    {
        CopyQRecovery::PassSpeeds speed(drive,0);
        speed.Begin(0,running);
        const int before=dev.calls;
        check(speed.Begin(1,[]{return true;}).empty() && before==dev.calls,
            "Cancelled Q recovery does no further probing");
    }
    check(dev.speed==4234,"Q recovery restores speed on cancellation");
    {
        CopyQRecovery::PassSpeeds speed(drive,0);
        speed.Begin(0,running);
        drive.Close();
        drive.Open(L'X');
        dev.speed=2823;
    }
    check(dev.speed==2823,"Q recovery does not restore a speed to a replacement drive session");
}

int main(){
    root=fs::temp_directory_path()/(L"OptiScan-capabilities-"+std::to_wstring(GetCurrentProcessId())+
        L"-"+std::to_wstring(GetTickCount64()));
    if(!fs::create_directory(root))return 2;
    constexpr auto normal=RawSectorLayout::DataC2Sub, reversed=RawSectorLayout::DataSubC2;
    testDiscCheckSpeeds();
    testQPasses();
    if(!SetEnvironmentVariableW(L"LOCALAPPDATA",root.c_str()))return 2;
    // Before any profiles are saved, exercise opposite orders with each
    // choice of first format. Standalone compact reads always succeed.
    for (int error : {0,0x20,0x24,0x11}) {
        dev=Fake(Test::Dual);
        ScsiDrive d;
        d.Open(L'X');
        DriveCharacterization profile{};
        profile.rawSectorLayout=reversed;
        if (error) profile.compactLayout=normal;
        d.ApplyCharacterization(profile);
        dev.compactSubError=BYTE(error);
        dev.mark=293;dev.markMask=0x20;
        BYTE pcm[2352]{},pw[96]{},expected[96]{},bits[C2_ERROR_SIZE]{};
        int n=0;
        qframe(expected,123);
        C2ReadTrace trace;
        check(d.CheckC2Support() && d.ActiveC2Mode()==C2Mode::ErrorBlock,"standalone C2 prefers compact");
        const bool ok=d.ReadCheckedC2(123,pcm,pw,n,bits,&trace);
        if (error==0x11) {
            check(!ok && trace.attempts==1 && trace.commands[0].key==3,
                "a combined media error cannot be negotiated away");
            continue;
        }
        check(ok && n==1 && bits[293]==0x20 && !memcmp(pw,expected,96) &&
            trace.lastSuccess>=0 && !trace.commands[trace.lastSuccess].ErrorBlock() &&
            (error ? trace.failures>0 && trace.ChangedFormat() : !trace.failures) &&
            d.ActiveC2Mode()==C2Mode::ErrorBlock,
            "verified extended order preserves P-W and the final bit when compact is unknown or rejected");
        check(d.ReadCheckedC2(123,pcm,nullptr,n,bits,&trace) && n==1 && bits[293]==0x20 &&
            trace.commands[0].ErrorBlock(),"combined fallback does not change standalone selection");
    }
    for (auto kind : {Test::Compact,Test::Control,Test::Ambiguous,Test::ShortCombined,Test::BadQ}) {
        dev=Fake(kind);
        ScsiDrive d;
        d.Open(L'X');
        BYTE pcm[2352]{},pw[96]{},expected[96]{};
        int n=0;
        qframe(expected,123);
        check(d.CheckC2Support(),"unprofiled compact support");
        const bool ok=d.ReadCheckedC2(123,pcm,pw,n);
        check((kind==Test::Compact || kind==Test::Control) ? ok && !n && !memcmp(pw,expected,96) : !ok,
            "a complete, unambiguous Q position resolves either order without a profile");
    }
    for (auto kind : {Test::Compact,Test::Control}) for (bool changed : {false,true}) {
        dev=Fake(kind);
        dev.nonPosition=true;dev.differentReference=changed;
        dev.mark=293;dev.markMask=0x20;
        ScsiDrive d;
        d.Open(L'X');
        BYTE pcm[2352]{},pw[96]{},bits[C2_ERROR_SIZE]{};
        int n=0;
        const bool ok=d.CheckC2Support() && d.ReadCheckedC2(123,pcm,pw,n,bits);
        check(changed ? !ok : ok && n==1 && bits[293]==0x20 &&
            std::all_of(pw,pw+96,[](BYTE v){return v==0x80;}),
            "non-position Q needs a unique P-W reference with identical PCM when no profile exists");
    }
    auto r=run(Test::Control);
    check(!r.status && r.saved && r.profile.compactLayout==normal,"full 294-byte layout verified on two or more positions");
    check(r.has("Drive C2 reporting     INCONCLUSIVE") && r.has("validated C2 +0") &&
        !r.has("reporting verified"),"zero pointers leave drive reporting inconclusive");
    check(!r.has("opt 6") && !r.has("opt 30") && !r.has("opt 32") && !r.has("opt 7/8") &&
        r.has("Hardware quality scan") && r.has("FE/TE servo scan"),"hardware guidance uses scan names");
    verifySector(Test::Control,normal);
    r=run(Test::Compact);
    check(!r.status && r.profile.compactLayout==reversed && r.has("294 bytes"),"compact-only reversed layout");
    verifySector(Test::Compact,reversed);
    r=run(Test::Extended,true);
    check(r.profile.rawSectorLayout==normal && r.profile.compactLayout==reversed,"both formats preserved independently");
    verifySector(Test::Extended,normal);
    verifySector(Test::Compact,reversed);
    r=run(Test::BadQ,true);
    check(r.profile.compactLayout==reversed && r.has("layout unconfirmed"),"wrong Q address cannot erase a trusted layout");
    r=run(Test::ExtendedSub);
    check(!r.status && r.profile.rawSectorLayout==reversed && r.has("296 bytes"),"extended-only reversed layout");
    verifySector(Test::ExtendedSub,reversed);

    for(auto test:{Test::ShortC2,Test::ShortCombined,Test::BadQ,Test::Ambiguous,Test::Contradictory}){
        r=run(test);
        check(r.profile.compactLayout==RawSectorLayout::Unknown && r.profile.rawSectorLayout==RawSectorLayout::Unknown,
            "truncated, stale, ambiguous or conflicting Q never creates a layout");
        verifySector(Test::Control,RawSectorLayout::Unknown);
    }
    r=run(Test::ShortC2);
    check(!dev.combined && r.has("C2 command             NOT CONFIRMED"),"short standalone transfer is rejected");
    r=run(Test::D8C2);
    check(r.has("Plextor D8") && !dev.combined,"D8 C2 uses a separate subchannel read");
    r=run(Test::D8Only);
    check(r.saved && r.profile.readCdda && !r.profile.readCdAudio && r.has("Raw subchannel         READ SUCCEEDED") &&
        r.has("Repeat reads stable    NOT TESTED") && r.has("Normal audio extraction requires READ CD") &&
        !r.has("Preferred read method"),"D8-only observation distinguishes skipped BE tests from failure");
    r=run(Test::Cached);
    check(dev.cacheHits==2 && r.profile.matchingSeekReread && r.has("do not establish"),"seek match makes no cache eviction claim");
    r=run(Test::NoSeek);
    check(!r.profile.seekAttempted && r.has("Reread after seek      NOT TESTED"),"failed seek does not imply a tested reread");
    r=run(Test::FakeQ);
    check(r.has("Formatted Q            NOT CONFIRMED"),"invalid position cannot earn formatted Q credit");
    r=run(Test::Mixed);
    check(!dev.dataReads && dev.hardwareAt==5000 && dev.combined && r.saved,"mixed-mode probes use first audio rather than data");
    r=run(Test::Recovery);
    check(r.profile.readCdAudio && dev.combined,"damaged first sector retried at another audio position");

    for(auto test:{Test::Empty,Test::Data,Test::Blank,Test::Dvd,Test::ShortTOC,Test::BadDescriptor}){
        r=run(test);
        check(!r.status && !r.saved && !dev.reads && !dev.sets && !r.has("Supported Read Speeds (CD)") &&
            r.has("Drive information only"),"non-audio or invalid TOC skips audio and speed sweep");
        if(test==Test::Blank)check(dev.selects==7 && dev.page[3]==0x24,"blank CD-R exposes write-mode testing with restoration");
    }
    r=run(Test::ShortEdge);
    check(r.profile.leadInReadableSectors<0 && r.profile.leadOutReadableSectors<0 && r.has("Overread +0"),
        "short boundary transfers give no credit");
    r=run(Test::ZeroInquiry);
    check(r.status==1 && !r.saved && !dev.reads,"short INQUIRY stops before profile reuse");
    r=run(Test::MissingFirmware);
    check(r.status==6 && !fs::exists(GetDriveCharacterizationProfilePath()),"missing firmware cannot create a shared profile");
    r=run(Test::BadFeature);
    check(!r.has("C2 advertised          YES"),"truncated GET CONFIGURATION descriptor ignored");
    r=run(Test::ShortPerf);
    check(!r.has("Reported Write Speeds") && !r.has("6912"),"short GET PERFORMANCE descriptor ignored");
    r=run(Test::MissingPage);
    check(r.has("CD-DA extraction       READ SUCCEEDED") && r.has("Loading Mechanism:     Unknown") &&
        !r.has("Caddy") && !dev.sets,"absent metadata cannot override working audio or invent a mechanism");
    r=run(Test::SkipSpeed);
    check(!dev.sets && r.has("Speed sweep skipped"),"no speed change without a reliable snapshot");
    for(auto test:{Test::IgnoreSpeed,Test::BadRestore}){
        r=run(test);
        check(r.status==1 && !r.saved && r.has("original drive speeds") && !r.has("Current Read Speed"),
            "rejected or ignored speed restore fails before cache publication");
    }
    for(auto test:{Test::Truncated,Test::BadLength}){
        r=run(test);
        check(!dev.selects && r.has("Skipped mode changes"),"unsafe write page never reaches MODE SELECT");
    }
    r=run(Test::Writer);
    check(r.status==1 && !r.saved && r.has("original write settings"),"ignored MODE SELECT restoration detected");
    r=run(Test::DefaultRW);
    check(dev.selects==7 && dev.page==Fake(Test::DefaultRW).page && r.has("Raw P-W mode accepted"),
        "verified transition back to initial P-W mode counts");
    r=run(Test::IncompleteRW);
    check(!dev.buffers && r.has("UNVERIFIED") && !r.has("rejected too") && !r.has("Audio burns fine"),
        "no conclusion about untested commands or actual burns");
    r=run(Test::CancelSpeed);
    check(r.status==2 && dev.speed==1760 && dev.sets==2 && !r.saved,"cancelled sweep restores speed");
    r=run(Test::CancelMode);
    check(r.status==2 && dev.page==Fake(Test::CancelMode).page && dev.selects==2 && !r.saved,"cancelled mode probe restores page");
    r=run(Test::Interrupted);
    check(r.status==2 && !dev.afterCancel && !r.saved,"cancel first audio read stops all further probes");
    for(auto test:{Test::Removed,Test::Swap,Test::LateSwap,Test::SessionLost,Test::Pioneer}){
        r=run(test);
        check(r.status==1 && !r.saved && !dev.readsAfterChange,"media or session loss and failed PureRead cleanup block publication");
    }
    r=run(Test::Drift);
    check(r.status==6 && r.has("Accuracy grade withheld") && !r.has("completely safe") &&
        !r.has("60x") && !r.has("A+"),"disagreeing audio suppresses strong grades and model guarantees");
    r=run(Test::KnownBad);
    check(r.has("UNRELIABLE") && !r.has("Grade A"),"independent C2 mismatch takes precedence");
    r=run(Test::Confirmed);
    check(r.has("CONFIRMED by independent validation") && r.has("validated C2 +20"),"validated accuracy earns credit");
    r=run(Test::Activity);
    check(r.has("ACTIVE (accuracy unconfirmed)"),"activity is distinct from confirmed reporting");
    r=run(Test::NoC2);
    check(r.has("No reliable software C2 fallback established") && !r.has("still works"),"rejected C2 is not promised as fallback");
    r=run(Test::Ihas);
    check(!r.status && !dev.trials && dev.ihas.disables==1 && r.has("NO POSITIONED SCAN") &&
          r.has("CL9P servo snapshot") && r.has("27000113") && !r.has("FE/TE servo scan       YES"),
          "menu 20 reports CL9P independently of ordinary quality support");
    r=run(Test::IhasStale);
    check(!r.status && r.has("without a new matching servo trace") && !r.has("likely tracking"),
          "a stale trace cannot confirm a menu 20 snapshot");
    r=run(Test::IhasRestoreFailure);
    check(r.status==1 && r.has("Could not restore PLDS mode") && !r.has("likely tracking"),
          "a PLDS restoration failure aborts inspection");
    r=run(Test::LiteOnBad);
    check(r.has("Jitter / beta          NOT CONFIRMED") && r.has("FE/TE servo scan       NOT CONFIRMED"),
        "failed command with residue and zero-byte response rejected");
    r=run(Test::QCheckAndLiteOn);
    check(r.has("Plextor Q-Check") && r.has("Jitter / beta          YES") && r.has("FE/TE servo scan       YES"),
        "Q-Check coexists with independent complete zero-valued LiteOn packets");
    r=run(Test::RefuseReads);
    check(r.status==6 && !r.saved && r.has("COMPLETED WITH WARNINGS"),"failed active reads return warning");
    r=run(Test::SaveDenied);
    check(r.status==6 && !r.saved && r.has("could not be cached"),"save failure returns warning");
    r=run(Test::Dual);
    check(r.profile.compactLayout==normal && r.profile.rawSectorLayout==reversed,
        "a single inspection learns both orderings when scans and rips negotiate different formats");
    verifySector(Test::ExtendedSub,reversed);
    verifySector(Test::Control,normal);
    const auto path=fs::path(GetDriveCharacterizationProfilePath());
    auto contents=[&]{std::ifstream in(path);return std::string(std::istreambuf_iterator<char>(in),{});};
    auto old=contents();
    for(auto test:{Test::CancelLead,Test::CancelCommit,Test::Interrupted,Test::Swap}){
        r=run(test,true);
        check(r.status==(test==Test::Swap?1:2) && contents()==old,
            "interrupted or invalidated inspection preserves previous profile byte-for-byte");
    }
    auto replacement=r.profile;
    replacement.rawSectorLayout=normal;
    int checkpoints=0;
    check(!SaveDriveCharacterizationProfile(replacement,[&]{return ++checkpoints<3;}) &&
        checkpoints==3 && contents()==old,"cancel immediately before atomic replacement leaves old file intact");
    // Synthetic v1 record with unverified DataSubC2 and a cache-defeat claim.
    std::ofstream(path,std::ios::trunc)<<"\"FAKE\" \"REVIEW\" \"1.00\" \"\" 1 2 1 0 1 1 1 1 0 0 \"legacy\"\n";
    DriveCharacterization legacy;
    check(!LoadDriveCharacterizationProfile("FAKE","REVIEW","1.00",legacy),
        "legacy profiles cannot supply an unverified layout or cache claim");
    verifySector(Test::Extended,RawSectorLayout::Unknown);
    r=run(Test::SingleQ);
    check(r.profile.compactLayout==RawSectorLayout::Unknown && r.profile.rawSectorLayout==RawSectorLayout::Unknown,
        "one plausible Q frame cannot determine either layout");
    r=run(Test::NoCombined);
    check(r.has("C2 command             YES") && r.has("layout unconfirmed"),
        "C2 without simultaneous subchannel remains available");
    r=run(Test::ShortD8);
    check(!r.profile.readCdda,"short D8 rejected even when valid Q is left in the buffer");
    r=run(Test::ShortInquiry);
    check(r.status==1 && !r.saved,"INQUIRY declared length must include firmware");
    r=run(Test::AllRejected);
    check(r.status==0 && r.has("tested P-W modes were rejected") && !r.has("rejected too"),
        "rejected write modes leave an unchanged verified original page");
    r=run(Test::BadWriteReadback);
    check(r.status==1 && !r.saved,"unverifiable page restoration fails safely");
    r=run(Test::OnlyRWUnknown);
    check(r.has("CD-Text mode support is inconclusive") && !dev.buffers,
        "unreadable mode transitions cannot rule out CD-Text");
    r=run(Test::NoWriteSpeed);
    check(!dev.sets && r.has("Speed sweep skipped"),"writer with unknown write speed is not reconfigured");
    r=run(Test::StableModel);
    check(r.has("Suggested measured speed 9152") && !r.has("60x"),
        "model recommendation respects actual measured read speeds");
    r=run(Test::Bdr);
    check(r.has("No reliable software C2 fallback established"),"Pioneer BDR fallback advice follows actual scan policy");
    r=run(Test::Edge);
    check(r.profile.leadInReadableSectors==1 && r.profile.leadOutReadableSectors==1 && r.has("Overread +10"),
        "exactly one readable boundary sector counts on each side");
    r=run(Test::LateWriter);
    check(r.saved && !dev.sets && !dev.maxWrite && r.has("selected write speed"),
        "writer discovered by the fresh speed page never receives a maximum write request");
    r=run(Test::LegacyRate);
    check(!dev.sets && !r.has("Current Write Speed:   20x") && r.has("selected write speed"),
        "legacy rate cannot override an unknown extended selected rate");
    r=run(Test::ChangedRate);
    check(!r.status && r.saved && dev.speed==1760 && dev.writeRate==3520 && dev.sets==15 &&
        r.has("Current Read Speed:    1760"),"both speeds rechecked and restored after mode selection");
    r=run(Test::IgnoredRate);
    check(r.status==1 && !r.saved && r.has("drive speeds"),"ignored final speed repair blocks publication");
    r=run(Test::CancelRate);
    check(r.status==2 && !r.saved && dev.speed==1760 && dev.writeRate==3520,
        "cancelled mode checks still restore both speeds");
    r=run(Test::DefaultRW);
    check(!r.status && dev.sets==14 && !dev.maxWrite,"unchanged writer needs no extra speed request");
    r=run(Test::MissingWriteDrift);
    check(r.status==1 && !r.saved && !dev.sets && r.has("drive speeds"),
        "unknown selected write speed forbids a speculative final repair");
    r=run(Test::LateSessionLoss);
    check(r.status==1 && !r.saved && dev.sets==14 && dev.speed==9152,
        "a replacement handle never receives the previous drive's speed request");
    r=run(Test::RetryIdentity);
    check(r.saved && dev.ids>2 && dev.sets==14,"identity is retried after readiness and a stable reader can sweep");
    const auto existing=fs::path(GetDriveCharacterizationProfilePath());
    auto savedBytes=[&]{std::ifstream in(existing);return std::string(std::istreambuf_iterator<char>(in),{});};
    const auto before=savedBytes();
    r=run(Test::RetrySwap,true);
    check(r.status==1 && dev.ids>2 && !dev.sets && savedBytes()==before,
        "first identity unavailable then silent disc swap preserves old profile");
    r=run(Test::UnknownIdentity);
    check(r.status==MenuOutcome::CompletedWithWarnings && !r.saved && r.has("media identity"),
        "no reliable generation leaves an uncached inspection with an explicit warning");

    for(auto test:{Test::SessionGap,Test::NoSessionInfo,Test::ShortSession}){
        r=run(test);
        check(!r.status && r.saved && !dev.gapAccess && dev.hardwareEnd<5000 &&
            (test!=Test::SessionGap || dev.hardwareEnd==4999),
            "audio requests, seeks and hardware probes stay below session lead-out even without usable Full TOC");
    }
    r=run(Test::InvalidSession);
    check(!r.status && r.saved && !dev.gapAccess && dev.hardwareAt==15000 && dev.hardwareEnd==19999,
        "invalid Full TOC cannot shorten the known final track or extend earlier probes into a session gap");
    for(auto test:{Test::ServoZero,Test::ServoShort}){
        r=run(test);
        check(!r.status && dev.trials && dev.servoAt>0 && dev.servoAt<=dev.hardwareEnd &&
            dev.jitterTrials==1 && r.has("FE/TE servo scan       YES"),"servo uses a nonzero in-track address independently of jitter");
    }
    r=run(Test::ServoUnsupported);
    check(dev.trials==1 && r.has("FE/TE servo scan       NOT CONFIRMED"),"unsupported servo opcode is not retried");
    r=run(Test::ServoCancel);
    check(r.status==2 && !r.saved && dev.trials==1,"cancelled servo probe cannot retry or publish");

    for(auto test:{Test::LaterCompact,Test::LaterReversed,Test::LaterExtended,
                   Test::LaterExtendedReversed,Test::LaterStandalone}){
        r=run(test);
        check(!r.status && r.has("C2 pointers observed   YES") && r.has("ACTIVE (accuracy unconfirmed)") &&
            r.has("validated C2 +0"),"later complete C2 packets in either order count only as observed activity");
    }
    for(auto test:{Test::PadOnly,Test::SingleQ,Test::Contradictory}){
        r=run(test);
        check(r.has("C2 pointers observed   NO"),"padding and unvalidated or conflicting layouts cannot create activity");
    }
    r=run(Test::BadSummary);
    check(r.status==MenuOutcome::CompletedWithWarnings && r.has("inconsistent counters") &&
        r.has("grade withheld"),"inconsistent extended summary in a later complete packet is flagged");

    for(auto test:{Test::ExtendedSub,Test::Extended,Test::Compact,Test::Control}){
        r=run(test);
        ScsiDrive reopened;
        reopened.Open(L'X');
        dev.mark=292;
        const bool general=test==Test::ExtendedSub || test==Test::Extended;
        check(r.saved && (general?reopened.CheckC2Support():reopened.CheckBalanceC2Support(0)) &&
            !reopened.SupportsC1BlockErrors(),"MMC bitmap tail cannot establish vendor C1 counters after reopen");
        for(int at:{0,292,293}){
            dev.mark=at;
            BYTE pcm[2352]{},sub[96]{},q[96]{};
            qframe(q,0);
            int n=0;
            bool ok=reopened.ReadSectorWithC2(0,pcm,sub,n) && n==1 && !memcmp(sub,q,96);
            for(bool traced:{false,true}){
                BYTE bits[C2_ERROR_SIZE]{};
                C2ReadTrace trace;
                C2ReadOptions opts;
                if(traced)opts.trace=&trace;
                int c1=-1,c2=-1;
                ok=ok && reopened.ReadSectorWithC2Ex(0,pcm,sub,n,bits,opts,nullptr,nullptr,nullptr,&c1,&c2) &&
                    n==1 && !c1 && !c2 && bits[at]==1 && (at==0 || !bits[0]) && !memcmp(sub,q,96);
            }
            check(ok,"ordinary and diagnostic reads preserve the same marked byte, count and Q");
        }
    }
    fs::remove_all(root);
    return failed ? 1 : 0;
}
