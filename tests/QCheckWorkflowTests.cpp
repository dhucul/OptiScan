#define NOMINMAX
#include "../OpticalDrive.h"
#include "../PioneerVendor.h"
#include "../InterruptHandler.h"
#include "../DiscRotQuality.h"
#include "../ComprehensiveQuality.h"
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <filesystem>
#include <fstream>
#include <type_traits>

namespace {
enum class Radial { Off, Good, Warming, StartRejected, OpcodeRejected, LaterRejected, Ambiguous, ReadRejected, ShortRead,
    DelayedTE, Overlap, Missed, LateFailure, StopFailure, Cancel, Early, LateByOne, NeverReady,
    DeferredStart, DeferredRead, DeferredReady, ReadFieldRejected, LaterReadRejected };
struct DriveState {
    Radial radial=Radial::Off;
    int cdStarts=0,cdStops=0,cdSeeks=0,cdReady=0;
    bool cdPending=false;
    int cdReads=0;
    int pioneerProbes=0;
    DWORD cdFrame=0,cdLBA=0;
    int pass=0, polls=0, readbacks=0, stops=0, closes=0, vendorCommandsAfterClose=0;
    int cancelPass=0, cancelReadback=0, failStopPass=0;
    DWORD sectors=150;
    bool active=false, invalidSample=false, failStop=false, cancelOnStop=false, primaryC2=false;
    bool failEviction=false, recheckC2=false, recheckCU=false;
    bool shiftedC2=false, unknownWidth=false, primaryCU=false;
    int missingPoll=0;
    bool silentRecheck=false, rejectE1=false, mixed=false;
    int liteOnProbes=0;
    DiscRot::AudioRanges sessions;
    bool hardwareBalance=false, failVendorStart=false;
    DWORD scanFirst=0,scanLast=0;
    bool pioneer=false, cdCheckComplete=false, cdCheckUnsupported=false, cancelCdCheck=false;
    int cdPolls=0, cdCheckErrors=9;
    bool rot=false, noC2=false, balance=false, failBalanceRepeats=false, failBalanceRetest=false;
    int balanceReads=0, probes=0;
    bool lostC2=false, floorDrive=false;
} state;
[[noreturn]] void Unexpected() {throw std::runtime_error("Unexpected hardware command in Q-Check test");}
}
// Transport doubles never open a physical device. The actual Q-Check workflow
// and reporting code run against a deterministic audio disc.
bool ScsiDrive::Open(wchar_t) {m_handle=reinterpret_cast<HANDLE>(1);return true;}
void ScsiDrive::Close() {if(IsOpen())++state.closes;m_handle=INVALID_HANDLE_VALUE;state.active=false;}
bool ScsiDrive::PreventMediumRemoval(bool) {return true;}
bool ScsiDrive::GetMediaStatus(DriveHealthCheck& info) {info.mediaPresent=info.mediaReady=true;return true;}
bool ScsiDrive::WaitForDriveReady(int) {
    if (state.cdPending) Unexpected();
    ++state.cdReady;
    return state.radial!=Radial::NeverReady;
}
bool ScsiDrive::SeekToLBA(DWORD at) {
    if (state.radial==Radial::Off || state.cdPending) Unexpected();
    ++state.cdSeeks;
    state.cdLBA=at;
    return true;
}
bool ScsiDrive::GetModePage2A(std::vector<BYTE>& page) {
    if(state.active)Unexpected();page.assign(16,0);page[0]=0x2A;page[1]=14;page[12]=2;return true;
}
bool ScsiDrive::ReadSectorsAudioOnly(DWORD,DWORD,BYTE*) {
    if(state.active)Unexpected();return !state.failEviction;
}
bool ScsiDrive::ReadSector(DWORD,BYTE*,BYTE*) {
    if (!state.rot || state.active) Unexpected();
    return false;
}
bool ScsiDrive::ReadSectorAudioOnly(DWORD,BYTE* audio) {
    if (state.active) Unexpected();
    std::memset(audio,0,AUDIO_SECTOR_SIZE);return true;
}
bool ScsiDrive::ReadSectorWithC2Ex(DWORD lba,BYTE* audio,BYTE*,int& c2,BYTE*,
    const C2ReadOptions&,BYTE*,BYTE*,BYTE*,int*,int*) {
    c2=state.floorDrive && lba==771 ? 2 : 0;return ReadSectorAudioOnly(lba,audio);
}
bool ScsiDrive::ReadSectorWithC2(DWORD lba,BYTE* audio,BYTE*,int& c2) {
    if (!state.balance) Unexpected();
    const int attempt=state.balanceReads++;
    const bool failed=attempt<900 ? state.failBalanceRepeats && attempt%3==0 : state.failBalanceRetest && attempt<930;
    c2=failed ? 999 : 0; // A failed transfer's buffer is deliberately invalid.
    Sleep(1);
    return !failed && ReadSectorAudioOnly(lba,audio);
}
bool ScsiDrive::CheckC2Support() {
    ++state.probes;
    m_c2Mode=state.noC2 ? C2Mode::NotSupported : C2Mode::ErrorPointers;
    return !state.noC2;
}
bool ScsiDrive::DetectCapabilities(DriveCapabilities& caps) {
    caps.bufferSizeKB=1;
    if (state.lostC2 || state.floorDrive) {
        caps.activeCDReadProbesPerformed=true;
        caps.supportsC2ErrorReporting=state.floorDrive;
        m_c2Mode=state.floorDrive ? C2Mode::PlextorD8 : C2Mode::NotSupported;
        caps.supportedReadSpeeds={10*CD_SPEED_1X,10*CD_SPEED_1X,16*CD_SPEED_1X,24*CD_SPEED_1X};
    }
    return true;
}
bool ScsiDrive::SpinDown() {return true;}
bool OpticalDrive::DetectDriveCapabilities(DriveCapabilities& caps) {return m_drive.DetectCapabilities(caps);}
bool OpticalDrive::DefeatDriveCache(DWORD,DWORD) {return true;}
DWORD OpticalDrive::CalculateTotalAudioSectors(const DiscInfo& disc) const {return disc.leadOutLBA;}
bool ScsiDrive::SupportsQCheck() {return false;}
bool ScsiDrive::SupportsPioneerScan(const DiscRot::AudioRanges& ranges) {
    if(state.mixed && ranges!=DiscRot::AudioRanges{{0,99},{250,349}}) Unexpected();
    ++state.pioneerProbes;
    return state.pioneer && !state.rejectE1;
}
bool ScsiDrive::SupportsLiteOnScan(DWORD first,DWORD last) {
    if(state.mixed && (first!=0 || last!=99))Unexpected();
    ++state.liteOnProbes;
    m_liteonScanMethod=LiteOnScanMethod::MeasuredIntervals;
    return (!state.balance || state.hardwareBalance) && !state.noC2 && !state.floorDrive;
}
void ScsiDrive::SetSpeed(int multiplier,int) {
    if (!IsOpen()) return;
    if (state.active) Unexpected();
    if (state.floorDrive && multiplier>0) multiplier=(std::max)(10,multiplier);
    m_currentSpeed=multiplier<=0 ? CD_SPEED_MAX : static_cast<WORD>(multiplier*CD_SPEED_1X);
}
bool ScsiDrive::GetActualSpeed(WORD& read,WORD& write) {
    if (state.balance || (state.rot && !state.active)) {read=m_currentSpeed;write=0;return true;}
    if (!IsOpen() || !state.active) Unexpected();
    ++state.readbacks;read=10*CD_SPEED_1X;write=0;
    if (state.pass==state.cancelPass && state.readbacks==state.cancelReadback) g_interrupt.SetInterrupted(true);
    return true;
}
bool ScsiDrive::LiteOnScanStart(DWORD first,DWORD last) {
    if (!IsOpen() || state.active) Unexpected();
    state.sessions.emplace_back(first,last);
    if(state.mixed) {
        if(!((first==0 && last==99) || (first==250 && last==349)))Unexpected();
    } else if(state.hardwareBalance) {
        if(last>=state.sectors || last-first+1!=1875 || first%75!=0) Unexpected();
    } else if(first!=0 || last!=state.sectors-1) Unexpected();
    state.scanFirst=first;state.scanLast=last;
    if(state.failVendorStart)return false;
    ++state.pass;state.polls=state.readbacks=0;state.active=true;return true;
}
bool ScsiDrive::LiteOnScanPoll(int& c1,int& c2,int& cu,DWORD& lba,bool& done,DWORD* covered,bool* valid) {
    if (!IsOpen() || !state.active) Unexpected();
    lba=state.invalidSample && state.polls>0 ? 50 : state.scanFirst+state.polls*75;
    ++state.polls;
    c1=4;c2=(state.primaryC2 && state.pass==1) || (state.recheckC2 && state.pass==2) ? 1 : 0;
    cu=state.recheckCU && state.pass==2 ? 1 : 0;
    if(state.shiftedC2)c2=state.polls==state.pass?1:0;
    if(state.primaryCU && state.pass==1 && state.polls==1)cu=1;
    if(state.silentRecheck && state.pass==2)c1=c2=cu=0;
    done=lba+74>=state.scanLast;
    *valid=state.polls!=state.missingPoll || (state.hardwareBalance && state.pass>1);
    *covered=(!*valid || (state.unknownWidth && state.polls==2))?0:std::min<DWORD>(75,state.scanLast-lba+1);
    return true;
}
bool ScsiDrive::LiteOnScanStop() {
    if (!IsOpen()) {++state.vendorCommandsAfterClose;return false;}
    ++state.stops;
    if(state.cancelOnStop)g_interrupt.SetInterrupted(true);
    if(state.failStop || (state.failStopPass>0 && state.failStopPass==state.pass))return false;
    state.active=false;return true;
}
bool ScsiDrive::PlextorQCheckStart(DWORD,DWORD) {Unexpected();}
bool ScsiDrive::PlextorQCheckPoll(int&,int&,int&,DWORD&,bool&) {Unexpected();}
bool ScsiDrive::PlextorQCheckStop() {Unexpected();}
bool ScsiDrive::PioneerScanStart(DWORD first,DWORD last) {return LiteOnScanStart(first,last);}
bool ScsiDrive::PioneerScanPoll(int& c1,int& c2,int& cu,DWORD& lba,bool& done,bool* valid,DWORD* sectors) {
    return LiteOnScanPoll(c1,c2,cu,lba,done,sectors,valid);
}
bool ScsiDrive::PioneerScanStop() {return LiteOnScanStop();}

