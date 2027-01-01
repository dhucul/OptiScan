#define NOMINMAX
#include "../OpticalDrive.h"
#include "../PioneerVendor.h"
#include "../InterruptHandler.h"
#include "../ComprehensiveQuality.h"
#include "../ScanMeasurementReporting.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

// Run the real probe, SCSI decoder, sector sweep, validation, analysis and
// report writers. Only the drive boundary is simulated. No OS drive is opened.
namespace {
enum class Reply {
    Zero, Tail, Summary, Pad, FullByte, Recovered, BlocksOnly, Hardware, Medium, Short,
    Retry, Fallback, Change, Swap, UnlockSwap, Cancel, Split, Run, TailRate, Gap, Cluster,
    BadProbe, Confirm, Miss, Vendor, NoData,
    LastBit, Contradiction, RepeatBit, PartialMatch, NewPosition, RefusedCheck,
    ShortCheck, ChangedAudio, CheckSwap, CheckRecovery, MissingBitmap, ReplacedAudio
};
enum class Recovery { None, AudioProbe, C2Probe, CacheRead, Comparison, Sweep };
struct Device {
    Reply reply=Reply::Zero;
    Recovery recover=Recovery::None;
    DWORD recoveryLba=MAXDWORD, recoverySectors=0;
    bool hardwareGap=false, pointerAfterFailure=false;
    bool d8=false, extended=false, rejectSpeed=false, missingSpeed=false, drift=false;
    int actual=10, requests=0, readbacks=0, restores=0, validationReads=0;
    DWORD generation=1;
    std::vector<DWORD> probes, sweep;
    bool validating() const { return requests>1; }
} dev;

[[noreturn]] void UnexpectedDriveCall() {throw std::runtime_error("Unexpected drive operation in BLER test");}
DiscInfo Audio(DWORD length=1500) {
    DiscInfo disc;
    disc.leadOutLBA=length;
    disc.mediaIdentity=MediaIdentity{1,dev.generation};
    TrackInfo a,b;
    a.trackNumber=1; a.endLBA=750;
    b.trackNumber=2; b.pregapLBA=b.startLBA=b.index01LBA=751; b.endLBA=length-1;
    disc.tracks={a,b};
    return disc;
}
}