bool PioneerVendor::IsPioneerDrive() {return state.pioneer;}
PioneerPureReadOffGuard::PioneerPureReadOffGuard(ScsiDrive& drive,bool active):m_pioneer(drive) {if(active && !state.pioneer)Unexpected();}
PioneerPureReadOffGuard::~PioneerPureReadOffGuard()=default;
PioneerPerformanceModeGuard::PioneerPerformanceModeGuard(ScsiDrive& drive,bool active):m_pioneer(drive) {if(active && !state.pioneer)Unexpected();}
PioneerPerformanceModeGuard::~PioneerPerformanceModeGuard()=default;
PioneerCdInspectionGuard::PioneerCdInspectionGuard(ScsiDrive& drive,bool active):m_pioneer(drive) {if(active && !state.pioneer)Unexpected();}
PioneerCdInspectionGuard::~PioneerCdInspectionGuard()=default;
static ScsiCommandSense FixedSense(BYTE response,BYTE key,BYTE asc,BYTE ascq=0) {
    BYTE raw[18]={response,0,key,0,0,0,0,10,0,0,0,0,asc,ascq};
    return ScsiCommandSense::Decode(raw,sizeof raw);
}
bool PioneerVendor::CdCheckStartWithSense(uint32_t address,uint32_t unit,ScsiCommandSense& sense) {
    sense={};
    if (state.radial!=Radial::Off) {
        if (state.cdPending || unit!=38) Unexpected();
        ++state.cdStarts;
        state.cdFrame=address-0x6000;
        state.cdPolls=0;
        if ((state.radial==Radial::Warming || state.radial==Radial::NeverReady) && state.cdStarts==1) {
            sense=FixedSense(0x70,2,4,1);return false;
        }
        if (state.radial==Radial::StartRejected || (state.radial==Radial::LaterRejected && state.cdStarts>1))
            {sense=FixedSense(0x70,5,0x24);return false;}
        if (state.radial==Radial::OpcodeRejected) {sense=FixedSense(0x70,5,0x20);return false;}
        // A deferred error or missing response leaves the start ambiguous.
        state.cdPending=true;
        if (state.radial==Radial::DeferredStart) {sense=FixedSense(0x71,5,0x24);return false;}
        if (state.radial==Radial::DeferredReady && state.cdStarts==1) {
            sense=FixedSense(0x71,2,4,1);return false;
        }
        if (state.radial==Radial::Ambiguous) return false;
        return true;
    }
    state.cdPolls=0;
    if (state.cdCheckUnsupported) {sense=FixedSense(0x70,5,0x24);return false;}
    return true;
}
bool PioneerVendor::CdCheckRead(PioneerCdCheckResult& reading) {
    if (state.radial!=Radial::Off) {
        if (!state.cdPending) Unexpected();
        reading={};
        ++state.cdPolls;
        ++state.cdReads;
        if (state.radial==Radial::ReadRejected || (state.radial==Radial::LaterReadRejected && state.cdReads>1)) {
            reading.sense=FixedSense(0x70,5,0x20);return false;
        }
        if (state.radial==Radial::ReadFieldRejected || (state.radial==Radial::DeferredRead && state.cdReads==1)) {
            BYTE raw[]={0x72,5,0x24,0,0,0,0,8,2,6,0,0,0xc0,0,3,0};
            if (state.radial==Radial::DeferredRead) raw[0]=0x73;
            reading.sense=ScsiCommandSense::Decode(raw,sizeof raw);
            return false;
        }
        reading.commandAccepted=true;
        if (state.radial==Radial::ShortRead) {reading.transferred=32;return false;}
        reading.transferred=64;
        reading.valid=reading.dataValid=reading.teDataValid=true;
        reading.endAddress=state.cdFrame+37;
        if (state.radial==Radial::Early) {
            if (state.cdPolls==1) reading.endAddress=state.cdFrame;
            else if (state.cdPolls==2) --reading.endAddress;
            else reading.c2Uncorrectable=7;
        }
        if (state.radial==Radial::LateByOne) ++reading.endAddress;
        if (state.radial==Radial::LaterReadRejected) reading.c2Uncorrectable=9;
        if (state.radial==Radial::Overlap && state.cdStarts==2) {
            if (state.cdPolls==1) --reading.endAddress; // stale first window
            else reading.c2Uncorrectable=3;
        }
        if (state.radial==Radial::DelayedTE) {
            reading.teDataValid=state.cdPolls>1;
            if (reading.teDataValid) reading.c2Uncorrectable=7;
        }
        if (state.radial==Radial::Missed ||
            (state.radial==Radial::LateFailure && state.cdStarts>1)) reading.endAddress+=38;
        if ((state.radial==Radial::LateFailure || state.radial==Radial::LaterRejected) &&
            state.cdStarts==1) reading.c2Uncorrectable=9;
        if (state.radial==Radial::Cancel) g_interrupt.SetInterrupted(true);
        return true;
    }
    if (state.cdPolls>0 && !state.cdCheckComplete) return false;
    reading.valid=reading.dataValid=reading.teDataValid=true;
    reading.endAddress=(std::min)(150+38*++state.cdPolls-1,150+static_cast<int>(state.sectors)-1);
    reading.c2Uncorrectable=static_cast<uint16_t>(state.cdCheckErrors);
    if (state.cancelCdCheck) g_interrupt.SetInterrupted(true);
    return true;
}
bool PioneerVendor::CdCheckStop(uint32_t address,uint32_t unit) {
    if (state.radial!=Radial::Off && (!state.cdPending || address!=state.cdFrame+0x6000 || unit!=38)) Unexpected();
    state.cdPending=false;
    ++state.cdStops;
    return state.radial!=Radial::StopFailure;
}
bool PioneerVendor::GetCdPhysicalTrackParameters(uint32_t,double& velocity,double& pitch) {
    if (state.radial==Radial::Off) Unexpected();
    velocity=1.2;pitch=1.6;return true;
}
PioneerCdCheckGrade GradePioneerCdCheckSample(const PioneerCdCheckResult& sample) {
    return sample.c2Uncorrectable>0 ? PioneerCdCheckGrade::D : PioneerCdCheckGrade::A;
}
namespace Accessibility { bool IsEnabled() {return true;} }

int main() {
    std::cout << std::unitbuf;
    int failures=0;
    auto check=[&](bool ok,const char* text) {std::cout<<(ok?"[PASS] ":"[FAIL] ")<<text<<'\n';if(!ok)++failures;};
    DiscInfo disc;disc.leadOutLBA=150;TrackInfo track;track.trackNumber=1;track.endLBA=149;disc.tracks.push_back(track);
    auto run=[&](QCheckResult& result,std::string& output) {
        if(!state.mixed) {disc.leadOutLBA=state.sectors;disc.tracks.front().endLBA=state.sectors-1;}
        OpticalDrive drive;drive.Open(L'D');
        std::ostringstream log;auto* original=std::cout.rdbuf(log.rdbuf());
        bool success=false;
        try {success=drive.RunQCheckScan(disc,result,10);}
        catch (...) {std::cout.rdbuf(original);throw;}
        std::cout.rdbuf(original);output=log.str();return success;
    };
    auto savedLog=[&](const auto& result) {
        wchar_t folder[MAX_PATH],filename[MAX_PATH];
        if(!GetTempPathW(MAX_PATH,folder) || !GetTempFileNameW(folder,L"oqc",0,filename))
            throw std::runtime_error("Could not create Q-Check test report");
        const std::filesystem::path path(filename);
        OpticalDrive drive;
        bool saved;
        if constexpr (std::is_same_v<std::decay_t<decltype(result)>,QCheckResult>)
            saved=drive.SaveQCheckLog(result,path.wstring());
        else saved=drive.SaveDiscRotLog(result,path.wstring());
        std::ifstream file(path);
        std::ostringstream contents;contents<<file.rdbuf();file.close();
        std::filesystem::remove(path);
        if(!saved)throw std::runtime_error("Could not save Q-Check test report");
        return contents.str();
    };
    QCheckResult result;std::string output;
    // BDR-S13U 1.05, E6 CD Check start. The fixed-format SKSV bit is clear.
    BYTE fixed[22]={0x70,0,5,0,0,0,0,14,0,0,0,0,0x24};
    check(ScsiCommandSense::Decode(fixed,sizeof fixed).Rejected() &&
        !ScsiCommandSense::Decode(fixed,13).Rejected(),
        "A truncated fixed sense reply cannot supply a missing zero ASCQ");
    check(FixedSense(0xf0,5,0x24).Rejected() && !FixedSense(0xf1,5,0x24).Rejected() &&
        FixedSense(0xf1,5,0x24).Deferred() && !FixedSense(0x70,5,0x24,1).Rejected(),
        "Only a current exact opcode or command-field rejection proves native unavailability");
    check(ScsiFieldPointer::Decode(fixed,sizeof fixed).byte==-1,
        "BDR-S13U 05/24/00 without a valid field pointer never implicates byte zero");
    fixed[15]=0xcd;fixed[17]=3;
    check(ScsiFieldPointer::Decode(fixed,sizeof fixed).DescribeCdCheck()=="CDB byte 3, bit 5 (buffer offset)" &&
        ScsiFieldPointer::Decode(fixed,17).byte==-1,
        "Pioneer fixed-format command byte and bit decoding requires a complete field pointer");
    fixed[7]=7;
    check(ScsiFieldPointer::Decode(fixed,sizeof fixed).byte==-1,
        "A truncated declared sense length cannot expose stale field information");
    BYTE desc[]={0x72,5,0x26,0,0,0,0,12,0,2,0,0,2,6,0,0,0x80,0,11,0};
    check(ScsiFieldPointer::Decode(desc,sizeof desc).DescribeCdCheck()=="parameter byte 11 (unit size)" &&
        ScsiFieldPointer::Decode(desc,sizeof desc-1).byte==-1,
        "Descriptor sense distinguishes outgoing parameters from command fields");
    PioneerCdCheckSummary quick;
    auto runQuick=[&](Radial scenario,DWORD length=38,PioneerCdCheckScanMode scan=PioneerCdCheckScanMode::Quick) {
        state={};state.pioneer=true;state.radial=scenario;g_interrupt.SetInterrupted(false);
        DiscInfo audio=disc;
        audio.tracks[0].startLBA=45;
        audio.tracks[0].endLBA=45+length-1;
        audio.leadOutLBA=45+length;
        OpticalDrive drive;drive.Open(L'D');
        std::ostringstream log;auto* original=std::cout.rdbuf(log.rdbuf());
        bool success=false;
        try {success=drive.RunStandalonePioneerCdCheck(audio,scan,quick);}
        catch (...) {std::cout.rdbuf(original);throw;}
        std::cout.rdbuf(original);output=log.str();return success;
    };
    auto directsToMenu7=[&] {return output.find("menu item 7 (Quality Scan)")!=std::string::npos;};
    auto nativeOnly=[] {return !state.pioneerProbes && !state.pass;};
    check(runQuick(Radial::Good) && quick.reliable && quick.validSamples==1 &&
        state.cdLBA==45 && state.cdFrame==195 && state.cdStarts==1 && state.cdStops==1,
        "Pioneer Quick positions by LBA and requests the corresponding vendor frame");
    check(nativeOnly() && !directsToMenu7(),"30: successful Quick CD Check stays native without redirection");
    check(runQuick(Radial::Good,38,PioneerCdCheckScanMode::Full) && quick.reliable &&
        nativeOnly() && !directsToMenu7(),"30: successful Full CD Check stays native without redirection");
    check(runQuick(Radial::Warming) && state.cdStarts==2 && state.cdReady==1 &&
        state.cdSeeks==2 && state.cdStops==1 && quick.validSamples==1,
        "Pioneer Quick waits and repositions without stopping an unstarted window");
    check(runQuick(Radial::Warming,38,PioneerCdCheckScanMode::Full) &&
        state.cdStarts==2 && state.cdReady==1 && state.cdStops==1 && quick.reliable,
        "Pioneer Full waits for the drive before retrying a not-ready start");
    for (auto scan:{PioneerCdCheckScanMode::Quick,PioneerCdCheckScanMode::Full}) {
        check(!runQuick(Radial::NeverReady,38,scan) && state.cdStarts==1 && state.cdReady==1 &&
            !state.cdStops && !state.cdReads && !directsToMenu7() && nativeOnly(),
            "A failed readiness wait prevents further measurement commands");
        check(!runQuick(Radial::DeferredStart,38,scan) && state.cdStarts==3 && state.cdStops==3 &&
            !quick.startRejected && !directsToMenu7() && !quick.reliable &&
            output.find("deferred error from a prior command")!=std::string::npos,
            "Deferred fixed sense cannot skip cleanup or classify a current start as unsupported");
        check(runQuick(Radial::DeferredReady,38,scan) && state.cdStarts==2 && state.cdStops==2 &&
            !state.cdReady && nativeOnly(),
            "Deferred NOT READY still cleans up an ambiguous start before retry");
        check(runQuick(Radial::DeferredRead,38,scan) && state.cdReads==2 && state.cdStops==1 &&
            !quick.resultRejected && !directsToMenu7() && quick.validSamples==1,
            "Deferred descriptor sense does not suppress a valid result retry");
    }
    check(runQuick(Radial::Early) && state.cdReads==3 && quick.lastFrame==232 &&
        quick.worstC2Bytes==7 && quick.validSamples==1,
        "Quick ignores start and penultimate frames until the inclusive 38-sector endpoint");
    check(!runQuick(Radial::LateByOne) && !quick.validSamples && state.cdStops==3 &&
        output.find("expected end frame 232, got 233")!=std::string::npos && !directsToMenu7(),
        "Quick rejects a window displaced by a single late frame");
    check(runQuick(Radial::DelayedTE) && state.cdPolls==2 && quick.worstC2Bytes==7,
        "Pioneer Quick waits for tracking data even when early counters look clean");
    check(runQuick(Radial::Overlap,39) && quick.validSamples==2 && state.cdPolls==2 &&
        quick.worstC2Bytes==3,"Pioneer Quick ignores stale counters from an overlapping final window");
    check(!runQuick(Radial::StartRejected) && state.cdStarts==1 && !state.cdStops &&
        !quick.protocolStarted && !quick.sawInvalidMeasurement && !quick.validSamples &&
        output.find("sample 1/1 at LBA 45")!=std::string::npos &&
        output.find("start rejected (sense 05/24/00)")!=std::string::npos &&
        output.find("drive supplied no field pointer")!=std::string::npos &&
        output.find("CD Check unavailable - UNMEASURED")!=std::string::npos &&
        output.find("stop failed")==std::string::npos,
        "Pioneer Quick 05/24/00 leaves quality unknown without a spurious stop or retry");
    check(quick.NativeUnavailable() && nativeOnly() && directsToMenu7() &&
        output.find("C1/BLER and E22")!=std::string::npos,
        "30: unsupported Quick directs users to menu 7 without probing or running E1");
    check(!runQuick(Radial::StartRejected,38,PioneerCdCheckScanMode::Full) &&
        state.cdStarts==1 && !state.cdStops && !quick.validSamples && !quick.reliable &&
        output.find("05/24/00")!=std::string::npos && output.find("UNMEASURED")!=std::string::npos,
        "Pioneer Full handles BDR-S13U command-field rejection like Quick");
    check(quick.NativeUnavailable() && nativeOnly() && directsToMenu7() &&
        output.find("uncorrectable-byte count")!=std::string::npos,
        "30: unsupported Full explains menu 7 limitations without probing or running E1");
    check(!runQuick(Radial::OpcodeRejected) && state.cdStarts==1 && !state.cdStops &&
        nativeOnly() && directsToMenu7() &&
        output.find("unsupported command opcode")!=std::string::npos,
        "Pioneer unsupported start opcode cannot generate a failed cleanup");
    check(!runQuick(Radial::Ambiguous) && state.cdStarts==3 && state.cdStops==3 &&
        nativeOnly() && !directsToMenu7() &&
        output.find("transport failure")!=std::string::npos && output.find("CD Check unavailable")==std::string::npos,
        "Ambiguous Pioneer transport failures still require paired cleanup before retry");
    check(!runQuick(Radial::LaterRejected,100) && state.cdStarts==2 && state.cdStops==1 &&
        nativeOnly() && !directsToMenu7() &&
        quick.validSamples==1 && quick.worstC2Bytes==9 && !quick.reliable &&
        output.find("Retained 9")!=std::string::npos && output.find("before any valid measurement")==std::string::npos,
        "Rejection on a later sample preserves earlier positive Pioneer evidence");
    check(!runQuick(Radial::StopFailure,38,PioneerCdCheckScanMode::Full) &&
        state.cdStops==1 && !quick.reliable && quick.validSamples==1 &&
        output.find("stop failed")!=std::string::npos,
        "Pioneer Full cannot certify a clean result after a failed stop");
    for (auto scan:{PioneerCdCheckScanMode::Quick,PioneerCdCheckScanMode::Full}) {
        check(!runQuick(Radial::ReadRejected,38,scan) && quick.protocolStarted && quick.resultRejected &&
            !quick.startRejected && quick.NativeUnavailable() && !quick.validSamples && !quick.reliable &&
            state.cdStarts==1 && state.cdReads==1 && state.cdStops==1 && nativeOnly() && directsToMenu7() &&
            output.find("result read rejected (sense 05/20/00)")!=std::string::npos,
            "Unsupported result opcode stops the active window once and directs menu 30 to menu 7");
        check(!runQuick(Radial::ReadFieldRejected,38,scan) && state.cdReads==1 && state.cdStops==1 &&
            nativeOnly() && directsToMenu7() && output.find("05/24/00")!=std::string::npos &&
            output.find("CDB byte 3 (buffer offset)")!=std::string::npos,
            "Current result rejection preserves descriptor field details after stop");
        check(!runQuick(Radial::LaterReadRejected,100,scan) && quick.validSamples==1 &&
            quick.worstC2Bytes==9 && quick.resultRejected && !quick.NativeUnavailable() &&
            state.cdReads==2 && state.cdStops==state.cdStarts && nativeOnly() && !directsToMenu7() &&
            output.find("Retained 9")!=std::string::npos,
            "A later rejected result preserves earlier errors and reports partial coverage");
    }
    check(!runQuick(Radial::ShortRead) && !quick.reliable &&
        output.find("short result (32/64 bytes)")!=std::string::npos,
        "Pioneer Quick cannot grade truncated results as clean");
    check(!runQuick(Radial::Missed) && !quick.validSamples &&
        output.find("expected end frame 232, got 270")!=std::string::npos,
        "Pioneer Quick rejects counters from past the target window");
    check(!runQuick(Radial::LateFailure,100) && quick.validSamples==1 && quick.worstC2Bytes==9 &&
        output.find("sample 2/2 at LBA 107")!=std::string::npos,
        "Pioneer Quick retains partial uncorrectable evidence on a later missed sample");
    check(!runQuick(Radial::StopFailure) && state.cdStarts==1 && !quick.reliable &&
        output.find("stop failed")!=std::string::npos,
        "Pioneer Quick never starts another window after failed cleanup");
    check(!runQuick(Radial::Cancel) && quick.cancelled && !quick.reliable &&
        nativeOnly() && !directsToMenu7() &&
        state.cdStops==1 && state.cdStarts==1 && quick.failureReason=="cancelled",
        "Pioneer Quick cancellation stops the active measurement without another start");
    state={};g_interrupt.SetInterrupted(false);
    check(run(result,output) && result.totalC1==8 && output.find("CD QUALITY SCAN REPORT")!=std::string::npos,
        "The production Q-Check workflow still completes and reports a normal pass");
    check(result.startup.Complete() && result.startup.c1==8 && result.totalC1==8 &&
        output.find("included in the full-pass totals; none are subtracted")!=std::string::npos,
        "Q-Check keeps the complete first two seconds in both startup detail and full-disc totals");
    state={};state.invalidSample=true;state.failStop=true;g_interrupt.SetInterrupted(false);
    check(!run(result,output) && state.stops==2 && state.closes==1 && state.vendorCommandsAfterClose==0,
        "An invalid sample and failed cleanup close the drive once with no later vendor commands");
    check(output.find("CD QUALITY SCAN REPORT")==std::string::npos && result.samples.size()==1,
        "Invalid sample failure retains earlier observations without publishing a completed quality report");
    state={};state.cancelPass=1;state.cancelReadback=3;g_interrupt.SetInterrupted(false);
    check(!run(result,output) && state.stops==1 && !state.active && result.samples.size()==1 &&
        output.find("CD QUALITY SCAN REPORT")==std::string::npos,
        "Cancellation inside the final primary speed readback cannot publish success");
    state={};state.cancelOnStop=true;g_interrupt.SetInterrupted(false);
    check(!run(result,output) && output.find("CD QUALITY SCAN REPORT")==std::string::npos,
        "Cancellation during final cleanup is checked before publishing the result");
    state={};state.primaryC2=true;state.cancelPass=2;state.cancelReadback=3;g_interrupt.SetInterrupted(false);
    check(!run(result,output) && result.totalC2==2 && !result.c2RecheckCompleted && state.stops==2 &&
        output.find("CD QUALITY SCAN REPORT")==std::string::npos,
        "Cancellation inside the final verification readback retains primary C2 and withholds completion");
    state={};state.primaryC2=true;state.failStopPass=2;g_interrupt.SetInterrupted(false);
    check(!run(result,output) && state.closes==1 && state.stops==3 &&
        state.vendorCommandsAfterClose==0 && !result.c2RecheckCompleted && result.totalC2==2,
        "A failed verification stop closes the drive without publishing a clean recheck");
    state={};state.cancelPass=1;state.cancelReadback=3;state.failStop=true;g_interrupt.SetInterrupted(false);
    check(!run(result,output) && state.closes==1 && state.stops==2 && state.vendorCommandsAfterClose==0,
        "Final-readback cancellation combined with cleanup failure still closes safely");
    state={};g_interrupt.SetInterrupted(false);
    check(run(result,output) && result.totalC2==0 && result.totalC1==8 && !result.c2RecheckAttempted,
        "A fresh run clears cancellation, partial observations and verification state");

    state={};state.sectors=151;
    check(run(result,output) && result.samples.back().measuredSectors==1 &&
        output.find("Primary coverage: COMPLETE (151/151")!=std::string::npos &&
        savedLog(result).find("Primary coverage: COMPLETE (151/151")!=std::string::npos,
        "7: PX-891SAF PLUS measured intervals include a one-sector final window");
    state={};state.unknownWidth=true;
    check(run(result,output) && result.totalC1==8 && result.qualityRating=="NOT RATED" &&
        output.find("Primary coverage: UNVERIFIED (75/150")!=std::string::npos &&
        savedLog(result).find("first unverified LBA 75-149")!=std::string::npos,
        "7: a failed head read keeps the Plextor counters without confirming coverage");
    state={};state.missingPoll=2;state.primaryCU=true;
    check(run(result,output) && result.qualityRating=="BAD" && result.totalCU==1 &&
        output.find("Primary coverage: INCOMPLETE")!=std::string::npos,
        "7: primary CU stays critical even when the last measurement is missing");
    state={};state.shiftedC2=true;
    check(run(result,output) && result.totalC2==1 && result.c2RecheckTotal==1 &&
        ClassifyQCheckC2Stability(result)==QCheckC2Stability::DifferentWindows &&
        output.find("IN DIFFERENT WINDOWS")!=std::string::npos &&
        output.find("REPRODUCIBLE")==std::string::npos &&
        savedLog(result).find("IN DIFFERENT WINDOWS")!=std::string::npos,
        "7: C2 moved between adjacent Plextor windows and both observations survive");
    state={};state.shiftedC2=true;state.unknownWidth=true;
    check(run(result,output) && !result.c2RecheckCompleted &&
        output.find("LOCATION MATCH UNVERIFIED")!=std::string::npos &&
        savedLog(result).find("LOCATION MATCH UNVERIFIED")!=std::string::npos,
        "7: a C2 window of unknown duration cannot establish a repeat or a shift");
    state={};state.pioneer=true;state.sectors=225;state.missingPoll=2;state.cdCheckUnsupported=true;
    check(run(result,output) && result.totalC1==8 && result.qualityRating=="NOT RATED" &&
        result.pioneerE22Rating=="NOT RATED" && output.find("first unverified LBA 75-149")!=std::string::npos &&
        savedLog(result).find("Primary coverage: INCOMPLETE (150/225")!=std::string::npos &&
        savedLog(result).find("NOT RATED (incomplete measurement coverage)")!=std::string::npos,
        "7: an internal Pioneer E1 gap withholds the overall grade and identifies the missing LBA range");
    state={};state.pioneer=true;state.missingPoll=1;
    check(run(result,output) && result.qualityRating=="BAD" && HasPioneerCdCheckLoss(result) &&
        savedLog(result).find("first unverified LBA 0-74")!=std::string::npos,
        "7: a missing opening E1 window cannot conceal positive Pioneer CD Check evidence");

    state={};state.primaryC2=true;g_interrupt.SetInterrupted(false);
    check(run(result,output) && result.c2RecheckCompleted && !result.recheckStartupCacheCleared &&
        result.totalC2==2 && result.c2RecheckTotal==0 &&
        ClassifyQCheckC2Stability(result)==QCheckC2Stability::RecheckUnverified,
        "A completed zero recheck on a disc too short for cache eviction retains unverified freshness");
    check(output.find("RECHECK FRESHNESS UNVERIFIED")!=std::string::npos &&
        output.find("verification pass was clean")==std::string::npos &&
        output.find("flagged as intermittent")==std::string::npos,
        "Live Q-Check reporting cannot describe an unverified zero recheck as clean or intermittent");
    auto exported=savedLog(result);
    check(exported.find("Verification Pass:     COMPLETE")!=std::string::npos &&
        exported.find("RECHECK FRESHNESS UNVERIFIED")!=std::string::npos &&
        exported.find("zero counters cannot establish a clean recheck")!=std::string::npos &&
        exported.find("INTERMITTENT READ INSTABILITY")==std::string::npos,
        "The saved report separates completed acquisition from unverified recheck freshness");

    state={};state.primaryC2=true;state.sectors=1500;state.silentRecheck=true;
    check(run(result,output) && result.c2RecheckCompleted && result.recheckStartupCacheCleared &&
        result.totalC2==20 && ClassifyQCheckC2Stability(result)==QCheckC2Stability::RecheckCountersUnverified &&
        output.find("RECHECK COUNTERS UNVERIFIED")!=std::string::npos &&
        output.find("verification pass was clean")==std::string::npos &&
        savedLog(result).find("RECHECK COUNTERS UNVERIFIED")!=std::string::npos,
        "7: a fully covered but silent second pass cannot establish intermittent activity");
    state={};state.primaryC2=true;state.sectors=1500;state.failEviction=true;
    check(run(result,output) && result.c2RecheckCompleted && !result.recheckStartupCacheCleared &&
        ClassifyQCheckC2Stability(result)==QCheckC2Stability::RecheckUnverified,
        "Failed cache-eviction reads cannot establish a clean recheck even with sufficient audio");
    state={};state.primaryC2=true;state.sectors=1500;
    check(run(result,output) && result.c2RecheckCompleted && result.recheckStartupCacheCleared &&
        ClassifyQCheckC2Stability(result)==QCheckC2Stability::Intermittent &&
        output.find("flagged as intermittent")!=std::string::npos &&
        savedLog(result).find("INTERMITTENT READ INSTABILITY")!=std::string::npos,
        "Full coverage with successful cache eviction still classifies a zero recheck as intermittent");

    state={};state.primaryC2=true;state.recheckC2=true;
    check(run(result,output) && !result.recheckStartupCacheCleared && result.c2RecheckTotal==2 &&
        ClassifyQCheckC2Stability(result)==QCheckC2Stability::Reproducible &&
        savedLog(result).find("REPRODUCIBLE C2 ACTIVITY")!=std::string::npos,
        "Positive C2 on an unverified-cache recheck remains observed evidence in the saved report");
    state={};state.primaryC2=true;state.recheckC2=true;state.recheckCU=true;
    check(run(result,output) && !result.recheckStartupCacheCleared && result.c2RecheckTotalCU==2 &&
        ClassifyQCheckC2Stability(result)==QCheckC2Stability::Unrecoverable &&
        output.find("Verification pass ESCALATED")!=std::string::npos &&
        savedLog(result).find("UNRECOVERABLE ACTIVITY ON VERIFICATION PASS")!=std::string::npos,
        "Positive CU keeps highest severity regardless of cache confidence");
    state={};state.pioneer=true;g_interrupt.SetInterrupted(false);
    check(run(result,output) && !result.pioneerCdCheckRun && result.pioneerCdCheckPartial &&
        result.pioneerCdCheckC2Bytes==9 && result.qualityRating=="BAD",
        "7: valid Pioneer uncorrectable bytes survive a later transport failure");
    exported=savedLog(result);
    check(output.find("DATA LOSS DETECTED")!=std::string::npos && output.find("partial scan")!=std::string::npos &&
        exported.find("# Quality Rating:        BAD")!=std::string::npos &&
        exported.find("9 bytes (worst window)")!=std::string::npos && exported.find("partial scan")!=std::string::npos,
        "7: live and saved reports retain partial data loss and disclose incomplete coverage");
    state={};state.pioneer=true;state.cdCheckErrors=0;
    check(run(result,output) && result.pioneerCdCheckPartial && !HasPioneerCdCheckLoss(result) &&
        output.find("INCOMPLETE - no uncorrectable data")!=std::string::npos &&
        output.find("CU Assessment: GOOD")==std::string::npos &&
        savedLog(result).find("remaining coverage unknown")!=std::string::npos,
        "7: a partial zero cross-check never establishes a clean uncorrectable result");
    state={};state.pioneer=true;state.cdCheckErrors=0;state.cdCheckComplete=true;
    check(run(result,output) && result.pioneerCdCheckRun && !result.pioneerCdCheckPartial &&
        result.pioneerCdCheckC2Bytes==0 && output.find("CU Assessment: GOOD")!=std::string::npos,
        "7: a subsequent completed clean cross-check clears earlier partial evidence");
    state={};state.pioneer=true;state.cancelCdCheck=true;
    check(!run(result,output) && HasPioneerCdCheckLoss(result) && !result.pioneerCdCheckRun &&
        output.find("CD QUALITY SCAN REPORT")==std::string::npos,
        "7: cancellation retains already observed Pioneer errors without publishing completion");
    g_interrupt.SetInterrupted(false);
    state={};state.pioneer=true;state.cdCheckUnsupported=true;
    check(run(result,output) && !result.pioneerCdCheckRun && !result.pioneerCdCheckPartial &&
        result.pioneerCdCheckC2Bytes==0 && !HasPioneerCdCheckLoss(result),
        "7: unsupported CD Check does not reuse positive evidence from an earlier run");
    check(state.pioneerProbes==1 && state.pass==1 && result.totalC1==8 && !result.cuMeasured &&
        output.find("05/24/00")!=std::string::npos && !directsToMenu7() &&
        savedLog(result).find("NO - Pioneer vendor scan reports C1/E22 only")!=std::string::npos,
        "7: E1 still runs once and reports its measurements without pointing back to menu 7");

    auto runRot=[&](DiscRotAnalysis& rot) {
        OpticalDrive drive;drive.Open(L'D');
        std::ostringstream log;auto* original=std::cout.rdbuf(log.rdbuf());
        bool success=false;
        state.rot=true;
        try {success=drive.RunDiscRotScan(disc,rot,10);}
        catch (...) {std::cout.rdbuf(original);throw;}
        std::cout.rdbuf(original);output=log.str();return success;
    };
    DiscRotAnalysis rot;
    const auto originalDisc=disc;
    disc.tracks.front().endLBA=99;
    TrackInfo data;data.trackNumber=2;data.isAudio=false;data.startLBA=data.pregapLBA=100;data.endLBA=249;
    TrackInfo last;last.trackNumber=3;last.startLBA=last.pregapLBA=250;last.endLBA=349;
    disc.tracks.push_back(data);disc.tracks.push_back(last);disc.leadOutLBA=350;
    state={};state.mixed=true;state.primaryC2=true;
    check(run(result,output) && state.sessions==DiscRot::AudioRanges{{0,99},{250,349},{0,99},{250,349}} &&
        state.stops==4 && result.totalSectors==200 && result.c2RecheckCompleted &&
        result.samples.size()==4 && result.samples[1].measuredSectors==25 && result.samples[2].lba==250 &&
        output.find("Primary coverage: COMPLETE (200/200")!=std::string::npos &&
        savedLog(result).find("Verification coverage: COMPLETE (200/200")!=std::string::npos,
        "7: Plextor primary and verification passes stop before data and resume at the next audio LBA");
    state={};state.mixed=state.pioneer=state.cdCheckUnsupported=true;state.missingPoll=2;
    check(run(result,output) && state.stops==2 && result.qualityRating=="NOT RATED" &&
        output.find("first unverified LBA 75-99")!=std::string::npos &&
        savedLog(result).find("150/200 sectors confirmed")!=std::string::npos,
        "7: Pioneer gaps in two audio ranges exclude the intervening data track");
    state={};state.mixed=true;state.failStopPass=1;
    check(!run(result,output) && state.pass==1 && state.closes==1 && !state.vendorCommandsAfterClose,
        "7: failed cleanup at a data boundary prevents any further vendor commands");
    state={};state.mixed=true;
    check(runRot(rot) && rot.qualityScanComplete && rot.c1RequestedSectors==200 &&
        state.sessions==DiscRot::AudioRanges{{0,99},{250,349}} && state.stops==2 &&
        savedLog(rot).find("Phase 0 coverage: COMPLETE (200/200")!=std::string::npos,
        "10: Disc Rot excludes the intervening data track from hardware reads and coverage");
    disc=originalDisc;
    state={};state.pioneer=true;state.rejectE1=true;
    check(runRot(rot) && state.liteOnProbes==0 && !rot.qualityCountersRecorded &&
        DiscRot::HasConfirmedFailure(rot) && rot.pioneerCdCheckPartial,
        "10: an inconclusive Pioneer E1 probe cannot suppress independent native CD Check evidence");
    state={};state.missingPoll=2;state.primaryCU=true;
    check(runRot(rot) && !rot.qualityScanComplete && !rot.c1.RateAvailable() &&
        rot.qualityCUCount==1 && DiscRot::HasConfirmedFailure(rot) && !rot.history.comparable &&
        output.find("first unverified LBA 75-149")!=std::string::npos &&
        savedLog(rot).find("Phase 0 coverage: INCOMPLETE (75/150")!=std::string::npos,
        "10: Plextor CU survives an incomplete pass without a C1 grade or comparable history");
    state={};state.unknownWidth=true;
    check(runRot(rot) && !rot.qualityScanComplete && rot.c1.total==8 && !rot.c1.RateAvailable() &&
        DiscRot::QualityPhaseLimited(rot) &&
        savedLog(rot).find("Phase 0 coverage: UNVERIFIED (75/150")!=std::string::npos,
        "10: a failed Plextor head read keeps raw counts without claiming full coverage");
    state={};state.failVendorStart=true;
    check(runRot(rot) && state.stops==1 && rot.totalRereadTests>0 &&
        !rot.qualityCountersRecorded && DiscRot::QualityPhaseLimited(rot) &&
        !rot.history.comparable && savedLog(rot).find("no usable samples")!=std::string::npos,
        "10: a failed vendor start is disclosed while independent audio checks continue");
    state={};state.pioneer=true;state.primaryC2=true;state.missingPoll=1;state.cdCheckUnsupported=true;
    check(runRot(rot) && !rot.qualityScanComplete && !rot.c1.RateAvailable() &&
        rot.pioneerE22Total==1 && rot.pioneerE22Rating=="NOT RATED" &&
        rot.qualityC2Count==0 && !rot.qualityCuMeasured && !DiscRot::HasConfirmedFailure(rot) &&
        output.find("first unverified LBA 0-74")!=std::string::npos &&
        savedLog(rot).find("Pioneer E22:          1 total")!=std::string::npos,
        "10: a Pioneer gap retains E22 as an unrated diagnostic without inventing C2 or CU");
    state={};state.pioneer=true;
    check(runRot(rot) && rot.pioneerCdCheckPartial && !rot.pioneerCdCheckRun &&
        rot.pioneerCdCheckC2Bytes==9 && rot.rotRiskLevel=="HIGH" && DiscRot::HasConfirmedFailure(rot),
        "10: the production Disc Rot workflow retains and escalates partial Pioneer loss");
    check(output.find("DATA LOSS DETECTED")!=std::string::npos &&
        savedLog(rot).find("C2 uncorr=9 bytes")!=std::string::npos &&
        savedLog(rot).find("partial scan")!=std::string::npos,
        "10: partial Pioneer bytes and incomplete coverage survive live and saved reports");
    ComprehensiveScanResult composite;composite.rot=rot;
    ComprehensiveQuality::Finalize(composite);
    check(composite.overallRating=="F", "Partial Disc Rot loss overrides an incomplete composite assessment");
    state={};state.pioneer=true;state.cdCheckErrors=0;
    check(runRot(rot) && rot.pioneerCdCheckPartial && !DiscRot::HasConfirmedFailure(rot) &&
        DiscRot::HasLimitedReadConfidence(rot) && rot.rotRiskLevel=="NONE" &&
        savedLog(rot).find("remaining coverage unknown")!=std::string::npos,
        "10: fresh partial zero observations clear earlier loss but remain incomplete");

    state={};state.noC2=true;
    check(runRot(rot) && rot.c2Unavailable && rot.totalRereadTests>0 && rot.rawQMissing>0 &&
        !rot.rawQErrors && DiscRot::HasLimitedReadConfidence(rot),
        "10: drives without C2 still run audio consistency checks with limited confidence");

    disc.leadOutLBA=1500;disc.tracks.front().endLBA=1499;
    state={};state.floorDrive=true;
    check(runRot(rot) && !state.probes && rot.persistent==1 && rot.recurringC2==1 &&
        !rot.followUpLimited && rot.history.method.find("Plextor D8 C2")!=std::string::npos &&
        rot.followUpSpeeds.find("10x/10x 16x/16x 24x/24x")!=std::string::npos &&
        savedLog(rot).find("Recurring issues by sector")!=std::string::npos,
        "10: production confirmation steps above the drive floor and keeps the detected D8 transport");
    auto runBalance=[&](std::string& report) {
        OpticalDrive drive;drive.Open(L'D');int score=0;
        std::ostringstream log;auto* original=std::cout.rdbuf(log.rdbuf());
        bool success=false;
        try {success=drive.CheckDiscBalance(disc,score,&report);}
        catch (...) {std::cout.rdbuf(original);throw;}
        std::cout.rdbuf(original);output=log.str();return success;
    };
    std::string balanceReport;
    state={};state.balance=true;state.lostC2=true;
    check(!runBalance(balanceReport) && state.balanceReads==0 && !state.probes &&
        output.find("requires READ CD C2")!=std::string::npos,
        "26: a negative capability probe prevents stale C2 attempts on a drive without vendor scanning");
    state={};state.balance=true;state.failBalanceRepeats=true;
    check(runBalance(balanceReport) && state.balanceReads>930 && state.probes==1 &&
        balanceReport.find("Failed read attempts: 300")!=std::string::npos &&
        balanceReport.find("Suggested rip setting: NOT ESTABLISHED - failed read attempts")!=std::string::npos &&
        balanceReport.find("Suggested rip setting: request")==std::string::npos,
        "26: one failed repeat at every sample survives production aggregation and blocks extraction advice");
    check(balanceReport.find("READ CD C2 observed")==std::string::npos &&
        output.find("Failed read attempts: 300")!=std::string::npos,
        "26: failed-transfer C2 buffers are excluded while failure counts reach both reports");
    state={};state.balance=true;state.failBalanceRetest=true;
    check(runBalance(balanceReport) && balanceReport.find("Failed read attempts: 30")!=std::string::npos &&
        balanceReport.find("Suggested rip setting: NOT ESTABLISHED - failed read attempts")!=std::string::npos,
        "26: final timing re-test failures also survive a successful initial sweep");
    state={};state.balance=true;state.failEviction=true;
    check(!runBalance(balanceReport) && state.balanceReads==900 &&
        balanceReport.find("balance score unavailable")!=std::string::npos &&
        balanceReport.find("Cache eviction unconfirmed: 900")!=std::string::npos,
        "26: failed cache preparation preserves evidence and withholds a balance grade");
    disc.leadOutLBA=3000;disc.tracks.front().endLBA=2999;
    state={};state.balance=state.hardwareBalance=true;state.sectors=3000;
    state.primaryCU=true;state.missingPoll=12;
    check(runBalance(balanceReport) && state.pass==6 && state.stops==6 &&
        output.find("1800/1875")!=std::string::npos &&
        output.find("Measurement confidence: LIMITED")!=std::string::npos &&
        balanceReport.find("Hardware confidence: LIMITED")!=std::string::npos &&
        balanceReport.find("Hardware coverage: INCOMPLETE (1800/1875")!=std::string::npos &&
        balanceReport.find("Hardware coverage: COMPLETE (1875/1875")!=std::string::npos &&
        balanceReport.find("Hardware CU observed: 1")!=std::string::npos,
        "26: a missing Plextor target sample keeps startup CU and permits later independent passes");
    state={};state.balance=state.hardwareBalance=state.pioneer=true;state.sectors=3000;
    state.primaryC2=true;state.missingPoll=10;state.radial=Radial::StartRejected;
    check(runBalance(balanceReport) && state.pass==6 && state.stops==6 &&
        balanceReport.find("Hardware coverage: INCOMPLETE (1800/1875")!=std::string::npos &&
        balanceReport.find("E22 observed total: 15")!=std::string::npos &&
        output.find("Measurement confidence: HIGH")==std::string::npos &&
        balanceReport.find("Suggested rip setting: request")==std::string::npos &&
        balanceReport.find("Hardware CU observed")==std::string::npos &&
        balanceReport.find("hardware C2 observed in an unrated pass")==std::string::npos,
        "26: missing Pioneer startup coverage withholds the target grade and retains E22 separately");
    return failures==0?0:1;
}