bool ScsiDrive::Open(wchar_t) {++m_openSession; m_handle=reinterpret_cast<HANDLE>(1);return true;}
void ScsiDrive::Close() {m_handle=INVALID_HANDLE_VALUE;}
bool ScsiDrive::PreventMediumRemoval(bool lock) {
    if (!lock && dev.reply==Reply::UnlockSwap) ++dev.generation;
    return true;
}
bool ScsiDrive::TestUnitReady() {return IsOpen();}
std::optional<MediaIdentity> ScsiDrive::ReadMediaIdentity() const {return MediaIdentity{1,dev.generation};}
bool ScsiDrive::GetDriveInfo(std::string& vendor,std::string& model) {
    vendor=dev.d8 ? "PLEXTOR" : "TEST";model="SIMULATED";return true;
}
bool ScsiDrive::ReadDriveMetadata(DriveCapabilities&) {return false;}
std::wstring GetDriveCharacterizationProfilePath() {UnexpectedDriveCall();}
bool ScsiDrive::IsPioneer() {return dev.reply==Reply::Vendor;}
bool ScsiDrive::SupportsPioneerScan(const DiscRot::AudioRanges&) {return IsPioneer();}
bool PioneerVendor::IsPioneerDrive() {return dev.reply==Reply::Vendor;}
PioneerPureReadOffGuard::PioneerPureReadOffGuard(ScsiDrive& d,bool):m_pioneer(d) {}
PioneerPureReadOffGuard::~PioneerPureReadOffGuard()=default;
bool OpticalDrive::RunQCheckScan(const DiscInfo&,QCheckResult& r,int) {
    if (dev.reply!=Reply::Vendor) UnexpectedDriveCall();
    r.scanMethod="Pioneer E1";r.totalPioneerE22=7;r.totalSectors=1500;
    return true;
}
namespace Accessibility {bool IsEnabled(){return true;}}
bool ScsiDrive::RequestSpeed(int speed,int) {
    ++dev.requests;
    if (dev.validating()) dev.actual=speed ? speed : 32;
    return !dev.rejectSpeed;
}
bool ScsiDrive::TrySetSpeedAndVerify(int speed,int,WORD*,WORD*) {
    if (speed!=0) UnexpectedDriveCall();
    ++dev.restores;
    return true;
}
bool ScsiDrive::SendSCSI(void*,BYTE,void*,DWORD,bool,DWORD) {UnexpectedDriveCall();}
bool ScsiDrive::SendSCSIWithDetails(void*,BYTE,void*,DWORD,ScsiCommandSense&,bool,DWORD,DWORD*) {UnexpectedDriveCall();}
bool ScsiDrive::SendSCSIWithSense(void* c,BYTE,void* buf,DWORD n,BYTE* key,BYTE* asc,BYTE* ascq,
                                  bool,DWORD,DWORD* transferred) {
    const auto* cmd=static_cast<BYTE*>(c);
    auto* b=static_cast<BYTE*>(buf);
    if (!buf || !transferred) UnexpectedDriveCall();
    if (key) *key=0;
    if (asc) *asc=0;
    if (ascq) *ascq=0;
    *transferred=n;
    std::memset(b,0,n);
    if (cmd[0]==0x5a && n==512) {
        // MODE SENSE page 2A. Most cases intentionally lack an independent
        // validation buffer. Selected cases exercise the real comparison.
        b[1]=22; b[8]=0x2a; b[9]=14;
        if (dev.reply==Reply::Confirm || dev.reply==Reply::Miss ||
            dev.reply==Reply::TailRate || dev.reply==Reply::Run) b[21]=1;
        ++dev.readbacks;
        const int speed=dev.drift && dev.readbacks>1 ? 24 : dev.actual;
        const int kb=dev.missingSpeed ? 0 : speed*CD_SPEED_1X;
        b[22]=static_cast<BYTE>(kb>>8); b[23]=static_cast<BYTE>(kb);
        *transferred=24;
        return true;
    }
    if ((cmd[0]!=SCSI_READ_CD && cmd[0]!=0xd8) || n<AUDIO_SECTOR_SIZE) UnexpectedDriveCall();
    const DWORD at=cmd[5]|DWORD(cmd[4])<<8|DWORD(cmd[3])<<16|DWORD(cmd[2])<<24;
    b[0]=1;
    const bool d8=cmd[0]==0xd8;
    auto recover=[&](Recovery phase) {
        if (phase==dev.recover && dev.recoveryLba==MAXDWORD) {
            dev.recoveryLba=at;
            dev.recoverySectors=n/AUDIO_SECTOR_SIZE;
            *key=1; *asc=0x17;
        }
    };
    if (!d8 && !(cmd[9]&6)) {
        recover(dev.validating() ? Recovery::CacheRead : Recovery::AudioProbe);
        return true;
    }
    const bool extended=!d8 && (cmd[9]&6)==4;
    auto fail=[&](BYTE sk,BYTE a) {
        *key=sk;*asc=a;*transferred=0;
        return false;
    };
    if (!dev.requests) {
        recover(Recovery::C2Probe);
        dev.probes.push_back(at);
        if (dev.reply==Reply::BadProbe && at==0) return fail(3,0x11);
        if (dev.extended && !extended) return fail(5,0x24);
        return true;
    }

    BYTE* field=b+AUDIO_SECTOR_SIZE;
    BYTE* bits=field+(extended?2:0);
    if (dev.validating()) {
        recover(Recovery::Comparison);
        if (++dev.validationReads==1) {
            b[0]=42;
            if (dev.reply!=Reply::Miss) {
                bits[0]=0x80;
                if (d8) field[295]=1;
            }
        }
        return true;
    }
    dev.sweep.push_back(at);
    if (dev.reply==Reply::ReplacedAudio && at==0) {
        if (cmd[9]==0xfc) { b[0]=0; bits[293]=0x20; }
        if (cmd[9]==0x12) bits[1]=2;
    }
    if (dev.reply==Reply::NoData) return fail(4,0x44);
    if (at==1499 && dev.reply==Reply::Cancel) g_interrupt.SetInterrupted(true);
    if (at==1499 && dev.reply==Reply::Swap) ++dev.generation;
    if (at==751) {
        recover(Recovery::Sweep);
        if (dev.hardwareGap) return fail(4,0x44);
        switch (dev.reply) {
        case Reply::Change: return fail(6,0x28);
        case Reply::Hardware: return fail(4,0x44);
        case Reply::Medium: return fail(3,0x11);
        case Reply::Short: *transferred=n-1;return true;
        case Reply::Retry: if (extended) return fail(3,0x11);break;
        case Reply::Recovered: *key=1;bits[0]=1;field[295]=7;break;
        case Reply::BlocksOnly: field[295]=9;break;
        case Reply::Split: bits[0]=1;break;
        case Reply::Summary: field[0]=1;field[4]=1;break;
        case Reply::Pad: field[1]=0x40;break;
        case Reply::FullByte: bits[0]=0xff;break;
        case Reply::LastBit:
            if (extended) field[0]=0x20;
            bits[293]=0x20;
            break;
        case Reply::Contradiction: case Reply::RepeatBit: case Reply::PartialMatch:
        case Reply::NewPosition: case Reply::RefusedCheck: case Reply::ShortCheck:
        case Reply::ChangedAudio: case Reply::CheckSwap: case Reply::CheckRecovery:
        case Reply::MissingBitmap:
            if (extended) {
                if (dev.reply==Reply::MissingBitmap) field[0]=0x80;
                else bits[293]=0x20;
                if (dev.reply==Reply::PartialMatch) bits[0]=1;
            } else {
                if (n!=AUDIO_SECTOR_SIZE+C2_POINTER_BYTES || cmd[10]!=0) UnexpectedDriveCall();
                if (dev.reply==Reply::RefusedCheck) return fail(5,0x24);
                if (dev.reply==Reply::CheckSwap) return fail(6,0x28);
                if (dev.reply==Reply::ShortCheck) {*transferred=n-1;bits[293]=0x20;}
                if (dev.reply==Reply::RepeatBit || dev.reply==Reply::CheckRecovery) bits[293]=0x20;
                if (dev.reply==Reply::CheckRecovery) {*key=1;*asc=0x17;}
                if (dev.reply==Reply::ChangedAudio) {b[0]=42;bits[1]=2;}
                if (dev.reply==Reply::PartialMatch || dev.reply==Reply::MissingBitmap) bits[0]=1;
                if (dev.reply==Reply::NewPosition) bits[293]=0x10;
            }
            break;
        default: break;
        }
    }
    if (dev.pointerAfterFailure && at==752) {bits[0]=1; field[295]=1;}
    if (dev.reply==Reply::Fallback && extended && at!=3) return fail(5,0x24);
    if ((dev.reply==Reply::Tail || dev.reply==Reply::Fallback) && at==3) field[0]=field[294]=1;
    if (dev.reply==Reply::Run && at>=749 && at<=751) bits[0]=1;
    if (dev.reply==Reply::TailRate && at>=1498) std::memset(bits,1,67);
    if (dev.reply==Reply::Gap && (at==750 || at==753)) bits[0]=1;
    if (dev.reply==Reply::Cluster && (at==100 || at==106)) bits[0]=1;
    if (d8 && at==250) field[294]=4;
    return true;
}

bool contains(const std::string& text,const char* part) {return text.find(part)!=std::string::npos;}

int main() {
    int failures=0;
    auto check=[&](bool ok,const char* label) {
        std::cout<<(ok?"[PASS] ":"[FAIL] ")<<label<<'\n';
        if (!ok) ++failures;
    };
    wchar_t dir[MAX_PATH]{},file[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH,dir) || !GetTempFileNameW(dir,L"blr",0,file)) UnexpectedDriveCall();
    const std::filesystem::path path(file);
    auto contents=[&] {
        std::ifstream in(path);
        return std::string(std::istreambuf_iterator<char>(in),std::istreambuf_iterator<char>());
    };
    BlerResult r;
    std::string screen,csv;
    DiscInfo disc;
    auto setup=[&](Reply reply,bool d8=false,bool extended=false) {
        dev={};dev.reply=reply;dev.d8=d8;dev.extended=extended;
        disc=Audio(reply==Reply::TailRate?1501:1500);
        g_interrupt.SetInterrupted(false);
    };
    auto run=[&](int requested=10, bool quick=false) {
        OpticalDrive drive;
        drive.Open(L'X');
        std::ostringstream out;
        auto* previous=std::cout.rdbuf(out.rdbuf());
        const bool success=quick ? drive.RunC2Scan(disc,r,requested) : drive.RunBlerScan(disc,r,requested);
        std::cout.rdbuf(previous);
        screen=out.str();csv.clear();
        if (!success) return false;
        if (!drive.SaveBlerLog(r,path.wstring())) UnexpectedDriveCall();
        csv=contents();
        return true;
    };
    auto both=[&](const char* message){return contains(screen,message) && contains(csv,message);};
    auto unchanged=[&](const std::string& prior) {
        g_interrupt.SetInterrupted(false);
        OpticalDrive drive;
        return !drive.SaveBlerLog(r,path.wstring()) && contents()==prior && !r.CanAssessC2() &&
            !contains(screen,"BLER SCAN REPORT");
    };
    for (auto reply:{Reply::Tail,Reply::Summary,Reply::Pad,Reply::FullByte}) {
        setup(reply,false,reply!=Reply::FullByte);
        const int expected=reply==Reply::Pad?0:reply==Reply::FullByte?8:1;
        check(run() && r.totalC2Errors==expected && !r.hasC1Data && !r.totalC1Errors &&
            r.c1Samples.empty() && r.qualityRating!="EXCELLENT" &&
            (!expected || (both("Drive C2 reporting  ACTIVE") && contains(screen,"C2 Pointer Distribution"))),
            "MMC summary and padding are separate from all 294 bitmap bytes, including FF and the tail");
    }
    for (bool quick : {false,true}) {
        auto evidence=[&]() -> const QuickC2::Evidence& {return quick ? *r.quickC2 : *r.blerScan;};
        for (bool extended : {false,true}) {
            setup(Reply::LastBit,false,extended);
            check(run(10,quick) && r.totalC2Errors==1 && r.totalC2Sectors==1 &&
                !evidence().conflicts && !evidence().unconfirmedPointers && dev.sweep.size()==1500 &&
                r.worstSectorLBA==751,"valid final-byte 0x20 survives either MMC format without a recheck");
        }
        setup(Reply::Contradiction,false,true);
        check(run(10,quick) && evidence().conflicts==1 && evidence().rechecked==1 &&
            evidence().unconfirmedPointers==1 && evidence().unconfirmedSectors==1 &&
            !evidence().changedFormat && !r.totalC2Errors && !r.totalC2Sectors && !r.avgC2PerSecond &&
            std::all_of(r.perSecondC2.begin(),r.perSecondC2.end(),[](auto v){return v.second==0;}) &&
            !r.maxC2PerSecond && !r.consecutiveErrorSectors && r.errorClusters.empty() &&
            !r.CanAssessC2() && r.qualityRating=="NOT RATED" && both("Unconfirmed C2") &&
            both("Compact rechecks") && contains(csv,"BitmapOr,UnconfirmedBits") &&
            contains(csv,"Sector,00:10.013,2,751,1,0,,MMC conflict - compact recheck,,,,,,,1") &&
            contains(csv,"Command,00:10.013,2,751,1,1,,Read,1,") && contains(csv,",0,32,") &&
            contains(csv,"Command,00:10.013,2,751,1,0,,Read,2,") &&
            (quick || (r.tracks[1].unconfirmed==1 && !r.tracks[1].flagged && r.topWorstC2Sectors.empty())),
            "CL9P tail with zero summary and clear compact recheck remains in evidence only");
        std::ostringstream summary;
        PrintUnverifiedC2Summary(summary,r);
        check(contains(summary.str(),"1 unconfirmed C2 pointer in 1 sector excluded from totals."),
            "the comprehensive report keeps unconfirmed C2 evidence visible");
        for (auto response : {Reply::RepeatBit,Reply::PartialMatch,Reply::NewPosition,
                              Reply::CheckRecovery,Reply::MissingBitmap}) {
            setup(response,false,true);
            const int uncertain=response==Reply::PartialMatch || response==Reply::NewPosition;
            check(run(10,quick) && r.totalC2Errors==1 && r.totalC2Sectors==1 && r.worstSectorLBA==751 &&
                evidence().unconfirmedPointers==uncertain && evidence().conflicts==1 &&
                evidence().rechecked==1 && !r.CanAssessC2() && dev.sweep.size()==1501 &&
                r.recoveredC2Errors==int(response==Reply::CheckRecovery),
                "compact bits count once by position, including new bits and a repeated final bit");
        }
        for (auto response : {Reply::RefusedCheck,Reply::ShortCheck,Reply::ChangedAudio}) {
            setup(response,false,true);
            const bool changed=response==Reply::ChangedAudio;
            check(run(10,quick) && !r.totalC2Errors && !r.totalReadFailures && !r.CanAssessC2() &&
                evidence().unconfirmedPointers==1+int(changed) && evidence().unavailable==int(!changed) &&
                evidence().differentAudio==int(changed) && evidence().conflicts==1 &&
                both(changed ? "Audio changed on reread" : "recheck unavailable") &&
                contains(csv,changed ? "audio changed" : response==Reply::ShortCheck ? "Short transfer" : "05/24/00"),
                "failed, short or changed-audio checks cannot erase evidence or certify the sector");
        }
        setup(Reply::ReplacedAudio,false,true);
        check(run(10,quick) && dev.sweep.size()==1502 && !r.totalC2Errors && !r.CanAssessC2() &&
            evidence().differentAudio==1 && !evidence().rechecked && evidence().unconfirmedPointers==2 &&
            contains(csv,"audio changed") && both("Audio changed on reread"),
            "a compact check matching only the replacement audio leaves both disputed positions unconfirmed");
        setup(Reply::CheckSwap,false,true);
        check(!run(10,quick) && r.aborted && r.mediumChanged && dev.sweep.back()==751,
            "disc change during compact verification stops the sweep before the next LBA");
    }
    setup(Reply::Fallback,false,true);
    check(run() && r.blerScan->changedFormat && !r.c1.measuredSectors && !r.CanAssessC2() &&
        r.totalC2Errors==1 && r.qualityRating=="NOT RATED" && both("C2 format") && contains(csv,"Command rejected"),
        "compact retries never create C1 coverage or borrow a grade from extended reads");
    setup(Reply::Retry,false,true);
    check(run() && !r.totalReadFailures && r.blerScan->retries==1 && r.errorClusters.empty() &&
        !r.CanAssessC2() && both("Reads with command faults: 1") && contains(csv,"03/11/00"),
        "a successful alternate command retains the earlier medium error");
    setup(Reply::Recovered,true);
    check(run() && r.totalC2Errors==1 && r.recoveredC2Errors==1 && r.recoveredC2Sectors==1 &&
        r.totalC2Sectors==1 && r.maxC2InSingleSector==1 && r.tracks[1].pointers==1 &&
        both("Included from recovered reads: 1 pointer") && r.qualityRating=="NOT RATED" &&
        contains(csv,"Drive reported recovery") && contains(csv,"01/00/00,7,") &&
        !contains(csv,"read cleanly") && !contains(screen,"No C2 activity"),
        "one recovered pointer is included once even when the D8 block counter is seven");
    setup(Reply::BlocksOnly,true);
    check(run() && !r.totalC2Errors && r.blerScan->conflicts==1 && !r.CanAssessC2() &&
        both("Further testing recommended") && !contains(screen,"No action suggested") &&
        both("Counters disagree") && contains(csv,"00/00/00,9,"),
        "D8 blocks without matching pointers limit confidence and never inflate pointer totals");
    for (auto reply:{Reply::Hardware,Reply::Short,Reply::Medium}) {
        setup(reply,true);
        const bool medium=reply==Reply::Medium;
        check(run() && r.totalReadFailures==1 && r.HasConfirmedFailure()==medium &&
            r.c1.measuredSectors==1499 && !r.totalC2Errors && !r.maxC2PerSecond &&
            r.perSecondReadFailures[11].second==1 && r.errorClusters.empty()!=medium &&
            r.qualityRating==(medium?"BAD":"NOT RATED") &&
            both("Further testing recommended") && !contains(csv,"Replacement disc recommended") &&
            both(medium?"Medium errors: 1":"Device or transfer failures: 1") &&
            contains(csv,reply==Reply::Short?"Short transfer":medium?"03/11/00":"04/44/00") &&
            contains(csv,"Sector,00:10.013,2,751,1,,,") && !contains(csv,"No errors detected"),
            "failed commands leave a gap in measured coverage and only medium errors fail the disc");
        ComprehensiveScanResult composite;
        composite.bler=r;
        composite.rot.totalRereadTests=3;
        ComprehensiveQuality::Finalize(composite);
        check(composite.overallRating==(medium?"F":"INCOMPLETE"),
            "device and short-transfer faults cannot fail the comprehensive assessment");
    }
    setup(Reply::NoData,true);
    check(run() && r.blerScan->readable==0 && r.blerScan->otherFailures==1500 &&
        !r.HasConfirmedFailure() && !r.CanAssessC2() && r.c1Samples.empty() && r.blerScan->intervals.empty() &&
        both("No readings available") && !contains(csv,"Interval,00:") && r.qualityRating=="NOT RATED",
        "a sweep with no valid transfers cannot fabricate zero C1 or C2 measurements");
    check(both("Further testing recommended") && !contains(screen,"Replacement disc recommended"),
        "repeated transport failures alone cannot justify replacing a disc");
    const auto prior=contents();
    for (auto reply:{Reply::Change,Reply::Swap,Reply::UnlockSwap,Reply::Cancel}) {
        setup(reply,true);
        check(!run() && r.mediumChanged==(reply!=Reply::Cancel) && r.aborted &&
            dev.restores==1 && (reply!=Reply::Change || dev.sweep.size()==752) && unchanged(prior),
            "media change during reads, identity change, unlock swap and final cancellation block publication");
    }
    setup(Reply::Zero);
    ++dev.generation;
    check(!run() && r.mediumChanged && dev.probes.empty() && unchanged(prior),
        "a stale prescan identity stops before the first probe");
    setup(Reply::Zero,true);
    check(run() && r.hasC1Data && r.totalC1Errors==4 && r.c1.measuredSectors==1500 &&
        !r.CanAssessC2() && both("Drive C2 reporting  INCONCLUSIVE") && both("does not assess the disc's condition") &&
        r.qualityRating=="NOT RATED" && !contains(screen,"no uncorrectable errors"),
        "D8 C1 availability alone cannot validate C2 reporting");
    for (auto reply:{Reply::Confirm,Reply::Miss}) {
        setup(reply,true);
        const bool confirmed=reply==Reply::Confirm;
        check(run() && dev.validationReads>=15 && r.CanAssessC2()==confirmed && !r.totalC2Errors &&
            r.qualityRating==(confirmed?"EXCELLENT":"NOT RATED") &&
            both(confirmed?"Drive C2 reporting  CONFIRMED":"Drive C2 reporting  UNRELIABLE"),
            "independent samples validate the method or expose a missed flag without adding sweep pointers");
    }
    for (auto [phase,label] : {
        std::pair{Recovery::AudioProbe,"Audio format probe"},
        std::pair{Recovery::C2Probe,"C2 probe"},
        std::pair{Recovery::CacheRead,"Validation cache read"},
        std::pair{Recovery::Comparison,"Validation sample"},
        std::pair{Recovery::Sweep,"Sweep"}}) {
        setup(Reply::Confirm,phase!=Recovery::AudioProbe);
        dev.recover=phase;
        const bool ok=run();
        const bool sweep=phase==Recovery::Sweep;
        const auto warning=std::string(label)+" at LBA "+std::to_string(dev.recoveryLba);
        const auto name=std::string("recovery during ")+label+" withholds the grade and preserves the sense code";
        const auto cacheRow=","+std::to_string(dev.recoveryLba)+","+std::to_string(dev.recoverySectors)+",,,Recovered,";
        check(ok && dev.recoveryLba!=MAXDWORD && !r.totalReadFailures && !r.totalC2Errors &&
            !r.recoveredC2Errors && r.blerScan->recoveredReads==(sweep?1:0) &&
            !r.CanAssessC2() && r.qualityRating=="NOT RATED" && both("Drive C2 reporting  CONFIRMED") &&
            both("01/17/00") && (sweep ? both("Recovered reads: 1") : both(warning.c_str())) &&
            (phase!=Recovery::CacheRead || contains(csv,cacheRow.c_str())) &&
            (phase!=Recovery::Comparison || (contains(csv,"ValidationCommand,") &&
                contains(csv,",1,1,,Recovered,1,0x2,01/17/00,1,"))) &&
            both("Read warnings prevent an overall grade.") && !contains(csv,"Quality rating: EXCELLENT"),name.c_str());
    }
    ComprehensiveScanResult combined;
    combined.bler=r;
    std::ostringstream warningSummary;
    PrintUnverifiedC2Summary(warningSummary,r);
    check(contains(warningSummary.str(),"Drive C2 reporting: CONFIRMED") &&
        contains(warningSummary.str(),"1500 of 1500 sectors") && contains(warningSummary.str(),"READ WARNINGS") &&
        contains(ComprehensiveQuality::MissingMeasurements(combined),"read warnings limited the C2 assessment"),
        "a complete sweep with a recovery keeps confirmed reporting and explains the missing grade");
    setup(Reply::Medium,true);
    dev.recover=Recovery::C2Probe;
    check(run() && r.qualityRating=="BAD" && r.HasConfirmedFailure() && both("C2 probe at LBA 0 recovered") &&
        both("Medium errors: 1") && !r.totalC2Errors,
        "a confirmed medium failure takes precedence over a recovered probe");
    setup(Reply::Confirm,true);
    dev.hardwareGap=true;
    const bool gapOk=run();
    combined.bler=r;
    ComprehensiveQuality::Finalize(combined);
    check(gapOk && combined.overallRating=="INCOMPLETE" && contains(combined.summary,"C2 coverage was incomplete") &&
        !contains(combined.summary,"C2 was unavailable or unverified"),
        "the overall assessment attributes the incomplete grade to missing coverage");
    std::ostringstream console,reportFile;
    PrintUnverifiedC2Summary(console,r);
    reportFile<<r.C2MeasurementLabel()<<'\n';
    PrintUnverifiedC2Summary(reportFile,r,"",false);
    for (const auto* output : {&console,&reportFile}) {
        const auto text=output->str();
        check(gapOk && r.qualityRating=="NOT RATED" && both("Drive C2 reporting  CONFIRMED") &&
            contains(text,"Drive C2 reporting: CONFIRMED") && contains(text,"INCOMPLETE COVERAGE") &&
            contains(text,"1499 of 1500 sectors") && !contains(text,"NOT INDEPENDENTLY VERIFIED") &&
            !contains(text,"has not independently"),
            output==&console ? "comprehensive console keeps confirmed detection with incomplete coverage"
                             : "comprehensive file keeps confirmed detection with incomplete coverage");
    }
    {
        BlerResult example;
        auto& scan=example.blerScan.emplace();
        scan.otherFailures=example.totalReadFailures=1;
        check(example.Advice().reason==DiscAdvice::CheckMeasurement.reason,
            "A failed device command alone calls for measurement on another drive");
        scan.otherFailures=example.totalReadFailures=0;
        scan.recoveredReads=1;
        check(example.Advice().reason==DiscAdvice::CheckRetries.reason,
            "Recovered reads alone do not establish an audio mismatch");
        scan.recoveredReads=0;
        scan.mediaFailures=2;
        scan.events={{.lba=45,.medium=true},{.lba=46,.medium=true}};
        check(example.Advice().action==DiscAdvice::Action::Test,
            "Adjacent medium errors prompt an independent range check");
        scan.events.back().lba=95;
        check(example.Advice().action==DiscAdvice::Action::Replace,
            "Separate medium error regions retain the backup and replacement warning");
    }
    for (bool adjacent : {false,true}) {
        setup(Reply::Medium,true);
        dev.pointerAfterFailure=adjacent;
        check(run() && r.qualityRating=="BAD" && r.totalC2Sectors==int(adjacent) &&
            r.tracks[1].flagged==int(adjacent) && r.consecutiveErrorSectors==1+int(adjacent) &&
            both(adjacent ? "Longest run of sectors with C2 pointers or medium errors: 2"
                          : "Longest run of sectors with C2 pointers or medium errors: 1") &&
            both("Flagged counts sectors with C2 pointers") && !contains(csv,"Longest run of flagged sectors"),
            adjacent ? "a medium failure and adjacent pointer extend the run with just one flagged sector"
                     : "a single medium failure contributes to the labelled run with zero flagged sectors");
    }
    setup(Reply::Split);
    check(run() && r.tracks.size()==2 && !r.tracks[0].pointers && r.tracks[1].pointers==1 &&
        contains(csv,"Interval,00:10.013,2,751,75,1,") && contains(csv,"Sector,00:10.013,2,751,1,1,") &&
        both("FLAGGED"),"the first sector of track two stays with track two inside a disc second");
    setup(Reply::Run);
    check(run() && r.consecutiveErrorSectors==3 && r.observedC2Band=="ACCEPTABLE" && r.qualityRating=="ACCEPTABLE" &&
        r.tracks[0].flagged==2 && r.tracks[1].flagged==1,"adjacent audio tracks preserve consecutive runs");
    setup(Reply::Gap);
    disc.tracks[1].pregapLBA=disc.tracks[1].startLBA=disc.tracks[1].index01LBA=753;
    TrackInfo data;data.isAudio=false;data.trackNumber=2;data.startLBA=751;data.endLBA=752;
    disc.tracks[1].trackNumber=3;
    disc.tracks.insert(disc.tracks.begin()+1,data);
    check(run() && r.totalSectors==1498 && r.errorClusters.size()==2 && r.consecutiveErrorSectors==1 &&
        dev.sweep[751]==753 && r.tracks[1].number==3,"data gaps split runs, clusters and measurement intervals");
    setup(Reply::TailRate);
    check(run() && std::abs(r.avgC2PerSecond-201*75.0/1501)<1e-9 && r.observedC2Band=="FAIR" && r.qualityRating=="FAIR" &&
        both("10.04 pointers/sec") && contains(csv,",Partial,") && contains(screen,"partial interval") &&
        r.tracks[1].readable==750 && r.tracks[1].pointers==201,
        "exact duration gives 10.04 pointers per second and a FAIR grade across 1501 readable sectors");
    setup(Reply::TailRate);
    disc.tracks.resize(1);disc.tracks[0].endLBA=1500;
    check(run() && r.maxC2PerSecond==5025 && r.worstSecondLBA==1500 &&
        contains(csv,"Interval,00:20.000,1,1500,1,67,5025.00000,Partial") &&
        both("67 in 1 sector from LBA 1500"),"a one-sector tail records its true count and normalized interval rate");
    setup(Reply::Zero);
    disc.tracks[0].isAudio=false;
    check(run() && dev.probes.front()==751 && dev.sweep.front()==751 && dev.sweep.size()==749 &&
        r.tracks.size()==1 && r.tracks.front().number==2,"data-first discs negotiate C2 at an audio address");
    setup(Reply::BadProbe);
    check(run() && dev.probes.back()==750 && r.blerScan->probe.mediumErrors && !r.CanAssessC2(),
        "a bad first probe tries another audio address without discarding warnings");
    setup(Reply::Zero);
    disc.selectedSession=1;disc.sessionCount=2;disc.tracks[1].session=2;
    check(run() && dev.sweep.size()==751 && r.tracks.size()==1 && r.totalSectors==751 &&
        r.graphSectors==751 && dev.sweep.back()==750,"selected session controls probing, graph and sweep");
    setup(Reply::Zero);
    disc.tracks[1].pregapLBA=749;
    check(!run() && dev.probes.empty() && r.aborted,"overlapping TOC ranges are rejected before discovery");
    for (int scenario=0;scenario<3;++scenario) {
        setup(Reply::Cluster);
        dev.actual=32;dev.rejectSpeed=true;dev.missingSpeed=scenario==1;dev.drift=scenario==2;
        check(run(4) && r.peaks.scanSpeedX==(scenario==0?32:0) && r.errorClusters.size()==(scenario==0?1u:2u) &&
            both("4x requested (failed or rejected)") && both(scenario==0?"~32x reported":"actual speed unverified") &&
            !contains(screen,"Low scan speed"),"readback controls confidence and spacing after a rejected speed request");
    }
    const auto sweepResult=r;
    check(!r.blerScan->speed.Stable() && both("default three-sector spacing"),
        "the report discloses the spacing fallback when speed changes");
    setup(Reply::Vendor);
    check(run() && r.pioneerVendorQuality && r.pioneerE22Total==7 && !r.CanAssessC2() &&
        !r.blerScan && dev.sweep.empty() && contains(csv,"Pioneer E22 Total:     7"),
        "Pioneer vendor E22 remains separate and uses the staged writer");
    const auto previous=contents();
    OpticalDrive writer;
    g_interrupt.SetInterrupted(true);
    check(!writer.SaveBlerLog(r,path.wstring()) && contents()==previous,"pre-export cancellation preserves the prior log");
    g_interrupt.SetInterrupted(false);
    HANDLE locked=CreateFileW(file,GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (locked==INVALID_HANDLE_VALUE) UnexpectedDriveCall();
    const bool committed=writer.SaveBlerLog(sweepResult,path.wstring());
    CloseHandle(locked);
    check(!committed && contents()==previous,"failed publication preserves the prior log");
    std::filesystem::remove(path);
    return failures?1:0;
}
