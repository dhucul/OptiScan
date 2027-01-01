#define NOMINMAX
#include "../OpticalDrive.h"
#include "../PioneerVendor.h"
#include "../InterruptHandler.h"
#include "../DiscRotQuality.h"
#include "../QuickC2Report.h"
#include "../ComprehensiveQuality.h"
#include "../ConsoleColor.h"
#include "../BalanceMeasurements.h"
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <filesystem>
#include <fstream>
#include <type_traits>

#ifdef OPTISCAN_SIMULATED_BALANCE
// Drive latencies must be independent of scheduler load. Otherwise timing
// fallback can randomly exclude a speed and change the expected report.
static std::chrono::steady_clock::time_point balanceTime{};
std::chrono::steady_clock::time_point Diagnostics::BalanceClock::now() {return balanceTime;}
void Diagnostics::BalanceClock::Wait(DWORD ms) {balanceTime+=std::chrono::milliseconds(ms);}
#endif

namespace {
enum class Radial { Off, Good, Warming, StartRejected, OpcodeRejected, LaterRejected, Ambiguous, ReadRejected, ShortRead,
    DelayedTE, Overlap, Missed, LateFailure, StopFailure, Cancel, Early, LateByOne, NeverReady,
    DeferredStart, DeferredRead, DeferredReady, ReadFieldRejected, LaterReadRejected,
    MediumError, LaterMediumError, MediaChange };
enum class QuickReply { None, Quiet, Media, Hardware, Short, Recovered, Retry, Conflict, Replaced, Change, Cancel, Swap, LateFailure };
std::filesystem::path c2ProfileFolder;
struct DriveState {
    QuickReply quick=QuickReply::None;
    std::vector<DWORD> quickReads,quickProbes;
    bool failFirstProbe=false;
    size_t failValidationAt=0;
    bool conflictingValidation=false;
    C2Mode quickMode=C2Mode::ErrorBlock;
    enum class Validation { Clean, Match, Ambiguous, Miss, Change, Cancel, Fallback } validation=Validation::Clean;
    std::vector<DWORD> validationReads;
    std::string serial,firmware="1.00";
    bool variableSpeed=false,formatFallback=false;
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
    bool unknownWidth=false, primaryCU=false, boundedFailure=false;
    bool balanceC2=false, extremeRecheck=false, swapOnRecheck=false, failRecheckReset=false;
    int silentPass=0;
    std::vector<DWORD> c2Locations;
    int c2PerWindow=1;
    DiscRot::AudioRanges recheckCacheReads;
    bool missingTarget=false;
    int missingPoll=0;
    bool silentRecheck=false, rejectE1=false, mixed=false;
    int liteOnProbes=0;
    DiscRot::AudioRanges sessions;
    bool hardwareBalance=false, failVendorStart=false;
    DWORD scanFirst=0,scanLast=0;
    bool pioneer=false, cdCheckComplete=false, cdCheckUnsupported=false, cancelCdCheck=false, failCdStop=false;
    bool failCdRestore=false, rawMediumError=false;
    int cdPolls=0, cdCheckErrors=9;
    DWORD generation=7;
    bool noGeneration=false, swapDuringPioneerPoll=false, swapReported=false;
    bool repeatCu=false, cancelCu=false;
    bool rejectTarget=false, swap=false, swapOnUnlock=false, cdConflict=false, cdGap=false, cdLate=false;
    bool c1Spike=false, fasterRecheck=false, tenC2=false, resetOnVerification=false;
    bool rot=false, noC2=false, balance=false, failBalanceRepeats=false, failBalanceRetest=false;
    bool oneBadPass=false, confirmationFaults=false, oneTargetFault=false, warmupDissent=false, recoveredDissent=false;
    bool slowBalanceRepeats=false;
    bool radialTimes=false,localRates=false,allCav=false,rateJump=false,edgeDrops=false,edgeMismatch=false;
    DWORD lastTarget=MAXDWORD;
    bool probeMovesHead=false,initialInnerRate=false;
    WORD outer16=0;
    double velocity=1.2;
    // Independent drive model. Do not generate the observations with
    // the same radius function that is being tested.
    double RadiusFraction(DWORD at) const {
        const double k=1.6*velocity/(75*3.141592653589793);
        return std::sqrt((625+k*at)/(625+k*(sectors-1)));
    }
    int failWholePass=0;
    int balanceReads=0, probes=0, retestWarmups=0, retestTimed=0;
    int metadataQueries=0, firstProbeSpeed=0, firstProbePolls=0, audioReads=0;
    DWORD c2ProbeLBA=MAXDWORD;
    int spikeRequest=0, spikePass=1, spikePoll=1;
    WORD spikeKB=41*CD_SPEED_1X;
    bool spikeDuringHardware=false, performancePreset=false, spikeDuringCdCheck=false;
    int spinDowns=0;
    int lostStartupPoll=0, cancelStartupPoll=0, forcedStartupSpeed=0;
    std::vector<int> speedCommands;
    int rejectedSpeed=0,missingSpeed=0,driftSpeed=0,requested=0,speedPolls=0;
    bool missingTopSpeed=false;
    bool plextorFloor=false, audioRateReadback=false, lowerHardwareOnly=false;
    bool unknownBuffer=false, hardwareClamp=false, vendorShift=false;
    bool firstPassUnprepared=false, highFloor=false, settling=false;
    bool fingerprintConflict=false, fingerprintFailure=false;
    bool radialShift=false, bridgeSpeed=false, roundedPair=false, failedReset=false;
    bool mmcRetry=false, pioneerQuiet=false;
    int changeAfter=0, readsAtChange=0;
    WORD finalHardwareKB=0;
    bool overlapHardware=false, recoveryDuringEviction=false, edgeCacheError=false;
    bool overlapSpeeds=false, pointerBeforeStop=false, widerOnly=false, primaryCap=false;
    bool uniformPoorC1=false, maskReadErrors=false;
    bool recoveredFingerprint=false, changeAtProbe=false, changeAtMetadata=false, changeAtSpeed=false;
    bool probeCu=false, probeMedium=false, probePointers=false, spread=false, justAbove16=false;
    int bufferKB=1;
    std::map<int,int> balanceReadsByRequest;
    std::map<int,int> requests;
    std::map<int,std::vector<DWORD>> primaryReads;
    bool lostC2=false, floorDrive=false;
} state;
[[noreturn]] void Unexpected() {throw std::runtime_error("Unexpected hardware command in Q-Check test");}
}
// Transport doubles never open a physical device. The actual Q-Check workflow
// and reporting code run against a deterministic audio disc.
bool ScsiDrive::Open(wchar_t) {++m_openSession;m_handle=reinterpret_cast<HANDLE>(1);return true;}
void ScsiDrive::Close() {if(IsOpen())++state.closes;m_handle=INVALID_HANDLE_VALUE;state.active=false;}
bool ScsiDrive::PreventMediumRemoval(bool lock) {
    if (!lock && state.swapOnUnlock) ++state.generation;
    return true;
}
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
bool ScsiDrive::ReadSectorsAudioOnly(DWORD at,DWORD count,BYTE* audio,C2ReadTrace*) {
    return ReadSectorsAudioOnly(at,count,audio);
}
bool ScsiDrive::ReadSectorsAudioOnly(DWORD at,DWORD count,BYTE*) {
    if (!state.c2Locations.empty() && state.pass)
        state.recheckCacheReads.emplace_back(at,at+count-1);
    if (state.edgeCacheError && state.requested==32 && at==325438) {
        m_balanceReads->Failure(m_balanceReads->audioPhase,at,3,0x11,5);
        state.edgeCacheError=false;
        return false;
    }
    if (state.recoveryDuringEviction) {
        m_balanceReads->Failure(m_balanceReads->audioPhase,at,3,0x11,0);
        state.recoveryDuringEviction=false;
    }
    if(state.firstPassUnprepared && state.requested==4 && state.requests[4]==1) return false;
    if(state.active)Unexpected();return !state.failEviction;
}
bool ScsiDrive::ReadSector(DWORD at,BYTE*,BYTE*) {
    if (!state.rot || state.active) Unexpected();
    const bool medium=state.rawMediumError && at==0;
    m_lastReadSenseKey=medium ? 3 : 5;
    m_lastReadASC=medium ? 0x11 : 0x24;
    m_lastReadASCQ=0;
    return false;
}
bool ScsiDrive::ReadSectorAudioOnly(DWORD at,BYTE* audio,C2ReadTrace* trace) {
    if (state.allCav) state.lastTarget=at;
#ifdef OPTISCAN_SIMULATED_BALANCE
    if (state.balance && trace)
        balanceTime+=std::chrono::microseconds(64000/(std::max)(1,int(m_currentSpeed/CD_SPEED_1X)));
#endif
    if (state.balance) ++state.audioReads;
    if (state.active) Unexpected();
    if (state.fingerprintFailure && state.audioReads==2) return false;
    if (state.recoveredFingerprint && state.audioReads==2)
        m_balanceReads->Failure(BalanceProbeEvidence::Phase::Fingerprint,125,3,0x11,0);
    std::memset(audio,state.fingerprintConflict && state.audioReads==2 ? 1 : 0,AUDIO_SECTOR_SIZE);return true;
}
bool ScsiDrive::ReadSectorWithC2Ex(DWORD lba,BYTE* audio,BYTE*,int& c2,BYTE* bitmap,
    const C2ReadOptions& options,BYTE*,BYTE*,BYTE*,int*,int*) {
    if (state.quick!=QuickReply::None) {
        if (!options.trace || options.countBytes || options.multiPass || options.defeatCache || !m_balanceReads)
            Unexpected();
        auto& trace=*options.trace;
        const BYTE flags=m_c2Mode==C2Mode::ErrorPointers ? 0xfc : m_c2Mode==C2Mode::PlextorD8 ? 2 : 0xfa;
        if (bitmap) {
            using Validation=DriveState::Validation;
            state.validationReads.push_back(lba);
            if (state.validationReads.size()==state.failValidationAt) {
                if (state.conflictingValidation) {
                    trace.Record({flags,true,0,0,0,0,1});
                    return true;
                }
                trace.Record({flags,false,3,0x11,0});
                return false;
            }
            const auto test=state.validation;
            const bool first=state.validationReads.size()==1;
            if (test==Validation::Cancel) g_interrupt.SetInterrupted(true);
            if (test==Validation::Change) ++state.generation;
            c2=first && (test==Validation::Match || test==Validation::Ambiguous || test==Validation::Fallback);
            if (c2) bitmap[0]=0x80;
            if (first && test!=Validation::Ambiguous && (c2 || test==Validation::Miss)) audio[0]=42;
            if (test==Validation::Fallback) trace.Record({0xfc,false,5,0x24,0});
            trace.Record({flags,true,0,0,0,c2});
            return true;
        }
        state.quickReads.push_back(lba);
        c2=std::find(state.c2Locations.begin(),state.c2Locations.end(),lba)!=state.c2Locations.end()
            ? state.c2PerWindow : 0;
        if (lba==state.sectors-1) {
            if (state.quick==QuickReply::Cancel) g_interrupt.SetInterrupted(true);
            if (state.quick==QuickReply::Swap) ++state.generation;
            if (state.quick==QuickReply::LateFailure) {
                trace.Record({0xfa,false,3,0x11,0});return false;
            }
        }
        if (lba==5) {
            switch (state.quick) {
            case QuickReply::Media: trace.Record({0xfa,false,3,0x11,0});return false;
            case QuickReply::Hardware: trace.Record({0xfa,false,4,0x44,0});return false;
            case QuickReply::Short: {
                C2ReadTrace::Command cmd{0xfa,false,0,0,0};
                cmd.shortTransfer=true;trace.Record(cmd);return false;
            }
            case QuickReply::Retry: trace.Record({0xfc,false,3,0x11,0});break;
            case QuickReply::Recovered: trace.Record({0xfa,true,1,0,0,c2});return true;
            case QuickReply::Conflict: trace.Record({0x02,true,0,0,0,0,1});return true;
            case QuickReply::Replaced:
                trace.Record({0xfc,true,0,0,0,8});
                trace.Record({0x14,true,0,0,0,0});
                return true;
            case QuickReply::Change:
                m_balanceReads->Failure(BalanceProbeEvidence::Phase::Sweep,lba,6,0x28,0);
                return false;
            default: break;
            }
        }
        if (state.formatFallback && lba==5) {
            trace.Record({0xfc,false,5,0x24,0});
            trace.Record({0xfa,true,0,0,0,c2});
        } else trace.Record({flags,true,0,0,0,c2});
        return true;
    }
    if (state.balance) {
        if (!options.trace) Unexpected();
        if (state.mmcRetry || (state.recoveredDissent && state.requested==4 && state.requests[4]==1 && lba==0)) {
            options.trace->Record({0xfc,false,3,0x11,0});
            options.trace->Record({0xfa,true,0,0,0});
        }
        return ReadSectorWithC2(lba,audio,nullptr,c2);
    }
    c2=state.floorDrive && lba==771 ? 2 : 0;return ReadSectorAudioOnly(lba,audio);
}
bool ScsiDrive::ReadSectorWithC2(DWORD lba,BYTE* audio,BYTE*,int& c2) {
    if (!state.balance) Unexpected();
    state.lastTarget=lba;
    ++state.balanceReads;
    ++state.balanceReadsByRequest[state.requested];
    if (state.requests[state.requested]==1) state.primaryReads[state.requested].push_back(lba);
    const bool primary=state.requests[state.requested]==1;
    const bool retest=state.requested==4 && state.requests[4]==2;
    // New passes begin after two polls. Startup has additional probe checks.
    const bool warmup=state.speedPolls==2;
    if (retest) ++(warmup ? state.retestWarmups : state.retestTimed);
    if (state.oneTargetFault && primary && state.requested==24 && lba==297446) {
        state.oneTargetFault=false;
        return false;
    }
    const bool failed=(primary && state.failWholePass==state.requested) ||
        (state.confirmationFaults && !primary && state.requested==24 && lba==13447) ||
        ((state.failBalanceRepeats || (state.oneBadPass && state.requested==4)) && primary && !warmup &&
        (state.balanceReadsByRequest[state.requested]-(state.requested==4 ? 1 : 2))%3==0) ||
        (state.failBalanceRetest && retest);
    c2=failed ? 999 : 0; // A failed transfer's buffer is deliberately invalid.
    if (state.pointerBeforeStop && state.requested==4 &&
        ((state.spikePass==1 && state.balanceReads==1) ||
         (state.spikePass>1 && state.requests[4]==state.spikePass && warmup))) c2=7;
    if ((state.primaryCap || state.maskReadErrors) && state.requested==16) c2=100;
    if (state.changeAfter && state.requested==4 && state.requests[4]==state.spikePass) {
        const int n=++state.readsAtChange;
        if (n==1 || n==4) c2=1;
        if (n>state.changeAfter) {
            m_balanceReads->Failure(BalanceProbeEvidence::Phase::Sweep,lba,6,0x28,0);
            return false;
        }
    }
#ifdef OPTISCAN_SIMULATED_BALANCE
    const bool slow=state.slowBalanceRepeats && primary && state.requested==16 &&
        !warmup && state.balanceReadsByRequest[16]%2==0;
    const int x=(std::max)(1,int(m_currentSpeed/CD_SPEED_1X));
    if (state.radialTimes) {
        const double fraction=state.RadiusFraction(lba);
        const double shape=state.allCav || x>=16 ? 1.0/fraction : x==8 ? fraction : 1.0;
        const auto ticks=std::llround((slow ? 1280000 : 640000)*shape/x);
        balanceTime+=std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(100*ticks));
    } else balanceTime+=std::chrono::microseconds((slow ? 128000 : 64000)/x);
#else
    Sleep(1);
#endif
    if (failed || !ReadSectorAudioOnly(lba,audio)) return false;
    if (primary && ((state.warmupDissent && state.requested==24 && warmup) ||
        (state.recoveredDissent && state.requested==4 && lba==0))) audio[1]^=1;
    if (state.edgeMismatch && primary && state.requested==24 && lba==297446) {
        audio[0]^=1;
        state.edgeMismatch=false;
    }
    return true;
}
bool ScsiDrive::CheckC2Support() {
    if (state.balance) Unexpected();
    return CheckC2SupportAt(0,false);
}
bool ScsiDrive::CheckC2SupportAt(DWORD at,bool balance,BalanceProbeEvidence* evidence) {
    if (evidence) {
        evidence->lba=at;
        if (state.probeMedium) {evidence->mediumErrors=1;evidence->asc=0x11;}
        if (state.changeAtProbe) evidence->Failure(BalanceProbeEvidence::Phase::C2,at,6,0x28,0);
        if (state.probePointers) evidence->pointers=evidence->blocks=1;
    }
    if (state.quick!=QuickReply::None) {
        if (!balance || !evidence) Unexpected();
        state.quickProbes.push_back(at);
        if (state.failFirstProbe && state.quickProbes.size()==1) {
            evidence->Failure(BalanceProbeEvidence::Phase::C2,at,3,0x11,0);
            return false;
        }
        m_c2Mode=state.quickMode;
        return true;
    }
    if (state.balance!=balance) Unexpected();
    state.c2ProbeLBA=at;
    if (state.allCav) state.lastTarget=at;
    ++state.probes;
    if (state.lostC2) return false; // A previous mode must not outlive a negative probe.
    m_c2Mode=state.noC2 ? C2Mode::NotSupported : C2Mode::ErrorPointers;
    return !state.noC2;
}
std::wstring GetDriveCharacterizationProfilePath() {
    if (c2ProfileFolder.empty()) Unexpected();
    return (c2ProfileFolder/L"drive_profiles.tsv").wstring();
}
bool ScsiDrive::ReadDriveMetadata(DriveCapabilities& caps) {
    if (state.quick!=QuickReply::None) {
        caps.vendor="TEST";caps.model="MMC";caps.firmware=state.firmware;caps.serialNumber=state.serial;
        return true;
    }
    if (!state.balance || state.requested || state.pioneerProbes || state.liteOnProbes) Unexpected();
    if (state.changeAtMetadata) m_balanceReads->mediumChanged=true;
    ++state.metadataQueries;
    caps.bufferSizeKB=state.unknownBuffer ? 0 : state.bufferKB;
    if (state.lostC2) m_c2Mode=C2Mode::ErrorPointers;
    return true;
}
bool ScsiDrive::DetectCapabilities(DriveCapabilities& caps) {
    if (state.balance) Unexpected(); // Full capability discovery would sweep up to 52x.
    caps.bufferSizeKB=state.unknownBuffer ? 0 : state.bufferKB;
    if (state.floorDrive) {
        caps.activeCDReadProbesPerformed=true;
        caps.supportsC2ErrorReporting=state.floorDrive;
        m_c2Mode=state.floorDrive ? C2Mode::PlextorD8 : C2Mode::NotSupported;
        caps.supportedReadSpeeds={10*CD_SPEED_1X,10*CD_SPEED_1X,16*CD_SPEED_1X,24*CD_SPEED_1X};
    }
    return true;
}
bool ScsiDrive::SpinDown() {++state.spinDowns;return true;}
bool OpticalDrive::DetectDriveCapabilities(DriveCapabilities& caps) {return m_drive.DetectCapabilities(caps);}
bool OpticalDrive::DefeatDriveCache(DWORD,DWORD) {return true;}
bool ScsiDrive::IsPioneer() {return state.pioneer;}
bool ScsiDrive::GetDriveInfo(std::string& vendor,std::string& model) {
    vendor=state.pioneer?"PIONEER":"TEST";
    model=state.pioneer?"BDR-TEST":"MMC";
    return true;
}
bool ScsiDrive::SupportsQCheck(DWORD,DWORD) {return false;}
std::optional<MediaIdentity> ScsiDrive::ReadMediaIdentity() const {
    if (state.noGeneration) return std::nullopt;
    return MediaIdentity{1,state.generation};
}
bool ScsiDrive::TestUnitReady() {return IsOpen();}
bool ScsiDrive::SupportsPioneerScan(const DiscRot::AudioRanges& ranges) {
    if(state.mixed && ranges!=DiscRot::AudioRanges{{0,149}} && ranges!=DiscRot::AudioRanges{{0,99},{250,349}}) Unexpected();
    if (state.balance && !state.pioneerProbes) {
        state.firstProbeSpeed=state.requested;
        state.firstProbePolls=state.speedPolls;
    }
    ++state.pioneerProbes;
    return state.pioneer && !state.rejectE1;
}
bool ScsiDrive::SupportsLiteOnScan(DWORD first,DWORD last,BalanceProbeEvidence* evidence,const std::function<bool()>&) {
    if (state.probeCu && evidence) evidence->liteOnCu=2;
    if(state.mixed && (first!=0 || (last!=99 && last!=149)))Unexpected();
    ++state.liteOnProbes;
    if (state.probeMovesHead) state.lastTarget=first+224;
    m_liteonScanMethod=LiteOnScanMethod::MeasuredIntervals;
    return (!state.balance || state.hardwareBalance) && (!state.noC2 || state.widerOnly) && !state.floorDrive;
}
void ScsiDrive::SetSpeed(int multiplier,int) {
    if (!IsOpen()) return;
    if (state.active) Unexpected();
    if (state.balance) state.speedCommands.push_back(multiplier);
    if ((state.floorDrive || state.plextorFloor) && multiplier>0) multiplier=(std::max)(10,multiplier);
    if (state.highFloor && multiplier>0) multiplier=(std::max)(20,multiplier);
    m_currentSpeed=multiplier<=0 ? CD_SPEED_MAX : static_cast<WORD>(multiplier*CD_SPEED_1X);
}
bool ScsiDrive::RequestSpeed(int multiplier,int writeMultiplier) {
    if (state.active) Unexpected();
    if (!state.balance) {
        if (state.rejectTarget) return false;
        SetSpeed(multiplier);
        return true;
    }
    state.requested=multiplier;
    state.lastTarget=MAXDWORD;
    ++state.requests[multiplier];
    state.speedPolls=0;
    if (multiplier==state.rejectedSpeed) return false;
    if (state.hardwareClamp && state.pass && multiplier==24) multiplier=16;
    SetSpeed(multiplier,writeMultiplier);
    return true;
}
bool ScsiDrive::GetActualSpeed(WORD& read,WORD& write) {
    if (state.quick!=QuickReply::None) {
        read=state.variableSpeed ? (m_currentSpeed==CD_SPEED_MAX ? WORD(24*CD_SPEED_1X) : m_currentSpeed) : WORD(10*CD_SPEED_1X);
        write=0;return true;
    }
    if (state.balance && state.requested>0) {
        ++state.speedPolls;
        if (state.extremeRecheck && state.pass==2 && state.active) {read=8000;write=0;return true;}
        if (state.changeAtSpeed && state.requested==8) m_balanceReads->mediumChanged=true;
        if (state.justAbove16 && state.requested<=16) {read=2903;write=0;return true;}
        if (state.spread && state.requested==4 && (state.requests[4]==2 || state.requests[4]==3)) {
            read=state.requests[4]==2 ? 675 : 737;write=0;return true;
        }
        if (state.finalHardwareKB && state.requested>=16) {
            read=state.active ? state.finalHardwareKB : 2822;
            write=0;
            return true;
        }
        if (state.overlapHardware) {
            const bool low=state.requested==4;
            read=low ? 700 : 736;
            if (state.active && state.polls>0)
                read=state.polls==1 ? (low ? 735 : 701) : state.polls==2 ? (low ? 719 : 717) : 718;
            write=0;
            return true;
        }
        if (state.overlapSpeeds) {
            const bool first=state.requested==4;
            read=state.speedPolls==1 ? (first ? 700 : 701) : state.speedPolls==2 ? (first ? 735 : 736) :
                state.speedPolls==3 ? (first ? 719 : 717) : 718;
            write=0;
            return true;
        }
        if (state.roundedPair) {read=state.requested==4 ? 1168 : 1296;write=0;return true;}
        if (state.radialShift && state.requested==4 && state.requests[4]==5) {
            read=24*CD_SPEED_1X;write=0;return true;
        }
        if (state.bridgeSpeed && state.requested==4 && state.requests[4]==4) {
            read=state.active ? 732 : 760;write=0;return true;
        }
        if ((state.requested==state.spikeRequest && state.requests[state.requested]==state.spikePass &&
            state.speedPolls==state.spikePoll) || (state.spikeDuringHardware && state.active) ||
            (state.spikeDuringCdCheck && state.cdStarts)) {
            read=state.spikeKB;write=0;return true;
        }
        if (state.speedPolls==state.cancelStartupPoll) g_interrupt.SetInterrupted(true);
        if (state.speedPolls==state.lostStartupPoll) return false;
        if (state.forcedStartupSpeed) {read=static_cast<WORD>(state.forcedStartupSpeed*CD_SPEED_1X);write=0;return true;}
        if (state.requested==state.missingSpeed || (state.missingTopSpeed && state.requested==40)) return false;
        if (state.lowerHardwareOnly && state.pass>=2 && state.requested>16) return false;
        if (state.requested==16 && state.lastTarget==MAXDWORD && !state.active &&
            (state.outer16 || state.initialInnerRate)) {
            const WORD ceiling=state.outer16 ? state.outer16 : m_currentSpeed;
            read=state.initialInnerRate ? static_cast<WORD>(std::lround(ceiling*state.RadiusFraction(0))) : ceiling;
            write=0;
            return true;
        }
        if ((state.allCav || (state.localRates && state.requested>=16)) && (state.active || state.lastTarget!=MAXDWORD)) {
            const DWORD at=state.active ? state.scanFirst+75*state.polls : state.lastTarget;
            const WORD ceiling=state.requested==16 && state.outer16 ? state.outer16 : m_currentSpeed;
            double kb=ceiling*state.RadiusFraction(at);
            if (state.rateJump && state.requested==32 && at>100000) kb*=0.8;
            read=static_cast<WORD>(std::lround(kb));
            write=0;
            return true;
        }
        if (state.vendorShift && state.active && state.requested==24) {
            read=16*CD_SPEED_1X;write=0;return true;
        }
        if (state.settling && state.requested==40 && !state.active && state.speedPolls>2) {
            read=39*CD_SPEED_1X;write=0;return true;
        }
        // Use the PX-891SAF PLUS log values independently of command encoding.
        if (state.edgeDrops && state.requests[state.requested]==1 && state.lastTarget!=MAXDWORD) {
            if ((state.requested==24 && state.lastTarget>=306810) ||
                (state.requested==32 && state.lastTarget>=325886)) {read=2823;write=0;return true;}
            if (state.requested==40 && state.lastTarget>=325886) {read=5645;write=0;return true;}
        }
        if (state.audioRateReadback) {
            switch (m_currentSpeed/CD_SPEED_1X) {
            case 10: read=1764; break;
            case 16: read=2823; break;
            case 24: read=4234; break;
            case 32: read=5645; break;
            case 40: read=state.plextorFloor ? 7057 : 7056; break;
            default: read=m_currentSpeed; break;
            }
            write=0;
            return true;
        }
        if (state.requested==state.driftSpeed && state.speedPolls>=4) {read=20*CD_SPEED_1X;write=0;return true;}
    }
    if (state.balance || (state.rot && !state.active)) {read=m_currentSpeed;write=0;return true;}
    if (!IsOpen() || !state.active) Unexpected();
    ++state.readbacks;read=(state.fasterRecheck && state.pass==2?24:10)*CD_SPEED_1X;write=0;
    if (state.pass==state.cancelPass && state.readbacks==state.cancelReadback) g_interrupt.SetInterrupted(true);
    return true;
}
bool ScsiDrive::LiteOnScanStart(DWORD first,DWORD last,bool,const std::function<bool()>&) {
    if (!IsOpen() || state.active) Unexpected();
    state.sessions.emplace_back(first,last);
    if(state.mixed) {
        if(!((first==0 && (last==99 || last==149)) || (first==250 && last==349)))Unexpected();
    } else if(state.hardwareBalance) {
        const bool verifying=state.balanceC2 && state.pass==1;
        if(last>=state.sectors || last-first+1!=(verifying?75UL:1875UL) || first%75!=0) Unexpected();
    } else if (!state.c2Locations.empty() && state.pass>0) {
        if (last<first || last>=state.sectors) Unexpected();
    } else if(first!=0 || last!=state.sectors-1) Unexpected();
    state.scanFirst=first;state.scanLast=last;
    if(state.failVendorStart)return false;
    ++state.pass;state.polls=state.readbacks=0;state.active=true;return true;
}
bool ScsiDrive::LiteOnScanPoll(int& c1,int& c2,int& cu,DWORD& lba,bool& done,DWORD* covered,bool* valid,DWORD* requested,const std::function<bool()>&) {
    if (requested) *requested=0;
    if (!IsOpen() || !state.active) Unexpected();
    lba=state.invalidSample && state.polls>0 ? 50 : state.scanFirst+state.polls*75;
    ++state.polls;
    c1=state.lowerHardwareOnly && state.pass==1 ? 2 : 4;
    if (state.requested==24 && state.widerOnly) c1=256;
    if (state.overlapHardware && state.requested==8) c1=256;
    if (state.finalHardwareKB) c1=state.requested==4 ? 4 : state.requested==8 ? 5 : 256;
    if (state.requested==24 && state.primaryCap) c1=7;
    if (state.uniformPoorC1) c1=250;
    if (state.maskReadErrors && state.requested==16) c1=5;
    c2=(state.primaryC2 && state.pass==1) || (state.recheckC2 && state.pass==2) ? 1 : 0;
    cu=state.recheckCU && state.pass==2 ? 1 : 0;
    if (!state.c2Locations.empty() && state.pass==1)
        c2=std::find(state.c2Locations.begin(),state.c2Locations.end(),lba)!=state.c2Locations.end() ? state.c2PerWindow : 0;
    if(state.primaryCU && state.pass==1 && state.polls==1)cu=1;
    if ((state.silentRecheck && state.pass==2) || state.silentPass==state.pass) c1=c2=cu=0;
    if (state.balanceC2 && state.pass==1 && state.polls==12) c2=1;
    if (state.swapOnRecheck && state.pass==2) ++state.generation;
    if (state.pioneerQuiet) {
        c1=state.requested==4 ? 0 : 80;
        c2=state.requested==4 && state.polls==15 ? 1 : 0;
    }
    if (state.repeatCu && state.polls==2) {lba=0;cu=3;}
    if (state.cancelCu && state.polls==2) {cu=2;g_interrupt.SetInterrupted(true);}
    if (state.swap && state.polls==2) ++state.generation;
    if (state.c1Spike && state.pass==2) c1=800;
    if (state.tenC2 && state.pass==1) c2=10;
    if ((state.failRecheckReset && state.pass==2) ||
        (state.failedReset && state.polls==12) ||
        (state.resetOnVerification && state.pass==2 && state.polls==3)) {
        cu=2;*valid=true;*covered=75;return false;
    }
    done=lba+74>=state.scanLast;
    *valid=state.polls!=state.missingPoll || (state.hardwareBalance && state.pass>1);
    if (state.missingTarget && state.pass==3) *valid=false;
    if (state.boundedFailure && state.polls==2 && state.pass==1) {
        if (requested) *requested=std::min<DWORD>(75,state.scanLast-lba+1);
        *covered=0;
        return true;
    }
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
    if (state.swapDuringPioneerPoll && !state.swapReported) {
        // The new disc is ready before the next command. Only this poll sees unit attention.
        if (!m_balanceReads) Unexpected();
        state.swapReported=true;
        ++state.generation;
        m_balanceReads->Failure(BalanceProbeEvidence::Phase::Sweep,75,6,0x28,0);
        return false;
    }
    return LiteOnScanPoll(c1,c2,cu,lba,done,sectors,valid);
}
bool ScsiDrive::PioneerScanStop() {return LiteOnScanStop();}

bool PioneerVendor::IsPioneerDrive() {return state.pioneer;}
PioneerPureReadOffGuard::PioneerPureReadOffGuard(ScsiDrive& drive,bool active):m_pioneer(drive) {if(active && !state.pioneer)Unexpected();}
PioneerPureReadOffGuard::~PioneerPureReadOffGuard()=default;
PioneerPerformanceModeGuard::PioneerPerformanceModeGuard(ScsiDrive& drive,bool active):m_pioneer(drive) {
    if(active && !state.pioneer)Unexpected();
    if(active && state.balance)state.performancePreset=true;
}
PioneerPerformanceModeGuard::~PioneerPerformanceModeGuard()=default;
PioneerCdInspectionGuard::PioneerCdInspectionGuard(ScsiDrive& drive,bool active):m_pioneer(drive) {if(active && !state.pioneer)Unexpected();}
PioneerCdInspectionGuard::~PioneerCdInspectionGuard() {
    if (state.failCdRestore && m_cleanupFailed) *m_cleanupFailed=true;
}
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
        if (state.radial==Radial::MediumError || (state.radial==Radial::LaterMediumError && state.cdStarts>1)) {
            reading.sense=FixedSense(0x70,3,0x11);return false;
        }
        if (state.radial==Radial::MediaChange) {
            reading.sense=FixedSense(0x70,6,0x28);return false;
        }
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
        if (state.allCav) state.lastTarget=reading.endAddress-150;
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
    if (state.cdConflict && state.cdPolls==2) {reading.endAddress-=38;reading.c2Uncorrectable=7;}
    if (state.cdGap && state.cdPolls==2) {reading.endAddress+=38;reading.c2Uncorrectable=7;}
    if (state.cdLate && state.cdPolls==1) ++reading.endAddress;
    if (state.cancelCdCheck) g_interrupt.SetInterrupted(true);
    return true;
}
bool PioneerVendor::CdCheckStop(uint32_t address,uint32_t unit) {
    if (state.radial!=Radial::Off && (!state.cdPending || address!=state.cdFrame+0x6000 || unit!=38)) Unexpected();
    state.cdPending=false;
    ++state.cdStops;
    return state.radial!=Radial::StopFailure && !state.failCdStop;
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
    {
        const auto savedDisc=disc;
        BlerResult result;
        std::string output;
        auto setupQuick=[&](QuickReply reply,DWORD sectors=150) {
            g_interrupt.SetInterrupted(false);
            state={};state.quick=reply;state.sectors=sectors;
            disc=savedDisc;disc.leadOutLBA=sectors;disc.tracks.front().endLBA=sectors-1;
        };
        auto runQuick=[&](int speed=4,OpticalDrive* existing=nullptr) {
            OpticalDrive local;
            if (!existing) local.Open(L'X');
            auto& drive=existing ? *existing : local;
            std::ostringstream text;
            auto* original=std::cout.rdbuf(text.rdbuf());
            DiscAdvice::ConsoleSummary advice;
            bool ok=drive.RunC2Scan(disc,result,speed);
            advice.Finish(ok,g_interrupt.IsInterrupted());
            std::cout.rdbuf(original);output=text.str();
            return ok;
        };
        wchar_t folder[MAX_PATH],filename[MAX_PATH];
        if (!GetTempPathW(MAX_PATH,folder) || !GetTempFileNameW(folder,L"c2q",0,filename))
            throw std::runtime_error("Cannot create option 8 report");
        const std::filesystem::path path(filename);
        auto contents=[&] {
            std::ifstream in(path);
            std::ostringstream text;text<<in.rdbuf();return text.str();
        };
        auto save=[&] {
            if (!QuickC2::Save(result,path)) throw std::runtime_error("Cannot save option 8 report");
            return contents();
        };
        for (bool bler : {false,true}) for(bool loss : {false,true}) {
            state={}; state.pioneer=true;state.cdCheckUnsupported=!loss;state.cdCheckComplete=loss;state.cdCheckErrors=loss?7:0;
            disc=savedDisc;
            OpticalDrive drive;drive.Open(L'X');disc.mediaIdentity=drive.GetDriveRef().ReadMediaIdentity();
            std::ostringstream text; auto* original=std::cout.rdbuf(text.rdbuf());
            DiscAdvice::ConsoleSummary advice;
            bool ok= bler ? drive.RunBlerScan(disc,result,4) : drive.RunC2Scan(disc,result,4);
            advice.Finish(ok,false); std::cout.rdbuf(original);
            bool saved = ok && drive.SaveBlerLog(result,path.wstring());
            auto csv=contents();
            const std::string action=loss ? "Replacement disc recommended" : "Further testing recommended";
            check(saved && advice.Scan() && csv.find(action)!=csv.npos && text.str().find(action)!=csv.npos &&
                csv.find(advice.Scan()->reason)!=csv.npos && csv.find(advice.Scan()->next)!=csv.npos &&
                csv.find(advice.Scan()->detail)!=csv.npos, "8/9: Pioneer CSV preserves console guidance with or without CD Check");
        }
        disc=savedDisc;state={};
        // Exercise both production workflows, including the nested hardware scan monitor.
        for (bool noGeneration : {true,false}) {
            state={};state.pioneer=true;state.cdCheckUnsupported=true;
            state.noGeneration=noGeneration;
            OpticalDrive drive;drive.Open(L'X');
            disc.mediaIdentity=drive.GetDriveRef().ReadMediaIdentity();
            BlerResult bler;
            check(drive.RunBlerScan(disc,bler,4) && bler.pioneerVendorQuality && !bler.mediumChanged &&
                drive.SaveBlerLog(bler,path.wstring()),"9: a completed Pioneer scan publishes its report");
            const auto prior=contents();
            state.swapDuringPioneerPoll=true;
            check(!drive.RunBlerScan(disc,bler,4) && state.swapReported && bler.aborted &&
                bler.mediumChanged && bler.qualityRating.empty() && !drive.SaveBlerLog(bler,path.wstring()) &&
                !prior.empty() && contents()==prior, noGeneration
                ? "9: Pioneer unit attention invalidates the cached TOC without a generation counter"
                : "9: Pioneer unit attention invalidates the cached TOC with a generation counter");
        }
        disc=savedDisc;state={};

        setupQuick(QuickReply::Quiet);
        check(runQuick() && state.quickReads.size()==150 && result.perSecondC2.size()==2 &&
            result.c2Unverified && result.qualityRating=="UNVERIFIED" &&
            output.find("perfect condition")==std::string::npos &&
            output.find("Zero pointers")!=std::string::npos,
            "8: single pass has no phantom final second and no perfect verdict for zero-only readings");
        setupQuick(QuickReply::Quiet,299110);
        check(runQuick(10) && result.qualityRating=="UNVERIFIED" &&
            output.find("Further testing recommended")!=std::string::npos &&
            output.find("No action suggested")==std::string::npos &&
            output.find("[OK] All 299,110 audio sectors were readable.")<output.find("Audio checked") &&
            output.find("Audio checked       66:28.133")!=std::string::npos &&
            output.find("10x requested, ~10x reported")!=std::string::npos &&
            output.find("Read failures       0")!=std::string::npos &&
            output.find("C2 pointers         0\n  \n  Drive C2 reporting  INCONCLUSIVE\n")!=std::string::npos &&
            output.find("This status does not assess the disc's condition.")!=std::string::npos &&
            output.find("Zero pointers alone can't show whether the drive would")!=std::string::npos &&
            output.find("Scan details")==std::string::npos && output.find("Assessment:")==std::string::npos,
            "8: 299110 readable sectors and zero pointers are separate from inconclusive drive reporting");
        const auto quietCsv=save();
        check(quietCsv.find("# [OK] All 299,110 audio sectors were readable.")!=std::string::npos &&
            quietCsv.find("# Drive C2 reporting  INCONCLUSIVE\n# This status does not assess the disc's condition.")!=std::string::npos &&
            quietCsv.find("# Assessment: UNVERIFIED")!=std::string::npos &&
            quietCsv.find("Interval,66:28.000,,299100,10,0")!=std::string::npos,
            "8: the plain summary and the precise measurement limits survive in the CSV");
        setupQuick(QuickReply::Conflict);
        check(runQuick() && result.quickC2->conflicts==1 && result.qualityRating=="NOT RATED" &&
            output.find("Further testing recommended")!=std::string::npos &&
            output.find("No action suggested")==std::string::npos &&
            save().find("Further testing recommended")!=std::string::npos &&
            output.find("[CAUTION] The drive returned conflicting C2 readings.")!=std::string::npos &&
            output.find("[OK] All")==std::string::npos &&
            save().find("Counters disagree")!=std::string::npos,
            "8: a positive block count with no pointers is independently visible and limits confidence");
        setupQuick(QuickReply::Replaced);
        check(runQuick() && result.totalC2Errors==8 && result.totalC2Sectors==1 &&
            result.quickC2->conflicts==1 && !result.CanAssessC2() && result.qualityRating=="NOT RATED" &&
            save().find("Command,00:00.067,1,5,1,8")!=std::string::npos,
            "8: a replacement buffer cannot erase positive pointers or double-count one sector");
        setupQuick(QuickReply::Quiet);state.probePointers=true;
        check(runQuick() && result.totalC2Errors==0 && result.qualityRating=="NOT RATED" &&
            output.find("Probe LBA 0: 1 C2 pointer")!=std::string::npos &&
            save().find("Probe LBA 0: 1 C2 pointer")!=std::string::npos,
            "8: discovery warnings are separate from primary counts on screen and in CSV");
        setupQuick(QuickReply::Quiet);state.failFirstProbe=true;
        check(runQuick() && state.quickProbes==std::vector<DWORD>{0,75} && result.quickC2->probe.mediumErrors==1 &&
            state.quickReads.front()==0 && result.qualityRating=="NOT RATED",
            "8: a damaged first probe retries at another audio site and retains the earlier warning");
        setupQuick(QuickReply::Quiet);
        disc.tracks[0].isAudio=false;disc.tracks[0].endLBA=99;
        TrackInfo second=track;second.trackNumber=2;second.startLBA=second.pregapLBA=100;
        disc.tracks.push_back(second);
        check(runQuick() && state.quickProbes==std::vector<DWORD>{100} && state.quickReads.size()==50 &&
            state.quickReads.front()==100 && result.totalSectors==50,
            "8: data-first discs are probed and read only within audio");
        setupQuick(QuickReply::Recovered);state.c2Locations={5};state.c2PerWindow=7;
        check(runQuick() && result.totalC2Errors==7 && result.recoveredC2Errors==7 &&
            result.quickC2->intervals.front().errors==7 && output.find("C2 Pointer Distribution")!=std::string::npos &&
            output.find("safe to rip")==std::string::npos && output.find("Uncorrectable data corruption")==std::string::npos &&
            save().find("Sector,00:00.067,1,5,1,7,,Drive reported recovery")!=std::string::npos,
            "8: recovered pointers are included once in the graph and sector export without a copy verdict");
        setupQuick(QuickReply::Media);
        check(runQuick() && result.qualityRating=="BAD" && result.quickC2->readable==149 &&
            output.find("Further testing recommended")!=std::string::npos &&
            output.find("Replacement disc recommended")==std::string::npos &&
            output.find("[BAD] The drive could not read some audio sectors.")!=std::string::npos &&
            output.find("Drive C2 reporting  INCONCLUSIVE")!=std::string::npos &&
            output.find("couldn't verify the drive's ability to flag errors")!=std::string::npos &&
            output.find("Zero pointers")==std::string::npos &&
            result.quickC2->intervals[0].sectors==5 && result.quickC2->intervals[1].lba==6,
            "8: a failed sector splits measured coverage even when every returned pointer is zero");
        const auto failLog=save();
        check(failLog.find("Medium read failure")!=std::string::npos && failLog.find("03/11/00")!=std::string::npos &&
            failLog.find("read cleanly")==std::string::npos && failLog.find("No errors detected")==std::string::npos,
            "8: the export cannot erase a read failure with an all-clear footer");
        for (auto reply : {QuickReply::Hardware,QuickReply::Short}) {
            setupQuick(reply);
            check(runQuick() && result.qualityRating=="NOT RATED" && result.quickC2->otherFailures==1 &&
                !result.HasConfirmedFailure() && result.errorClusters.empty() &&
                output.find(reply==QuickReply::Short ? "Short transfer":"Hardware error")!=std::string::npos,
                "8: missing device data leaves an unmeasured gap without inventing disc damage");
        }
        setupQuick(QuickReply::Retry);
        check(runQuick() && result.totalReadFailures==0 && result.quickC2->retries==1 &&
            result.qualityRating=="NOT RATED" && save().find("03/11/00")!=std::string::npos,
            "8: an alternate read cannot conceal the first medium error");
        setupQuick(QuickReply::Quiet,600);state.c2Locations={74,75,76};
        disc.tracks[0].endLBA=74;second.startLBA=second.pregapLBA=75;second.endLBA=599;
        disc.tracks.push_back(second);
        check(runQuick() && result.consecutiveErrorSectors==3 && !result.CanAssessC2() &&
            result.qualityRating=="NOT RATED",
            "8: adjacent tracks share a run of pointers even when too little audio prevents validation");
        setupQuick(QuickReply::Quiet,76);state.c2Locations={75};
        check(runQuick() && std::abs(result.avgC2PerSecond-75.0/76)<1e-8 && result.maxC2PerSecond==75 &&
            result.quickC2->intervals.back().sectors==1 && save().find("75,1,1,75.00000")!=std::string::npos,
            "8: the final partial interval uses its exact duration for rates");
        setupQuick(QuickReply::Quiet,1114);state.c2Locations={35,1000};
        disc.tracks[0].endLBA=35;
        auto data=track;data.trackNumber=2;data.isAudio=false;data.startLBA=36;data.endLBA=999;
        second.trackNumber=3;second.startLBA=second.pregapLBA=1000;second.endLBA=1113;
        disc.tracks.push_back(data);disc.tracks.push_back(second);
        check(runQuick() && result.consecutiveErrorSectors==1 && result.quickC2->intervals[1].lba==1000 &&
            result.quickC2->intervals[0].sectors==36 && result.errorClusters.size()==2 &&
            save().find("Sector,00:13.333,3,1000,1,1")!=std::string::npos,
            "8: a gap splits windows and events retain absolute disc times and track numbers");
        setupQuick(QuickReply::LateFailure,600);
        for (DWORD sector=0;sector<501;++sector) state.c2Locations.push_back(sector);
        check(runQuick() && result.quickC2->events.size()==502 &&
            output.find("showing 500 of 502")!=std::string::npos &&
            output.find("Medium read failure")<output.find("  C2 pointer\n") &&
            output.find("  C2 pointer\n")!=std::string::npos,
            "8: failures at the end of a disc outrank earlier warnings in the bounded preview");
        const auto fullLog=save();
        check(fullLog.find("Sector,00:06.667,1,500,1,1")!=std::string::npos &&
            fullLog.find("Sector,00:07.987,1,599,1,,,Medium read failure")!=std::string::npos,
            "8: sector CSV retains late failures and pointers beyond the preview limit");
        setupQuick(QuickReply::Quiet);state.rejectTarget=true;state.c2Locations={5,10};
        check(runQuick() && result.errorClusters.size()==1 && output.find("4x requested")!=std::string::npos &&
            output.find("failed or rejected")!=std::string::npos && output.find("~10x reported")!=std::string::npos,
            "8: rejected requests are identified and cluster spacing uses measured speed");
        g_interrupt.SetInterrupted(true);
        check(!QuickC2::Save(result,path) && contents()==fullLog,"8: cancellation before export preserves the previous CSV");
        for (auto reply : {QuickReply::Change,QuickReply::Swap,QuickReply::Cancel}) {
            setupQuick(reply);
            check(!runQuick() && result.mediumChanged==(reply!=QuickReply::Cancel) &&
                state.quickReads.size()==(reply==QuickReply::Change?6u:150u) &&
                output.find("C2 ERROR SCAN REPORT")==std::string::npos &&
                !result.CanAssessC2() && !QuickC2::Save(result,path) && contents()==fullLog,
                "8: disc change, identity mismatch or final-read cancellation prevents publication");
        }
        // A private profile directory lets the real validator and the real
        // sweep exchange evidence across different OpticalDrive instances.
        using Validation=DriveState::Validation;
        c2ProfileFolder=path.wstring()+L".profiles";
        if (!std::filesystem::create_directory(c2ProfileFolder)) Unexpected();
        auto setupTest=[&](Validation kind,const std::string& serial="DRIVE01") {
            setupQuick(QuickReply::Quiet,12000);
            state.variableSpeed=true;state.validation=kind;state.serial=serial;
        };
        auto run22=[&](bool forRip=false) {
            OpticalDrive drive;drive.Open(L'Y');
            std::ostringstream text;auto* original=std::cout.rdbuf(text.rdbuf());
            auto test=drive.ValidateC2Accuracy(disc,forRip);
            std::cout.rdbuf(original);output=text.str();
            return test;
        };
        auto has=[&](const char* phrase){return output.find(phrase)!=std::string::npos;};
        setupTest(Validation::Match);
        check(run22().advisory && has("Drive C2 reporting  CONFIRMED") && has("Saved for C2 Error Scan"),
            "22: positive flags matching independently changed bytes persist for this device and method");
        setupTest(Validation::Clean);
        ++state.generation;
        check(runQuick(10) && state.validationReads.empty() && result.CanAssessC2() &&
            has("Drive C2 reporting  CONFIRMED") && has("Previous validation") &&
            has("[OK] No C2 pointers detected during this scan.") && !has("Zero pointers") &&
            save().find("# Drive C2 reporting  CONFIRMED")!=std::string::npos,
            "8: another disc on the same drive reuses option 22 evidence in both the report and CSV");
        setupTest(Validation::Clean,"DRIVE02");
        check(runQuick() && state.validationReads.size()==15 && !result.CanAssessC2() &&
            has("INCONCLUSIVE") && !has("CONFIRMED"),
            "8: the same model with another serial cannot inherit confirmation");
        setupTest(Validation::Clean,"DRIVE02");
        check(runQuick() && state.validationReads.empty() && has("INCONCLUSIVE") && result.quickC2->reused,
            "8: quiet samples retain an inconclusive finding without repeating the speed test");
        setupTest(Validation::Match,"DRIVE02");state.c2Locations={387,9801};
        check(runQuick() && !state.validationReads.empty() && state.validationReads.front()==387 &&
            std::count(state.validationReads.begin(),state.validationReads.end(),9801UL)==5 &&
            state.quickReads.size()==12000 && result.totalC2Errors==2 && result.totalC2Sectors==2 &&
            has("CONFIRMED") && has("Validation on this disc") && !has("Previous validation"),
            "8: new pointers target the independent reads without adding samples to scan totals");
        setupTest(Validation::Clean,"DRIVE02");
        check(runQuick() && state.validationReads.empty() && has("Previous validation") && has("CONFIRMED"),
            "8: automatic validation persists across drive opens");
        setupTest(Validation::Clean);state.firmware="1.01";
        check(runQuick() && !state.validationReads.empty() && !has("CONFIRMED"),
            "8: a firmware change requires a new comparison");
        for (const auto method : {C2Mode::ErrorPointers,C2Mode::PlextorD8}) {
            setupTest(Validation::Ambiguous);state.quickMode=method;
            check(runQuick() && !state.validationReads.empty() && has("Drive C2 reporting  ACTIVE") &&
                !has("CONFIRMED") && !result.CanAssessC2() && !result.totalC2Errors,
                "8: a different C2 method is tested separately and ambiguous flags only prove activity");
        }
        setupTest(Validation::Clean);state.quickMode=C2Mode::ErrorPointers;
        check(runQuick() && state.validationReads.empty() && has("ACTIVE") && has("Previous validation"),
            "8: evidence of activity remains distinct from a positive accuracy check");
        setupTest(Validation::Clean);state.formatFallback=true;
        check(runQuick() && has("switched C2 formats") && !has("CONFIRMED") && !result.CanAssessC2(),
            "8: a changed bitmap layout during the sweep suppresses prior confidence");
        const auto changed=save();
        check(result.quickC2->events.size()==1 && result.quickC2->readable==12000 &&
            !result.totalC2Errors && !result.totalReadFailures &&
            changed.find("Sector,00:00.067,1,5,1,0,,C2 format changed")!=std::string::npos &&
            changed.find("Command,00:00.067,1,5,1,,,Command rejected,1,0xfc,05/24/00")!=std::string::npos &&
            changed.find("Command,00:00.067,1,5,1,0,,Read,2,0xfa")!=std::string::npos,
            "8: zero-pointer format fallback retains the LBA and both commands without inventing failures");
        setupTest(Validation::Clean);state.quick=QuickReply::Conflict;
        check(runQuick() && !has("CONFIRMED") && !result.CanAssessC2(),
            "8: conflicting counters cannot borrow a prior confirmation");
        setupTest(Validation::Clean);
        check(run22().Completed() && has("Prior evidence retained") && has("CONFIRMED"),
            "22: a later clean disc cannot disprove an earlier successful validation");
        setupTest(Validation::Miss);
        check(!run22().advisory && has("UNRELIABLE"),
            "22: missed changes supersede earlier confirmation");
        setupTest(Validation::Clean);
        check(runQuick() && state.validationReads.empty() && has("Drive C2 reporting  UNRELIABLE") &&
            has("without a C2 pointer") && !has("[OK]") && !result.CanAssessC2() &&
            result.qualityRating=="NOT RATED" && save().find("UNRELIABLE")!=std::string::npos,
            "8: retained unflagged changes prevent a clean verdict on zero readings");
        setupTest(Validation::Clean);state.c2Locations={5};
        check(runQuick() && result.totalC2Errors==1 && !result.CanAssessC2() && has("UNRELIABLE"),
            "8: new pointer activity alone cannot overrule a missed change");
        setupTest(Validation::Fallback,"DRIVE03");
        check(runQuick() && !result.CanAssessC2() && !has("CONFIRMED") && has("switched C2 formats"),
            "8: a format switch in the validator cannot establish a reusable match");
        const auto validationFallback=save();
        check(result.quickC2->events.empty() && result.qualityRating=="NOT RATED" &&
            validationFallback.find("ValidationCommand,00:26.667,,2000,1,,,Command rejected,1,0xfc")!=std::string::npos &&
            validationFallback.find("ValidationCommand,00:26.667,,2000,1,1,,Read,2,0xfa")!=std::string::npos,
            "8: fallback during independent validation is logged outside the sweep counts");
        setupTest(Validation::Clean,"DRIVE03");state.variableSpeed=false;
        check(runQuick() && !state.validationReads.empty() && has("INCONCLUSIVE") &&
            has("distinct speeds") && !has("CONFIRMED"),
            "8: a drive locked to one speed still returns its sweep without a validation claim");
        setupTest(Validation::Match,"DRIVE03");state.variableSpeed=false;
        check(runQuick() && has("Drive C2 reporting  ACTIVE") && has("Validation incomplete") &&
            !result.CanAssessC2() && !result.totalC2Errors,
            "8: partial validation can show activity but cannot confirm accuracy or replace a saved result");
        setupTest(Validation::Match,"DRIVE03");
        check(runQuick() && !state.validationReads.empty() && has("CONFIRMED") && !result.totalC2Errors,
            "8: an incomplete comparison is retried and validation pointers stay outside sweep totals");
        setupTest(Validation::Clean,"DRIVE03");state.quick=QuickReply::Media;
        check(runQuick() && has("[BAD]") && !has("[OK]") && has("Previous validation") &&
            !result.CanAssessC2() && result.qualityRating=="BAD",
            "8: saved validation cannot turn a medium read failure into a clean scan");
        for (auto interrupted : {Validation::Cancel,Validation::Change}) {
            setupTest(interrupted,"DRIVE04");
            check(!runQuick() && result.mediumChanged==(interrupted==Validation::Change) &&
                state.validationReads.size()==1 && !result.CanAssessC2() &&
                !has("C2 ERROR SCAN REPORT") && !QuickC2::Save(result,path),
                "8: validation-time cancellation or media change discards the report");
        }
        setupTest(Validation::Clean,"DRIVE04");
        check(runQuick() && state.validationReads.size()==15 && has("INCONCLUSIVE"),
            "8: an interrupted test leaves no saved verdict");
        using ValidationStatus=OpticalDrive::C2Validation::Status;
        setupTest(Validation::Match,"RUNCOUNT");
        state.c2Locations={74,75,76};
        disc.tracks[0].endLBA=74;second.trackNumber=2;
        second.startLBA=second.pregapLBA=75;second.endLBA=11999;
        disc.tracks.push_back(second);
        check(runQuick() && result.consecutiveErrorSectors==3 && result.qualityRating=="ACCEPTABLE" &&
            result.CanAssessC2() && result.totalC2Errors==3,
            "8: confirmed adjacent-track pointers keep the original assessment and exclude validation counts");

        setupTest(Validation::Match,"FIXEDMISS");
        check(run22().advisory,"22: establish a prior match before a fixed-speed retest");
        setupTest(Validation::Miss,"FIXEDMISS");state.variableSpeed=false;
        check(run22().status==ValidationStatus::Mismatch && has("distinct speeds") && has("UNRELIABLE") &&
            has("without matching C2 flags at LBA 2000"),
            "22: a fixed speed cannot hide an unflagged change");
        setupTest(Validation::Clean,"FIXEDMISS");
        check(runQuick() && state.validationReads.empty() && has("UNRELIABLE") && !result.CanAssessC2(),
            "8: a fixed-speed mismatch replaces an older confirmation");
        setupTest(Validation::Miss,"FAILLATE");state.c2Locations={305};state.failValidationAt=14;
        check(runQuick() && has("UNRELIABLE") && has("Unflagged audio change at LBA 305") &&
            has("Validation incomplete") && result.qualityRating=="NOT RATED" && !result.CanAssessC2(),
            "8: a late validation failure cannot erase an earlier unflagged change");
        setupTest(Validation::Clean,"FAILLATE");
        check(runQuick() && has("UNRELIABLE") && !result.CanAssessC2() && state.validationReads.empty(),
            "8: the later failed read does not discard the earlier mismatch across opens");

        setupTest(Validation::Match,"PROBEFAIL");state.failFirstProbe=true;
        check(runQuick() && state.quickProbes.size()==2 && has("probing encountered read errors") &&
            !has("CONFIRMED") && result.qualityRating=="NOT RATED" && !result.CanAssessC2(),
            "8: an earlier probe fault survives the successful retry and blocks confirmation");
        setupTest(Validation::Match,"PROBEFAIL");state.failFirstProbe=true;
        check(run22().status==ValidationStatus::Incomplete && has("probing encountered read errors"),
            "22: a preliminary failure has the same effect as automatic validation");
        setupTest(Validation::Match,"PROBEFAIL");
        check(runQuick() && has("CONFIRMED") && !state.validationReads.empty(),
            "8: a failed probe leaves no reusable positive comparison");
        setupTest(Validation::Match,"PROBEFAIL");state.failFirstProbe=true;
        check(runQuick() && !has("CONFIRMED") && !result.CanAssessC2(),
            "8: prior confirmation cannot mask a current discovery fault");

        for (bool conflict : {false,true}) {
            setupTest(Validation::Clean,conflict?"BADCOUNTER":"BADREAD");
            state.failValidationAt=14;state.conflictingValidation=conflict;state.c2Locations={305};
            check(runQuick() && state.validationReads.size()==14 && !result.CanAssessC2() &&
                result.qualityRating=="NOT RATED" && has("ACTIVE") && has("Validation incomplete") &&
                !result.totalReadFailures && result.totalC2Errors==1 &&
                save().find("# Validation: tested this scan (INCOMPLETE)")!=std::string::npos,
                "8: validation failures and counter conflicts block a grade without changing sweep totals");
        }
        for (bool probe : {false,true}) {
            const char* serial=probe?"PROBEONLY":"SWEEPONLY";
            setupTest(Validation::Clean,serial);
            if (probe) state.probePointers=true;
            else state.c2Locations={305};
            check(runQuick() && has("ACTIVE") && result.totalC2Errors==(probe?0:1) &&
                !result.CanAssessC2() && !has("CONFIRMED"),
                "8: observed pointers show activity but a quiet comparison cannot verify accuracy");
            setupTest(Validation::Clean,serial);
            check(runQuick() && state.validationReads.empty() && has("ACTIVE") && !result.totalC2Errors &&
                save().find("# Validation: previous test")!=std::string::npos,
                "8: probe-only and sweep-only activity survive a new disc and connection");
        }
        setupTest(Validation::Clean,"SWEEPONLY");state.c2Locations={305};
        check(runQuick() && state.validationReads.size()==15 && has("ACTIVE") &&
            has("Earlier evidence was retained") &&
            save().find("# Validation: tested this scan (INCONCLUSIVE), prior evidence retained")!=std::string::npos,
            "8: the report distinguishes a fresh comparison from the evidence retained");
        setupTest(Validation::Clean,"PROBERETEST");
        check(run22().status==ValidationStatus::Consistent,"22: establish clean samples for the probe retest");
        setupTest(Validation::Match,"PROBERETEST");state.probePointers=true;
        check(runQuick() && !state.validationReads.empty() && has("CONFIRMED") && !result.totalC2Errors,
            "8: a fresh probe pointer triggers independent reads after inconclusive sampling");

        OpticalDrive stillOpen;stillOpen.Open(L'X');
        setupTest(Validation::Match,"SHAREDDRIVE");
        check(runQuick(4,&stillOpen) && result.CanAssessC2(),"8: establish confirmation on the first connection");
        setupTest(Validation::Miss,"SHAREDDRIVE");
        check(run22().status==ValidationStatus::Mismatch,"22: another connection detects an unflagged change");
        setupTest(Validation::Clean,"SHAREDDRIVE");
        check(runQuick(4,&stillOpen) && has("UNRELIABLE") && !result.CanAssessC2() && state.validationReads.empty(),
            "8: an already open connection sees new negative evidence from another handle");
        setupTest(Validation::Match,"SHAREDDRIVE");
        check(run22().advisory,"22: a fresh decisive test can restore confidence");
        setupTest(Validation::Clean,"SHAREDDRIVE");
        check(runQuick(4,&stillOpen) && has("CONFIRMED") && state.validationReads.empty(),
            "8: an open connection also sees new positive evidence");
        setupTest(Validation::Miss,"SHAREDDRIVE");
        check(run22(true).status==ValidationStatus::Mismatch && !state.validationReads.empty(),
            "secure and recovery validation check fresh audio even with a saved confirmation");
        setupTest(Validation::Clean,"SHAREDDRIVE");
        check(runQuick(4,&stillOpen) && has("UNRELIABLE") && !result.CanAssessC2() && state.validationReads.empty(),
            "8: a rip-time mismatch invalidates earlier confirmation for that method");
        setupTest(Validation::Match,"SHAREDDRIVE");
        check(run22(true).advisory,"rip validation can use its own fresh match for tie-breaking");
        setupTest(Validation::Clean,"SHAREDDRIVE");
        check(runQuick() && has("UNRELIABLE") && !result.CanAssessC2(),
            "8: a positive rip check alone cannot clear the warning saved for diagnostics");
        for (const char* serial : {"","00000000","UNKNOWN"}) {
            setupTest(Validation::Match,serial);
            OpticalDrive drive;drive.Open(L'X');
            std::ostringstream text;auto* original=std::cout.rdbuf(text.rdbuf());
            const auto tested=drive.ValidateC2Accuracy(disc);
            state.validationReads.clear();state.validation=Validation::Clean;
            const bool reused=drive.RunC2Scan(disc,result,4) && state.validationReads.empty() && result.CanAssessC2();
            drive.Close();drive.Open(L'X');
            const bool fresh=drive.RunC2Scan(disc,result,4) && !state.validationReads.empty() && !result.CanAssessC2();
            std::cout.rdbuf(original);
            check(tested.advisory && reused && fresh && text.str().find("limited to this connection")!=std::string::npos,
                "8: no usable serial limits reuse to the same open device");
        }
        for (const auto& entry : std::filesystem::directory_iterator(c2ProfileFolder))
            std::filesystem::remove(entry.path());
        std::filesystem::remove(c2ProfileFolder);
        c2ProfileFolder.clear();
        std::filesystem::remove(path);
        g_interrupt.SetInterrupted(false);
        state={};disc=savedDisc;
    }
    auto run=[&](QCheckResult& result,std::string& output) {
        if(!state.mixed && disc.tracks.size()==1) {disc.leadOutLBA=state.sectors;disc.tracks.front().endLBA=state.sectors-1;}
        OpticalDrive drive;drive.Open(L'D');
        std::ostringstream log;auto* original=std::cout.rdbuf(log.rdbuf());
        bool success=false;
        try {
            DiscAdvice::ConsoleSummary advice;
            success=drive.RunQCheckScan(disc,result,10);
            advice.Finish(success,g_interrupt.IsInterrupted());
        }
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
        if (scenario==Radial::LateFailure) audio.mediaIdentity=drive.GetDriveRef().ReadMediaIdentity();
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
    check(output.find("Make a secure backup now")!=std::string::npos &&
        output.find("No whole-disc grade")!=std::string::npos,
        "30: incomplete positive windows retain recovery advice without grading the disc");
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
    check(output.find("No action suggested by this scan.")!=std::string::npos,
        "7: a verified normal scan can report no action");
    for (bool poor : {true,false}) {
        state={};state.uniformPoorC1=poor;state.silentPass=poor ? 0 : 1;
        check(run(result,output) && result.qualityRating==(poor ? "POOR" : "UNVERIFIED") &&
            output.find("Further testing recommended")!=std::string::npos &&
            output.find("No action suggested")==std::string::npos &&
            output.find("Replacement disc recommended")==std::string::npos &&
            savedLog(result).find("Further testing recommended")!=std::string::npos,
            poor ? "7: high C1 alone calls for testing" : "7: silent counters cannot yield a clean verdict");
    }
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
    check(run(result,output) && result.totalC2==0 && result.totalC1==8 && !result.c2RecheckAttempted &&
        output.find("C2 VERIFICATION")==std::string::npos,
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
    {
        // One second starting 14 frames into track 24. The final clock
        // position is exclusive, so the displayed length is exactly 1 s.
        const auto original=disc;
        state={};state.sectors=345426;state.c2Locations={262050};state.c2PerWindow=4;state.silentRecheck=true;
        disc.leadOutLBA=state.sectors;
        disc.tracks.front().endLBA=261913;
        TrackInfo audio;
        audio.trackNumber=24;audio.startLBA=262036;audio.pregapLBA=261914;audio.endLBA=345425;
        disc.tracks.push_back(audio);
        check(run(result,output) && result.qualityRating=="FAIR" && result.recheckSectors==75 &&
            output.find("C2 VERIFICATION")!=std::string::npos &&
            output.find("Track 24              00:00.187 - 00:01.187")!=std::string::npos &&
            output.find("Original scan         4 C2 corrections")!=std::string::npos &&
            output.find("Targeted rescan       0 C2 corrections")!=std::string::npos &&
            output.find("Uncorrectable errors  0")!=std::string::npos &&
            output.find("[CAUTION] All rescan counters were zero.")!=std::string::npos &&
            output.find("Neither read reported uncorrectable errors.")!=std::string::npos &&
            output.find("or the counters may have been inactive.")!=std::string::npos &&
            output.find("RECHECK COUNTERS UNVERIFIED")==std::string::npos &&
            output.find("Verification pass speed measurements")==std::string::npos,
            "7: track 24 shows the exact one-second interval, before/after counts and a cautious zero result");
        const auto csv=savedLog(result);
        check(csv.find("# C2 VERIFICATION")!=std::string::npos &&
            csv.find("#   Track 24              00:00.187 - 00:01.187")!=std::string::npos &&
            csv.find("#   or the counters may have been inactive.")!=std::string::npos &&
            csv.find("Verification,58:14,3494,262050,0,0,0,75,")!=std::string::npos,
            "7: readable verification comments preserve the absolute position and raw CSV fields");
        std::ostringstream intervals;
        const Diagnostics::BalanceLocations locations(disc);
        locations.PrintInterval(intervals,261900,261974);
        intervals << '\n';
        locations.PrintInterval(intervals,261914,262035);
        check(intervals.str().find(" - Track 24 -00:00.813 (includes pregap)")!=std::string::npos &&
            intervals.str().find("-00:01.627 - 00:00.000 (includes pregap)")!=std::string::npos,
            "7/10/26: shared windows name both tracks and signed pregap times are rounded to milliseconds");

        state={};state.sectors=345426;state.c2Locations={262050};state.c2PerWindow=21;state.silentRecheck=true;
        disc.tracks.front().endLBA=250239;
        disc.tracks.back().trackNumber=14;
        disc.tracks.back().startLBA=disc.tracks.back().pregapLBA=250240;
        check(run(result,output) && result.qualityRating=="FAIR" && result.recheckSectors==75 &&
            output.find("Track 14              02:37.467 - 02:38.467")!=std::string::npos &&
            output.find("Original scan         21 C2 corrections")!=std::string::npos &&
            output.find("Targeted rescan       0 C2 corrections")!=std::string::npos &&
            output.find("Uncorrectable errors  0")!=std::string::npos &&
            output.find("The drive reported corrections on the first read.")!=std::string::npos &&
            output.find("Neither read reported uncorrectable errors.")!=std::string::npos &&
            output.find("The drive may have needed no corrections,")!=std::string::npos &&
            output.find("or the counters may have been inactive.")!=std::string::npos &&
            output.find("C2 errors")==std::string::npos && output.find("C2 Errors")==std::string::npos,
            "7: track 14 distinguishes first-read corrections from a silent rescan and uncorrectable errors");
        const auto track14Log=savedLog(result);
        check(track14Log.find("#   Original scan         21 C2 corrections")!=std::string::npos &&
            track14Log.find("#   Targeted rescan       0 C2 corrections")!=std::string::npos &&
            track14Log.find("#   The drive reported corrections on the first read.")!=std::string::npos &&
            track14Log.find("C2 errors")==std::string::npos,
            "7: the saved report explains when the drive reported the corrections");

        auto unknownCU=result;
        unknownCU.cuMeasured=false;
        unknownCU.verification.Build(unknownCU,Diagnostics::BalanceLocations(disc));
        check(unknownCU.verification.text.find("Uncorrectable errors  Not measured")!=std::string::npos &&
            unknownCU.verification.text.find("Neither read")==std::string::npos,
            "7: the report cannot infer zero uncorrectable errors from an unavailable CU counter");
        disc=original;
    }
    state={};state.sectors=300000;state.c2Locations={123450};
    check(run(result,output) && state.sessions==DiscRot::AudioRanges{{0,299999},{123450,123524}} &&
        result.samples.size()==4000 && result.c2RecheckSamples.size()==1 && result.recheckSectors==75 &&
        result.totalC2==1 && result.c2RecheckTotal==0 && result.c2RecheckCompleted &&
        result.recheckStartup.firstLba==123450 && result.recheckStartup.Complete() &&
        result.recheckThroughput.sectors==75 && output.find("Recheck 100.0%  75/75")!=std::string::npos &&
        output.find("75 of 300000 audio sectors")!=std::string::npos &&
        savedLog(result).find("Verification coverage: COMPLETE (75/75")!=std::string::npos &&
        ClassifyQCheckC2Stability(result)==QCheckC2Stability::Intermittent,
        "7: one C2 window on a 300000-sector disc needs just one 75-sector verification poll");
    state={};state.sectors=1500;state.c2Locations={225,300,900};state.recheckC2=true;
    check(run(result,output) && state.sessions==DiscRot::AudioRanges{{0,1499},{225,374},{900,974}} &&
        state.stops==3 && result.c2RecheckSamples.size()==3 && result.c2RecheckCompleted &&
        AudioScanCoverage(result,true).covered==225 && result.c2RecheckSamples[2].lba==900 &&
        result.totalC2==3 && result.c2RecheckTotal==2 &&
        output.find("Replacement disc recommended")!=std::string::npos &&
        savedLog(result).find("# Replacement disc recommended")!=std::string::npos &&
        output.find("Further testing recommended")==std::string::npos &&
        ClassifyQCheckC2Stability(result)==QCheckC2Stability::Reproducible &&
        output.find("C2 corrections recurred in the same area.")!=std::string::npos &&
        output.find("225 of 1500 audio sectors in 2 flagged range")!=std::string::npos &&
        savedLog(result).find("Verification,0:12,12,900,")!=std::string::npos,
        "7: adjacent C2 windows merge and a distant flagged range keeps its original disc address");
    check(!state.recheckCacheReads.empty() &&
        std::all_of(state.recheckCacheReads.begin(),state.recheckCacheReads.end(),[](auto span) {
            return span.second<150 || (span.first>=450 && span.second<825) || span.first>=1050;
        }),"7: verification cache preparation avoids every flagged window and its read-ahead guard");
    state={};state.sectors=1501;state.c2Locations={1500};state.recheckCU=true;
    check(run(result,output) && state.sessions==DiscRot::AudioRanges{{0,1500},{1500,1500}} &&
        result.recheckSectors==1 && result.c2RecheckCompleted && result.c2RecheckTotalCU==1 &&
        result.qualityRating=="BAD" && output.find("00:20.000 - 00:20.013")!=std::string::npos,
        "7: a one-sector tail is not extended into lead-out and verification CU remains critical");
    state={};state.sectors=1500;state.c2Locations={75};state.unknownWidth=true;
    check(run(result,output) && state.pass==1 && result.unlocatedC2Windows==1 && !result.c2RecheckAttempted &&
        result.totalC2==1 && result.qualityRating=="NOT RATED" &&
        output.find("Targeted rescan       Not performed")!=std::string::npos &&
        output.find("The rescan reported no C2 corrections.")==std::string::npos &&
        savedLog(result).find("without a measured extent: 1")!=std::string::npos,
        "7: an unknown C2 extent keeps the warning and never starts a guessed or full-disc recheck");
    state={};state.sectors=1500;state.c2Locations={75,600};state.unknownWidth=true;
    check(run(result,output) && state.sessions==DiscRot::AudioRanges{{0,1499},{600,674}} &&
        result.unlocatedC2Windows==1 && !result.c2RecheckCompleted && result.totalC2==2 &&
        ClassifyQCheckC2Stability(result)==QCheckC2Stability::RecheckIncomplete,
        "7: a measured C2 interval is verified independently of another unknown interval");
    state={};state.sectors=86;state.c2Locations={75};state.boundedFailure=true;
    check(run(result,output) && state.sessions==DiscRot::AudioRanges{{0,85},{75,85}} &&
        result.samples[1].measuredSectors==0 && result.recheckSectors==11 &&
        !AudioScanCoverage(result).Complete() && result.qualityRating=="NOT RATED" &&
        ClassifyQCheckC2Stability(result)!=QCheckC2Stability::Intermittent,
        "7: a failed host read retries only its requested short interval without inventing primary coverage");
    state={};state.sectors=1500;state.c2Locations={225,900};state.silentPass=3;
    check(run(result,output) && result.silentRecheckRanges==1 && result.c2RecheckCompleted &&
        result.recheckSpeed.readbacks==4 && !result.recheckC1.RateAvailable() &&
        ClassifyQCheckC2Stability(result)==QCheckC2Stability::RecheckCountersUnverified &&
        output.find("one rescan range. Its result is uncertain.")!=std::string::npos &&
        output.find("All rescan counters were zero.")==std::string::npos &&
        savedLog(result).find("Ranges with no counter activity: 1")!=std::string::npos,
        "7: an active range cannot validate an independently restarted silent range");
    state={};state.sectors=1500;state.c2Locations={225};state.recheckCU=true;
    state.cancelPass=2;state.cancelReadback=2;
    check(!run(result,output) && result.c2RecheckTotalCU==1 && result.c2RecheckSamples.size()==1 &&
        !result.c2RecheckCompleted && state.stops==2,
        "7: cancellation in the verification speed readback retains the just-received CU");
    g_interrupt.SetInterrupted(false);
    state={};state.sectors=1500;state.c2Locations={225};state.swapOnRecheck=true;
    check(!run(result,output) && !result.c2RecheckCompleted && state.stops==2 &&
        output.find("CD QUALITY SCAN REPORT")==std::string::npos,
        "7: disc identity is checked before any recheck verdict");
    state={};state.sectors=1500;state.c2Locations={225,900};state.missingTarget=true;
    check(run(result,output) && !result.c2RecheckCompleted && result.totalC2==2 &&
        AudioScanCoverage(result,true).gapStart==900 &&
        output.find("Sectors rechecked     75/150")!=std::string::npos &&
        output.find("[CAUTION] C2 verification is incomplete.")!=std::string::npos &&
        output.find("The rescan reported no C2 corrections.")==std::string::npos &&
        savedLog(result).find("first unverified LBA 900-974")!=std::string::npos,
        "7: a missed target leaves the recheck incomplete without treating clean gaps as missing");
    state={};state.sectors=1500;state.c2Locations={900};state.c1Spike=true;
    check(run(result,output) && result.recheckC1.average==800 && result.qualityRating=="FAIR" &&
        savedLog(result).find("only to flagged areas")!=std::string::npos,
        "7: a local correction rate is displayed separately from whole-disc rates");
    state={};state.sectors=1500;state.c2Locations={225,900};state.failStopPass=2;
    check(!run(result,output) && state.pass==2 && state.closes==1 && !state.vendorCommandsAfterClose &&
        output.find("CD QUALITY SCAN REPORT")==std::string::npos,
        "7: cleanup failure between targets stops all further scans and publication");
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
    check(output.find("A fresh read from the disc could not be confirmed.")!=std::string::npos &&
        output.find("verification pass was clean")==std::string::npos &&
        output.find("The need for corrections appears intermittent.")==std::string::npos,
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
        output.find("or the counters may have been inactive.")!=std::string::npos &&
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
        output.find("The need for corrections appears intermittent.")!=std::string::npos &&
        savedLog(result).find("INTERMITTENT READ INSTABILITY")!=std::string::npos,
        "Full coverage with successful cache eviction still classifies a zero recheck as intermittent");

    state={};state.primaryC2=true;state.recheckC2=true;
    check(run(result,output) && !result.recheckStartupCacheCleared && result.c2RecheckTotal==2 &&
        output.find("Further testing recommended")!=std::string::npos &&
        savedLog(result).find("# Further testing recommended")!=std::string::npos &&
        output.find("Replacement disc recommended")==std::string::npos &&
        ClassifyQCheckC2Stability(result)==QCheckC2Stability::OverlapUnverified &&
        savedLog(result).find("OVERLAPPING WINDOWS, REPEATABILITY UNVERIFIED")!=std::string::npos,
        "Positive C2 on an unverified-cache recheck remains observed evidence in the saved report");
    state={};state.primaryC2=true;state.recheckC2=true;state.recheckCU=true;
    check(run(result,output) && !result.recheckStartupCacheCleared && result.c2RecheckTotalCU==2 &&
        output.find("Replacement disc recommended")!=std::string::npos &&
        savedLog(result).find("# Replacement disc recommended")!=std::string::npos &&
        ClassifyQCheckC2Stability(result)==QCheckC2Stability::Unrecoverable &&
        output.find("[BAD] Uncorrectable errors were detected.")!=std::string::npos &&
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

    state={};state.probeCu=true;
    check(run(result,output) && result.probe.cu==2 && !result.totalCU && result.qualityRating=="BAD" &&
        savedLog(result).find("preliminary probe: C2 corrections 0, CU 2")!=std::string::npos,
        "7: probe CU prevents a clean grade without adding it to the primary totals");
    state={};state.sectors=225;state.repeatCu=true;
    check(run(result,output) && result.samples.size()==2 && result.totalCU==3 && result.startup.cu==3 &&
        result.qualityRating=="BAD" && !AudioScanCoverage(result).Complete(),
        "7: conflicting repeat CU is retained once and never fills an unmeasured window");
    state={};state.cancelCu=true;
    check(!run(result,output) && result.totalCU==2 && !result.partialReportReady &&
        output.find("CD QUALITY SCAN REPORT")==std::string::npos,
        "7: cancel during a positive counter poll retains the warning without publishing completion");
    g_interrupt.SetInterrupted(false);
    state={};state.sectors=1500;state.failedReset=true;
    check(!run(result,output) && result.primaryResetFailed && result.partialReportReady &&
        result.samples.size()==12 && result.totalCU==2 && result.qualityRating=="BAD" &&
        savedLog(result).find("Primary pass incomplete")!=std::string::npos,
        "7: primary counter reset failure retains the last CU once and withholds completion");
    state={};state.sectors=1500;state.primaryC2=state.resetOnVerification=true;
    check(run(result,output) && result.recheckResetFailed && !result.c2RecheckCompleted &&
        result.c2RecheckSamples.size()==3 && result.c2RecheckTotalCU==2 && result.qualityRating=="BAD" &&
        savedLog(result).find("Verification Partial CU: 2")!=std::string::npos,
        "7: verification counter reset failure retains critical CU in the CSV");
    state={};state.sectors=1500;state.primaryC2=state.fasterRecheck=true;
    check(run(result,output) && ClassifyQCheckC2Stability(result)==QCheckC2Stability::ConditionsUnverified &&
        output.find("INTERMITTENT")==std::string::npos && savedLog(result).find("NOT COMPARABLE")!=std::string::npos,
        "7: different drive speeds prevent a claim of intermittent C2");
    state={};state.sectors=1500;state.primaryC2=state.c1Spike=true;
    check(run(result,output) && result.qualityRating=="POOR" && result.recheckC1.average==800 &&
        output.find("verification pass was clean")==std::string::npos &&
        output.find("Verification C1 average: 800")!=std::string::npos &&
        savedLog(result).find("Verification C1 average: 800")!=std::string::npos,
        "7: severe C1 on a C2-free verification pass is rated and reported separately");
    state={};state.tenC2=true;
    check(run(result,output) && result.qualityRating=="POOR" && result.avgC2PerSecond==10,
        "7: exactly ten C2 per second is heavy and POOR");
    state={};state.swap=true;
    check(!run(result,output) && !state.active && result.qualityRating.empty() &&
        output.find("CD QUALITY SCAN REPORT")==std::string::npos,"7: a generation change invalidates the result");
    state={};state.swapOnUnlock=true;
    check(!run(result,output) && result.qualityRating.empty() && output.find("CD QUALITY SCAN REPORT")==std::string::npos,
        "7: tray release is checked before publishing a completed verdict");
    state={};disc.mediaIdentity=MediaIdentity{1,3};
    check(!run(result,output) && !state.pass && !result.backendUnavailable,
        "7: a stale TOC fails before probing without blaming the backend");
    disc.mediaIdentity.reset();
    state={};state.pioneer=state.cdCheckComplete=state.cdConflict=true;state.cdCheckErrors=0;
    check(run(result,output) && result.pioneerCdCheckPartial && !result.pioneerCdCheckRun &&
        result.pioneerCdCheckC2Bytes==7 && result.qualityRating=="BAD" &&
        savedLog(result).find("7 bytes (worst window)")!=std::string::npos,
        "7: repeated CD Check address with conflicting data preserves the loss warning");
    state={};state.pioneer=state.cdCheckComplete=state.cdGap=true;state.cdCheckErrors=0;
    check(run(result,output) && result.pioneerCdCheckPartial && result.pioneerCdCheckC2Bytes==7 &&
        result.qualityRating=="BAD","7: positive counters after a gap cannot certify coverage or disappear");
    state={};state.pioneer=state.cdCheckComplete=state.cdLate=true;state.cdCheckErrors=0;
    check(run(result,output) && !result.pioneerCdCheckRun && output.find("address gap")!=std::string::npos,
        "7: the first 38-sector window cannot end one frame late");
    for (bool restore : {false,true}) {
        state={};state.pioneer=state.cdCheckComplete=true;state.failCdRestore=restore;state.failCdStop=!restore;
        check(!run(result,output) && state.closes==1 && !result.pioneerCdCheckRun &&
            HasPioneerCdCheckLoss(result) && output.find("CD QUALITY SCAN REPORT")==std::string::npos,
            "7: failed Pioneer stop or mode restoration closes the handle and retains loss evidence");
    }
    state={};state.pioneer=state.cdCheckComplete=true;state.cdCheckErrors=0;disc.tracks.front().startLBA=45;
    check(run(result,output) && result.pioneerCdCheckRun && !result.speedDispatched &&
        savedLog(result).find("drive controlled, no target sent")!=std::string::npos,
        "7: CD Check covers the opening pregap and describes internal speed control");
    disc.tracks.front().startLBA=0;
    state={};state.rejectTarget=true;
    check(run(result,output) && !result.speedAccepted && result.speedDispatched &&
        savedLog(result).find("failed or rejected")!=std::string::npos,"7: rejected speed request is disclosed");
    const auto oneTrack=disc;
    state={};state.sectors=150;state.mixed=false;
    disc.tracks.front().endLBA=99;
    TrackInfo second;second.trackNumber=2;second.startLBA=second.pregapLBA=100;second.endLBA=149;
    disc.tracks.push_back(second);
    state.mixed=true;
    state.primaryC2=true;
    check(run(result,output) && result.errorTracks.size()==2 && result.errorTracks.back().lastTrack==2 &&
        result.totalC2==2 && savedLog(result).find("1-2 [shared window]")!=std::string::npos,
        "7: a cross-track interval identifies both tracks and is counted only once");
    disc.tracks.back().session=2;disc.selectedSession=2;
    check(Diagnostics::QualityAudioRanges(disc)==DiscRot::AudioRanges{{100,149}},
        "7/10/26: selected session restricts the common audio plan");
    disc.leadOutLBA=120;
    check(Diagnostics::QualityAudioRanges(disc).empty(),"7/10/26: reject audio extending beyond lead-out");
    disc.leadOutLBA=150;disc.tracks[1].isAudio=false;disc.tracks[1].startLBA=90;disc.selectedSession=0;
    check(Diagnostics::QualityAudioRanges(disc).empty(),"7/10/26: reject audio overlapping data");
    disc=oneTrack;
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
    state={};state.probeCu=true;
    check(runRot(rot) && rot.qualityProbe.cu==2 && !rot.qualityCUCount &&
        output.find("Replacement disc recommended")!=std::string::npos &&
        savedLog(rot).find("# Replacement disc recommended")!=std::string::npos &&
        DiscRot::HasConfirmedFailure(rot) && !rot.history.comparable &&
        savedLog(rot).find("preliminary probe: C2 corrections 0, CU 2")!=std::string::npos,
        "10: Disc Rot retains the same separate preliminary probe warning");
    state={};state.sectors=1500;disc.leadOutLBA=1500;disc.tracks.front().endLBA=1499;
    state.c2Locations={75};state.silentRecheck=true;
    check(runRot(rot) && rot.qualityC2Count==1 && rot.qualityRecheck.limited &&
        output.find("Further testing recommended")!=std::string::npos &&
        savedLog(rot).find("# Replacement disc recommended")==std::string::npos &&
        output.find("Phase 0 C2 corrections: 1")!=std::string::npos &&
        output.find("Original scan         1 C2 correction")!=std::string::npos &&
        output.find("The drive reported corrections on the first read.")!=std::string::npos &&
        savedLog(rot).find("#   Targeted rescan       0 C2 corrections")!=std::string::npos &&
        output.find("Track 1               00:01.000 - 00:02.000")!=std::string::npos &&
        output.find("[CAUTION] All rescan counters were zero.")!=std::string::npos &&
        savedLog(rot).find("#   or the counters may have been inactive.")!=std::string::npos,
        "10: a silent targeted rescan shows the same track times and caution on screen and in CSV");
    state={};state.sectors=1500;
    state.c2Locations={75,150,900};state.recheckCU=true;
    check(runRot(rot) && state.sessions==DiscRot::AudioRanges{{0,1499},{75,224},{900,974}} &&
        rot.qualityC2Count==3 && rot.qualityCUCount==0 && rot.qualityRecheck.cu==2 &&
        rot.qualityRecheck.samples.size()==3 && rot.qualitySamples.size()==20 &&
        rot.qualityCoverage.covered==1500 && DiscRot::HasConfirmedFailure(rot) &&
        rot.rotRiskLevel=="HIGH" && output.find("C2 VERIFICATION")!=std::string::npos &&
        output.find("00:01.000 - 00:03.000")!=std::string::npos &&
        output.find("00:12.000 - 00:13.000")!=std::string::npos &&
        savedLog(rot).find("#   Sectors rechecked     225/225")!=std::string::npos &&
        savedLog(rot).find("#   [BAD] Uncorrectable errors were detected.")!=std::string::npos &&
        savedLog(rot).find(",Verification")!=std::string::npos,
        "10: Disc Rot shares the sparse C2 plan and retains critical recheck CU outside primary counts");
    state={};state.sectors=1500;state.c2Locations={75};state.unknownWidth=true;
    check(runRot(rot) && state.sessions.size()==1 && rot.qualityC2Count==1 &&
        rot.qualityRecheck.limited && rot.targeted==0 && !rot.history.comparable,
        "10: a counter of unknown extent cannot become a guessed single-sector target");
    state={};state.sectors=1500;state.c2Locations={75,900};state.failStopPass=2;
    check(!runRot(rot) && state.sessions.size()==2 && state.closes==1 && !state.vendorCommandsAfterClose &&
        !rot.totalRereadTests && output.find("Phase 1:")==std::string::npos,
        "10: a failed targeted stop prevents later vendor and audio commands");
    state={};state.sectors=1500;state.failedReset=true;disc.leadOutLBA=1500;disc.tracks.front().endLBA=1499;
    check(runRot(rot) && rot.qualityCUCount==2 && !rot.qualityScanComplete && rot.qualitySamples.size()==12 &&
        DiscRot::HasConfirmedFailure(rot),"10: reset failure preserves the final packet without completing phase zero");
    disc=originalDisc;
    state={};state.swapOnUnlock=true;
    check(!runRot(rot) && rot.history.layout.empty() && disc.tracks.empty(),
        "10: a new media generation during tray release invalidates the Disc Rot history");
    disc=originalDisc;
    state={};state.swap=true;
    check(!runRot(rot) && !rot.history.comparable,"10: a changed medium prevents publishing Disc Rot history");
    disc=originalDisc;
    disc.tracks.front().endLBA=99;
    TrackInfo data;data.trackNumber=2;data.isAudio=false;data.startLBA=data.pregapLBA=100;data.endLBA=249;
    TrackInfo last;last.trackNumber=3;last.startLBA=last.pregapLBA=250;last.endLBA=349;
    disc.tracks.push_back(data);disc.tracks.push_back(last);disc.leadOutLBA=350;
    state={};state.mixed=true;state.primaryC2=true;
    check(run(result,output) && state.sessions==DiscRot::AudioRanges{{0,99},{250,349},{0,99}} &&
        state.stops==3 && result.totalSectors==200 && result.c2RecheckCompleted &&
        result.samples.size()==4 && result.samples[1].measuredSectors==25 && result.samples[2].lba==250 &&
        output.find("Primary coverage: COMPLETE (200/200")!=std::string::npos &&
        savedLog(result).find("Verification coverage: COMPLETE (100/100")!=std::string::npos,
        "7: mixed-mode verification excludes the data track and the clean second audio range");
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
        rot.totalRereadTests==2 && rot.adaptive.cacheSectors==2 && !rot.consistencyUnverifiedSamples &&
        savedLog(rot).find("Phase 0 coverage: COMPLETE (200/200")!=std::string::npos,
        "10: Disc Rot excludes the intervening data track from hardware reads and coverage");
    state={};state.mixed=true;state.failStopPass=2;
    check(!runRot(rot) && state.closes==1 && state.stops==3 && !state.vendorCommandsAfterClose &&
        !rot.totalRereadTests,"10: stop retries are bounded and no vendor command follows a closed handle");
    state={};state.mixed=state.pioneer=state.cdCheckUnsupported=state.recheckC2=true;
    check(runRot(rot) && rot.qualityScanComplete && rot.pioneerE22Total==2 &&
        output.find("E22 elevated near end")==std::string::npos &&
        output.find("Middle avg E22/sec: unavailable")!=std::string::npos &&
        savedLog(rot).find("Middle (33-66%),,0,0")!=std::string::npos &&
        output.find("No audio in this zone")!=std::string::npos,
        "10: a missing audio zone cannot be treated as a zero-rate zone");
    state={};disc.tracks.back().pregapLBA=99;
    check(!runRot(rot) && !state.probes && !state.pass && rot.qualitySamples.empty() &&
        rot.history.sites.empty() && !rot.totalRereadTests,
        "10: invalid overlapping tracks clear prior evidence and stop before probing the drive");
    disc=originalDisc;
    state={};state.rawMediumError=true;
    check(runRot(rot) && rot.consistencyRecoveredReadFailures==1 && !rot.consistencyReadFailures &&
        !rot.recoveredReadFailures && !DiscRot::HasConfirmedFailure(rot) &&
        (rot.history.sites[0]&Diagnostics::Recovered) && rot.targeted==3 && rot.transient==1 &&
        rot.rotRiskLevel=="LOW" && rot.readabilityStatus=="RECOVERED READ FAILURES OBSERVED" &&
        output.find("RECOVERED READ FAILURES OBSERVED")!=std::string::npos &&
        savedLog(rot).find("Reread errors recovered on audio-only retry: 1")!=std::string::npos,
        "10: recovered medium errors trigger confirmation and remain in the live and saved assessment");
    state={};state.primaryCU=true;state.failStopPass=1;
    check(!runRot(rot) && state.closes==1 && !state.vendorCommandsAfterClose &&
        rot.qualitySamples.size()==2 && rot.qualityStartup.cu==1 && rot.qualityCUCount==1 &&
        rot.c1.total==8 && !rot.qualityScanComplete && !rot.c1.RateAvailable() &&
        DiscRot::QualityPhaseLimited(rot) && DiscRot::HasConfirmedFailure(rot) &&
        output.find("CU=1")!=std::string::npos && output.find("Phase 1:")==std::string::npos,
        "10: a failed quality stop retains both samples and the startup CU warning without a grade");
    state={};state.primaryC2=state.cancelOnStop=true;
    check(!runRot(rot) && rot.qualitySamples.size()==2 && rot.qualityC2Count==2 &&
        !rot.qualityScanComplete && !rot.c1.RateAvailable() && output.find("Phase 1:")==std::string::npos,
        "10: cancellation during quality cleanup retains C2 counts without grading or starting audio reads");
    g_interrupt.SetInterrupted(false);
    state={};state.pioneer=state.cdCheckComplete=state.failCdRestore=true;
    check(!runRot(rot) && state.closes==1 && rot.pioneerCdCheckPartial && !rot.pioneerCdCheckRun &&
        rot.pioneerCdCheckC2Bytes==9 && output.find("Phase 1:")==std::string::npos &&
        output.find("Pioneer CD Check cleanup failed")!=std::string::npos &&
        output.find("DATA LOSS DETECTED")<output.find("Pioneer CD Check cleanup failed") &&
        output.find("9 uncorrectable bytes")<output.find("Pioneer CD Check cleanup failed"),
        "10: Pioneer restoration failure reports measured loss and byte count before the cleanup error");
    state={};state.pioneer=state.cdCheckComplete=state.failCdRestore=true;state.cdCheckErrors=0;
    check(!runRot(rot) && state.closes==1 && rot.pioneerCdCheckPartial && !HasPioneerCdCheckLoss(rot) &&
        output.find("DATA LOSS DETECTED")==std::string::npos && output.find("Phase 1:")==std::string::npos,
        "10: Pioneer restoration failure after zero bytes withholds completion without a false loss warning");
    state={};state.pioneer=state.cdCheckComplete=state.failCdStop=true;
    check(!runRot(rot) && state.closes==1 && rot.pioneerCdCheckPartial &&
        HasPioneerCdCheckLoss(rot) && output.find("Phase 1:")==std::string::npos &&
        output.find("Pioneer CD Check cleanup failed")!=std::string::npos,
        "10: failed Pioneer CD Check cleanup retains loss evidence and prevents any subsequent audio phase");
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
    state={};state.unknownBuffer=true;
    check(runRot(rot) && rot.consistencyUnverifiedSamples==rot.totalRereadTests &&
        rot.adaptive.cacheSectors==0 && !rot.history.comparable &&
        savedLog(rot).find("Read Instability:      UNKNOWN")!=std::string::npos,
        "10: unknown drive cache cannot yield a negative instability finding in the file");

    disc.leadOutLBA=1500;disc.tracks.front().endLBA=1499;
    state={};state.floorDrive=true;
    check(runRot(rot) && !state.probes && rot.persistent==1 && rot.recurringC2==1 &&
        rot.adaptive.cacheSectors==2 && rot.confirmation.cacheSectors==3 &&
        rot.totalRereadTests==11 && rot.targeted==5 &&
        savedLog(rot).find("Phase 2 adaptive elapsed:")!=std::string::npos &&
        savedLog(rot).find("Phase 3 confirmation elapsed:")!=std::string::npos &&
        !rot.followUpLimited && rot.history.method.find("Plextor D8 C2")!=std::string::npos &&
        rot.followUpSpeeds.find("10x/10x 16x/16x 24x/24x")!=std::string::npos &&
        savedLog(rot).find("Recurring issues by sector")!=std::string::npos,
        "10: production confirmation steps above the drive floor and keeps the detected D8 transport");
    std::vector<DWORD> sampled;
    for (auto [at,flags]:rot.history.sites)
        if (flags&Diagnostics::Sampled) sampled.push_back(at);
    check(sampled==std::vector<DWORD>{0,200,400,500,600,700,800,900,1000,1200,1400},
        "10: C2 at LBA 771 increases sampling only in the middle third");
    int balanceScore=0;
    int closesAtReturn=0;
    Diagnostics::History balanceHistory;
    auto runBalance=[&](std::string& report) {
        OpticalDrive drive;drive.Open(L'D');
        std::ostringstream log;auto* original=std::cout.rdbuf(log.rdbuf());
        bool success=false;
        try {
            success=drive.CheckDiscBalance(disc,balanceScore,&report,&balanceHistory);
            closesAtReturn=state.closes; // Before the fixture's normal destructor closes the handle.
        }
        catch (...) {std::cout.rdbuf(original);throw;}
        std::cout.rdbuf(original);output=log.str();return success;
    };
    std::string balanceReport;
    auto inBoth=[&](const std::string& text) {
        return output.find(text)!=std::string::npos && balanceReport.find(text)!=std::string::npos;
    };
    // Compare speed table fields independently of column padding.
    auto speedRow=[&](const std::string& prefix) {
        std::istringstream rows(balanceReport);
        for (std::string line;std::getline(rows,line);) {
            std::istringstream fields(line);
            std::string row,field;
            while (fields>>field) {
                if (!row.empty()) row+=' ';
                row+=field;
            }
            if (row.rfind(prefix,0)==0) return true;
        }
        return false;
    };
    disc.leadOutLBA=3000;disc.tracks.front().endLBA=2999;
    state={};state.balance=state.unknownBuffer=true;
    check(!runBalance(balanceReport) && state.requests.empty() && !state.balanceReads &&
        balanceReport.find("buffer size unavailable")!=std::string::npos,
        "26: an unknown cache size stops the sweep before repeated unqualified seeks");
    state={};state.balance=true;state.bufferKB=512;
    disc.leadOutLBA=300;disc.tracks.front().endLBA=299;
    check(!runBalance(balanceReport) && state.requests.empty() && !state.balanceReads &&
        balanceReport.find("No sweep performed")!=std::string::npos,
        "26: impossible cache geometry skips all speed requests and repeated target reads");
    disc.leadOutLBA=3000;disc.tracks.front().endLBA=2999;
    auto noMediaReads=[] {
        return !state.pioneerProbes && !state.liteOnProbes && !state.probes &&
            !state.audioReads && !state.balanceReads;
    };
    state={};state.balance=true;state.rejectedSpeed=4;state.missingSpeed=8;
    check(!runBalance(balanceReport) && noMediaReads() &&
        state.requests.size()==2 && state.requests[4]==1 && state.requests[8]==1 &&
        state.speedCommands==std::vector<int>{8,0} &&
        balanceReport.find("No verified startup speed")!=std::string::npos,
        "26: no preliminary reads when neither low startup request can be verified");
    state={};state.balance=true;state.cancelStartupPoll=2;
    check(!runBalance(balanceReport) && noMediaReads() && state.requests.size()==1 &&
        state.speedCommands==std::vector<int>{4,0},
        "26: cancellation during startup restores the original setting without probing media");
    g_interrupt.SetInterrupted(false);
    state={};state.balance=true;state.forcedStartupSpeed=41;
    check(!runBalance(balanceReport) && noMediaReads() &&
        balanceReport.find("exceeds the scan limit")!=std::string::npos,
        "26: Full stops before vendor probes when the drive reports a 41x minimum");
    state={};state.balance=true;state.forcedStartupSpeed=40;
    state.spikeRequest=4;state.spikePoll=3;state.spikeKB=41*CD_SPEED_1X;
    check(!runBalance(balanceReport) && state.spinDowns==1 && !state.probes && !state.audioReads &&
        balanceReport.find("peak 7216 kB/s exceeds")!=std::string::npos,
        "26: a 40x, 40x, 41x startup stops on the peak before C2 despite a 40x rounded average");
    state={};state.balance=true;state.spikeRequest=4;state.spikeKB=7058;
    check(!runBalance(balanceReport) && noMediaReads() && state.speedPolls==1 && state.requests.size()==1 &&
        balanceReport.find("peak 7058 kB/s exceeds the scan limit of 40x (7057 kB/s)")!=std::string::npos,
        "26: Full rejects the first raw reading above 40x before an 8x fallback");
    check(balanceReport.starts_with("INCOMPLETE - Startup") && output.find("peak 7058 kB/s")!=std::string::npos &&
        balanceReport.find("Primary score")==std::string::npos && output.find("Primary score")==std::string::npos,
        "26: a stopped scan leads with the reason and never presents a numeric score");
    state={};state.balance=true;state.spikeRequest=8;
    check(!runBalance(balanceReport) && state.balanceReadsByRequest.count(4) &&
        !state.balanceReadsByRequest.count(8) && !state.requests.count(16) && state.spinDowns==1 &&
        balanceReport.find("INCOMPLETE - Timing")!=std::string::npos,
        "26: an oversized later speed stops Full before target reads");
    state={};state.balance=true;state.spikeRequest=4;state.spikePoll=6;
    check(!runBalance(balanceReport) && state.balanceReads>=2 && state.balanceReads<=3 &&
        !state.requests.count(8) && state.spinDowns==1,
        "26: a speed spike at the first timed address stops the sweep");
    state={};state.balance=true;state.spikeRequest=4;state.spikePass=2;state.spikePoll=3;
    check(!runBalance(balanceReport) && state.requests[4]==2 &&
        state.retestWarmups==1 && state.retestTimed==0 && state.spinDowns==1 &&
        balanceReport.find("INCOMPLETE - Retest")!=std::string::npos,
        "26: a spike during retest warm-up stops before timing or confirmation");
    state={};state.balance=true;state.spikeRequest=4;state.spikePass=3;state.spikePoll=3;
    check(!runBalance(balanceReport) && !state.pass &&
        balanceReport.find("INCOMPLETE - Confirmation")!=std::string::npos,
        "26: confirmation rechecks the ceiling after each address");
    for (int pass:{1,2,3}) {
        state={};state.balance=true;
        state.spikeRequest=4;state.spikePass=pass;state.spikePoll=10;state.spikeKB=352;
        const std::string label="(Track 1, ";
        const std::string event=std::string(") | ")+(pass==1 ? "primary" : pass==2 ? "retest" : "confirm")+
            " 4x speed dropped 704 -> 352 kB/s";
        check(runBalance(balanceReport) && inBoth(label) && inBoth(event) &&
            balanceReport.find("High-speed slowdowns:")==std::string::npos,
            "26: an unscored drop at a lower speed retains its phase, LBA and track time");
    }
    state={};state.balance=state.hardwareBalance=state.spikeDuringHardware=true;state.sectors=3000;
    check(!runBalance(balanceReport) && state.pass==1 && !state.polls && state.stops==1 &&
        !state.active && state.spinDowns==1 && balanceReport.find("INCOMPLETE - Hardware")!=std::string::npos,
        "26: a vendor start above the ceiling stops the session before the first poll");
    state={};state.balance=state.pioneer=state.rejectE1=state.spikeDuringCdCheck=true;
    state.radial=Radial::Good;
    check(!runBalance(balanceReport) && state.cdStarts==1 && state.cdStops==1 &&
        !state.performancePreset && balanceReport.find("INCOMPLETE - CD Check")!=std::string::npos,
        "26: Pioneer cross-check skips Performance mode and stops before the next radial sample on overspeed");
    const auto audioOnly=disc;
    data.trackNumber=1;data.startLBA=data.pregapLBA=0;data.endLBA=999;
    disc.tracks.front().trackNumber=2;disc.tracks.front().startLBA=disc.tracks.front().pregapLBA=1000;
    disc.tracks.insert(disc.tracks.begin(),data);
    state={};state.balance=state.lostC2=true;
    check(!runBalance(balanceReport) && state.c2ProbeLBA==1000 && state.probes==1 && !state.audioReads,
        "26: a leading data track is excluded from the focused C2 probe");
    disc=audioOnly;
    state={};state.balance=true;state.lostStartupPoll=3;
    check(!runBalance(balanceReport) && state.liteOnProbes==1 && !state.probes && !state.audioReads &&
        !state.balanceReads && balanceReport.find("Startup recheck")!=std::string::npos,
        "26: a lost speed after a vendor session prevents C2 and fingerprint reads");
    state={};state.balance=true;state.driftSpeed=4;
    check(!runBalance(balanceReport) && state.probes==1 && !state.audioReads && !state.balanceReads &&
        balanceReport.find("speed changed by more than 5%")!=std::string::npos,
        "26: post-C2 speed drift prevents fingerprinting and scoring");
    state={};state.balance=true;state.lostStartupPoll=5;
    check(!runBalance(balanceReport) && state.audioReads>0 && !state.balanceReads &&
        balanceReport.find("Startup recheck")!=std::string::npos,
        "26: unverified speed after fingerprinting cannot enter the timing sweep");
    state={};state.balance=state.plextorFloor=state.firstPassUnprepared=true;
    check(runBalance(balanceReport) && state.primaryReads[8].size()==151 &&
        speedRow("Retest 8x") &&
        balanceReport.find("Timing checks: LIMITED")!=std::string::npos,
        "26: an unusable first 10x pass allows the second request to establish a baseline");
    state={};state.balance=state.hardwareBalance=state.highFloor=state.settling=true;state.sectors=3000;
    const bool highScore=runBalance(balanceReport);
    check(highScore && balanceReport.find("Limited low-speed coverage")!=std::string::npos &&
        balanceReport.find("Baseline ~20x")!=std::string::npos &&
        balanceReport.find("Suggested rip setting: request")==std::string::npos &&
        balanceReport.find("Timing checks: LIMITED")!=std::string::npos,
        "26: a 20x floor permits scoring with limited low-speed coverage and no extraction advice");
    check(highScore && balanceReport.starts_with("  Lower speeds") &&
        balanceReport.find("errors through 24x\n  Wider range")!=std::string::npos &&
        balanceReport.find("errors through 39x\n")!=std::string::npos,
        "26: a high drive floor labels the lower pair and uses measured limits for both scores");
    check(highScore && state.pass==4 && state.requests[40]==3 &&
        balanceReport.find("3 distinct readbacks")!=std::string::npos &&
        balanceReport.find("Hardware checks: COMPLETE")!=std::string::npos &&
        balanceReport.find("Excluded from speed comparison")==std::string::npos,
        "26: a 40x setting settling at 39x remains comparable for hardware and confirmation");
    check(highScore && output.find("Timing ~39x [")!=std::string::npos &&
        output.find("Confirm ~39x [")!=std::string::npos &&
        output.find("Timing ~40x [")==std::string::npos && output.find("Confirm ~40x [")==std::string::npos,
        "26: progress follows the first settled reading in timing and confirmation");
    state={};state.balance=state.hardwareBalance=state.plextorFloor=state.vendorShift=true;state.sectors=3000;
    state.spikeRequest=4;state.spikePass=2;state.spikePoll=4;state.spikeKB=0;
    const bool shifted=runBalance(balanceReport);
    check(shifted && output.find("Hardware ~16x (unstable) |")!=std::string::npos &&
        output.find("Hardware ~24x |")==std::string::npos &&
        speedRow("Hardware 24x -- 2816-4224 28") && balanceReport.find("Hardware checks: LIMITED")!=std::string::npos &&
        balanceReport.find("speed unavailable or changed after scan start")!=std::string::npos,
        "26: a 24x to 16x change on entering vendor mode is visible live and the pass remains unrated");
    const std::string lostRetest="Retest excluded - 4x requested, missing or invalid speed readback";
    check(shifted && output.find(lostRetest)<output.find("Confirming ") &&
        output.find(lostRetest)==output.rfind(lostRetest) && speedRow("Retest 4x -- 1760 3") &&
        balanceReport.find(lostRetest)!=std::string::npos && balanceReport.find("Timing checks: LIMITED")!=std::string::npos &&
        balanceReport.find("Suggested rip setting: request")==std::string::npos,
        "26: a lost retest readback is explained before confirmation and in the saved results");
    state={};state.balance=state.hardwareBalance=state.plextorFloor=true;state.sectors=3000;
    state.audioRateReadback=true;
    const bool scanCompleted=runBalance(balanceReport);
    std::istringstream savedRows(balanceReport);
    std::string audioRow,wideRow;
    std::getline(savedRows,audioRow);
    std::getline(savedRows,wideRow);
    check(scanCompleted && audioRow.starts_with("  Primary score") &&
        audioRow.find(" "+std::to_string(balanceScore)+" / 100 (")!=std::string::npos &&
        audioRow.ends_with("errors through 16x") && wideRow.starts_with("  Wider range") &&
        wideRow.ends_with("errors through 40x") && balanceReport.find('\x1b')==std::string::npos &&
        balanceReport.find("Timing speeds: 10x, 16x, 24x, 32x, 40x")!=std::string::npos,
        "26: the plain-text report opens with adjacent audio and wider scores and their error limits");
    const auto resultStart=output.find("  DISC BALANCE  |");
    check(resultStart!=std::string::npos &&
        std::count(output.begin()+resultStart,output.end(),'\n')<=12 &&
        output.find("Timed site/speed pairs: 250/250")!=std::string::npos &&
        output.find("Prepared audio comparisons: ")!=std::string::npos &&
        output.find("Technical evidence")==std::string::npos &&
        output.find("Raw hardware samples")==std::string::npos &&
        output.find("Read timing ---")==std::string::npos &&
        output.find("Score calculation")==std::string::npos &&
        balanceReport.find("Score calculation")<balanceReport.find("Read timing ---") &&
        balanceReport.find("Read timing ---")<balanceReport.find("Technical evidence") &&
        balanceReport.find("Technical evidence")<balanceReport.find("Raw hardware samples") &&
        balanceReport.find("Raw hardware samples")<balanceReport.find("Phase,RequestX,LBA") &&
        balanceReport.find("Phase,RequestX,LBA")!=std::string::npos,
        "26: a clean result fits twelve lines while the saved file retains score math and raw evidence");
    auto coloredRow=[](const std::string& row) -> std::string {
        if (row.empty()) return {};
        const auto color=row.find("(GOOD)")!=std::string::npos ? Console::Color::Green :
            row.find("(FAIR)")!=std::string::npos ? Console::Color::Yellow : Console::Color::Red;
        std::ostringstream colored;
        auto* original=std::cout.rdbuf(colored.rdbuf());
        Console::SetColor(color);
        std::cout<<row<<"\n";
        Console::Reset();
        std::cout.rdbuf(original);
        return colored.str();
    };
    const auto pair=coloredRow(audioRow)+coloredRow(wideRow);
    check(!pair.empty() && output.find(pair)!=std::string::npos && output.find(pair)>output.find("DISC BALANCE") &&
        output.find(audioRow)==output.rfind(audioRow) && output.find(wideRow)==output.rfind(wideRow) &&
        output.find(pair+"  Timing speeds:")!=std::string::npos,
        "26: grade colors apply to adjacent result lines and reset before the remaining summary");
    check(output.find("~10x (4x requested)")!=std::string::npos &&
        output.find("~10x (8x requested) - duplicate, skipped")!=std::string::npos &&
        output.find("command accepted")==std::string::npos && output.find("Request/reported speeds")==std::string::npos &&
        output.find("Drive speed checks")==std::string::npos &&
        balanceReport.find("Drive speed checks")>balanceReport.find("Score calculation") &&
        balanceReport.find("Drive speed checks")!=std::string::npos && balanceReport.find("1764-1764")==std::string::npos,
        "26: live output identifies adjustments and skipped speeds, with raw readings only in the file");
    check(scanCompleted && state.pass==5 && state.stops==5 &&
        !state.balanceReadsByRequest.count(8) && state.requests[8]==1 && state.requests.count(40),
        "26: duplicate 10x sweeps are skipped and 40x is always requested");
    check(scanCompleted && state.metadataQueries==1 && state.firstProbeSpeed==4 &&
        state.firstProbePolls==2 && !state.primaryReads[4].empty() &&
        !state.speedCommands.empty() && state.speedCommands.back()==0 && std::all_of(state.speedCommands.begin(),state.speedCommands.end()-1,
            [](int speed){return speed>0 && speed<=40;}) &&
        speedRow("Startup 4x ~10x 1764 2 adjusted"),
        "26: Full confirms the Plextor floor before media reads, reuses 4x and restores speed once");
    // Confirmation size is adaptive. Check the primary sweeps independently
    // of the host scheduler's effect on the number of timing outliers.
    bool ordered=state.primaryReads.size()==5;
    for(const auto& [setting,reads]:state.primaryReads) {
        std::map<DWORD,int> counts;
        for(DWORD at:reads) ++counts[at];
        if (setting!=4) --counts[0]; // One additional untimed target at the start of each new speed.
        ordered&=std::is_sorted(reads.begin(),reads.end()) && counts.size()==50 &&
            std::all_of(counts.begin(),counts.end(),[](const auto& entry){return entry.second==3;});
    }
    check(ordered && state.retestWarmups==1 && state.retestTimed==30 &&
        balanceReport.find("Untimed speed warm-up reads: 8")!=std::string::npos,
        "26: Full preserves three timed reads per address after a single warm-up per new pass");
    check(balanceReport.find("Full scan, drive buffer")!=std::string::npos &&
        speedRow("Timing 8x ~10x 1764 2 adjusted - duplicate, skipped") &&
        balanceReport.find("duplicate, skipped")!=std::string::npos &&
        balanceReport.find("PARTIAL SPEED COVERAGE")==std::string::npos,
        "26: the report distinguishes a skipped duplicate from an unverified speed");
    state={};state.balance=state.hardwareBalance=state.hardwareClamp=true;state.sectors=3000;
    check(runBalance(balanceReport) && state.pass==5 && state.stops==5 &&
        speedRow("Hardware 24x ~16x") &&
        balanceReport.find("duplicate, skipped")!=std::string::npos &&
        balanceReport.find("Hardware checks: LIMITED")!=std::string::npos &&
        balanceReport.find("Suggested rip setting: request")==std::string::npos,
        "26: a duplicate that arises only during hardware checks cannot support extraction advice");
    state={};state.balance=true;state.rejectedSpeed=4;state.missingSpeed=24;state.driftSpeed=32;state.missingTopSpeed=true;
    check(runBalance(balanceReport) && !state.balanceReadsByRequest.count(4) &&
        output.find("Timed site/speed pairs: 100/150")!=std::string::npos &&
        output.find("Excluded 24x request: no pass started")!=std::string::npos &&
        output.find("Excluded 32x request: speed unverified, 0/50 usable")!=std::string::npos &&
        !state.balanceReadsByRequest.count(24) && state.balanceReadsByRequest[32]>=3 && state.balanceReadsByRequest[32]<=4 &&
        balanceReport.find("4x requested, speed command failed")!=std::string::npos &&
        balanceReport.find("missing or invalid speed readback")!=std::string::npos &&
        balanceReport.find("speed changed by more than 5%")!=std::string::npos &&
        speedRow("Retest 8x") &&
        balanceReport.find("Timing checks: LIMITED")!=std::string::npos &&
        balanceReport.find("Suggested rip setting: request")==std::string::npos,
        "26: rejects failed commands, skips missing speed, stops drift and retests a verified fallback baseline");
    check(balanceReport.starts_with("  Primary score") &&
        balanceReport.find("Wider range")==std::string::npos &&
        output.find("Wider range")==std::string::npos,
        "26: two qualified speeds through 16x do not produce a redundant wider score");
    check(state.firstProbeSpeed==8 && state.firstProbePolls==2 && state.requests[4]==1 &&
        !state.primaryReads[8].empty() && speedRow("Startup 8x"),
        "26: a rejected 4x starts media probes only after a verified 8x fallback");
    disc.leadOutLBA=1500;disc.tracks.front().endLBA=1499;
    state={};state.balance=true;state.lostC2=true;
    check(!runBalance(balanceReport) && state.balanceReads==0 && state.probes==1 &&
        output.find("requires READ CD C2")!=std::string::npos,
        "26: a negative capability probe prevents stale C2 attempts on a drive without vendor scanning");
    state={};state.balance=state.oneBadPass=true;
    check(runBalance(balanceReport) && balanceScore==18 && balanceHistory.score==18 &&
        inBoth("Failed read attempts: 50 ") && inBoth("Primary read deductions: 100 -> 18 (worst pass)"),
        "26: 50 failures in one pass are counted once");
    state={};state.balance=true;state.failBalanceRepeats=true;
    check(runBalance(balanceReport) && state.balanceReads>930 && state.probes==1 &&
        balanceReport.find("Failed read attempts: 300")!=std::string::npos &&
        balanceReport.find("Suggested rip setting: NOT ESTABLISHED - failed read attempts")!=std::string::npos &&
        balanceReport.find("Suggested rip setting: request")==std::string::npos,
        "26: one failed repeat at every sample survives production aggregation and blocks extraction advice");
    check(balanceReport.find("READ CD C2 pointers reported")==std::string::npos &&
        output.find("Failed read attempts: 300")!=std::string::npos &&
        balanceScore==3 && balanceHistory.score==3 &&
        output.find("3 / 100 (POOR)")!=std::string::npos &&
        output.find("Timed site/speed pairs: 300/300  |  Primary read failures: 300/905")!=std::string::npos &&
        output.find("Worst pass: 50/150 reads failed")!=std::string::npos &&
        inBoth("Primary read deductions: 100 -> 18 (worst pass) -> 3 (250 more failed reads)") &&
        balanceReport.find("Wider read deductions: 100 -> 18 (worst pass) -> 3 (250 more failed reads)")!=std::string::npos,
        "26: failed-transfer C2 buffers are excluded while failure counts reach both reports");
    for (int speed:{8,40}) {
        state={};state.balance=true;state.failWholePass=speed;
        const auto excluded="Excluded "+std::to_string(speed)+"x request: 0/50 timed";
        check(runBalance(balanceReport) && balanceScore==0 && balanceHistory.score==0 &&
            output.find("Timed site/speed pairs: 250/300")!=std::string::npos &&
            balanceReport.find("Timed site/speed pairs: 250/300")!=std::string::npos &&
            output.find(excluded)!=std::string::npos && balanceReport.find(excluded)!=std::string::npos &&
            output.find("Worst pass: 151/151 reads failed")!=std::string::npos &&
            output.find("Suggested rip setting: request")==std::string::npos,
            "26: a completely failed pass remains in the denominator and limits both results even at the top speed");
    }
    state={};state.balance=true;state.failBalanceRetest=true;
    check(runBalance(balanceReport) && balanceScore==0 && state.retestWarmups==1 && state.retestTimed==30 &&
        output.find("Failed follow-up reads: 31")!=std::string::npos && balanceReport.find("Failed read attempts: 31")!=std::string::npos &&
        balanceReport.find("Suggested rip setting: NOT ESTABLISHED - failed read attempts")!=std::string::npos,
        "26: final timing re-test failures also survive a successful initial sweep");
    check(output.find("Retest excluded - 0 matched address pairs, 5 required")!=std::string::npos &&
        balanceReport.find("Retest excluded - 0 matched address pairs, 5 required")!=std::string::npos,
        "26: too few comparable read pairs are distinct from loss of the retest speed");
    state={};state.balance=true;state.failEviction=true;
    check(!runBalance(balanceReport) && state.balanceReads==905 &&
        balanceReport.find("balance score unavailable")!=std::string::npos &&
        balanceReport.find("Cache eviction unconfirmed: 905")!=std::string::npos,
        "26: failed cache preparation preserves evidence and withholds a balance grade");
    disc.leadOutLBA=3000;disc.tracks.front().endLBA=2999;
    state={};state.balance=state.hardwareBalance=true;state.sectors=3000;
    state.audioRateReadback=true;
    state.primaryCU=true;state.missingPoll=12;
    check(runBalance(balanceReport) && state.pass==6 && state.stops==6 &&
        output.find("1800/1875")!=std::string::npos &&
        output.find("Hardware checks: LIMITED")!=std::string::npos &&
        balanceReport.find("Hardware checks: LIMITED")!=std::string::npos &&
        balanceReport.find("Hardware coverage: INCOMPLETE (1800/1875")!=std::string::npos &&
        balanceReport.find("Hardware coverage: COMPLETE (1875/1875")!=std::string::npos &&
        balanceReport.find("Hardware CU observed: 1")!=std::string::npos,
        "26: a missing Plextor target sample keeps startup CU and permits later independent passes");
    check(state.pass==6 && state.requests[40]==3 &&
        speedRow("Hardware 40x ~40x 7056"),
        "26: Full accepts 7056 kB/s during timing, confirmation and hardware");
    // Replay the PX-891SAF PLUS Full scan that stopped at its first 40x reading.
    state={};state.balance=state.hardwareBalance=state.plextorFloor=state.audioRateReadback=true;
    state.bufferKB=512;state.sectors=299110;
    disc.leadOutLBA=state.sectors;disc.tracks.front().endLBA=state.sectors-1;
#ifdef OPTISCAN_SIMULATED_BALANCE
    auto radialDisc=[&] {
        state={};
        state.balance=state.radialTimes=true;
        state.bufferKB=512;
        state.sectors=disc.leadOutLBA;
    };
    auto setLength=[&](DWORD sectors) {
        disc.leadOutLBA=sectors;
        disc.tracks.front().endLBA=sectors-1;
        radialDisc();
    };
    setLength(230100);
    state.localRates=state.initialInnerRate=state.primaryCap=true;
    check(runBalance(balanceReport) && state.primaryReads[16].size()==151 && balanceScore==35 &&
        balanceReport.find("Sample C2 pointers: 62000")!=std::string::npos &&
        balanceReport.find("Suggested rip setting: request")==std::string::npos,
        "26: a 16x CAV pass starting at 8x is measured and exposes all 62000 C2 pointers");
    for (WORD peak:{WORD{2823},WORD{2824}}) {
        setLength(299110);
        state.localRates=state.primaryCap=true;
        state.outer16=peak;
        const bool within=peak==2823;
        check(runBalance(balanceReport) && balanceScore==35 && balanceHistory.score==35 &&
            balanceReport.find(within ? "READ CD errors through 16x" : "READ CD errors through 8x")!=std::string::npos &&
            balanceReport.find("Sample C2 pointers: 62000")!=std::string::npos &&
            balanceReport.find("Peak 100.00 pointers/read")!=std::string::npos &&
            balanceReport.find("C2 limit across both scores: 35")!=std::string::npos &&
            balanceReport.find("Wider range       35 / 100 (POOR)")!=std::string::npos,
            within ? "26: rounding a projected 2823 to 2824 retains 16x primary C2 evidence" :
                "26: a real 2824 readback stays above 16x while widespread C2 still limits both scores");
    }
    setLength(299110);
    state.allCav=state.hardwareBalance=state.probeMovesHead=true;
    check(runBalance(balanceReport) && balanceScore==100 && balanceHistory.comparable &&
        state.primaryReads[4].size()==150 && speedRow("Timing 4x ~4x"),
        "26: an unlocated LiteOn seek to LBA 224 can be verified by the subsequent full CAV trace");
    setLength(8400);
    state.localRates=true;
    check(runBalance(balanceReport) && balanceHistory.comparable && balanceScore==100 &&
        speedRow("Confirmation 40x ~40x") && balanceReport.find("Timing checks: COMPLETE")!=std::string::npos,
        "26: eight interior confirmation sites reuse the verified CAV geometry on short discs");
    setLength(299110);
    state.allCav=state.hardwareBalance=state.plextorFloor=true;
    check(runBalance(balanceReport) && state.pass==5 && state.stops==5 && balanceHistory.comparable &&
        state.primaryReads.size()==6 && balanceReport.find("duplicate after sampling")!=std::string::npos &&
        balanceReport.find("Hardware checks: COMPLETE")!=std::string::npos &&
        balanceReport.find("Suggested rip setting: request 40x")!=std::string::npos,
        "26: a shared local 10x floor is counted once during the vendor sweep");
    for (double velocity:{1.2,1.3,1.4}) {
        setLength(270000);
        state.velocity=velocity;
        state.allCav=state.hardwareBalance=true;
        check(runBalance(balanceReport) && balanceScore==100 && balanceHistory.comparable &&
            state.primaryReads[40].size()==151 && balanceReport.find("Timing checks: COMPLETE")!=std::string::npos,
            "26: valid 1.20 to 1.40 m/s disc geometry survives the entire CAV workflow");
    }
    setLength(299110);
    for (bool local:{false,true}) {
        radialDisc();
        state.localRates=local;
        check(runBalance(balanceReport) && balanceScore==100 && balanceHistory.comparable &&
            balanceReport.find("Timing checks: COMPLETE")!=std::string::npos &&
            balanceReport.find("Suggested rip setting: request 40x")!=std::string::npos &&
            balanceReport.find("CLV-like")!=std::string::npos && balanceReport.find("CAV-like")!=std::string::npos &&
            (balanceReport.find("local CAV, outer equivalent")!=std::string::npos)==local,
            local ? "26: local CAV kB/s follows radius through timing and confirmation without a penalty" :
                    "26: fixed readbacks with flat, CLV-like and CAV-like timing give clean scaling and jitter");
    }
    radialDisc();
    state.localRates=state.hardwareBalance=true;
    check(runBalance(balanceReport) && balanceReport.find("Hardware checks: COMPLETE")!=std::string::npos &&
        balanceReport.find("matched at local CAV rate")!=std::string::npos,
        "26: a stable hardware window matches the local speed predicted by a full CAV sweep");
    radialDisc();
    state.allCav=state.hardwareBalance=state.pioneer=true;
    state.radial=Radial::Good;
    check(runBalance(balanceReport) && balanceScore==100 && balanceHistory.comparable &&
        balanceReport.find("Timing checks: COMPLETE")!=std::string::npos &&
        balanceReport.find("Hardware checks: COMPLETE")!=std::string::npos &&
        balanceReport.find("RadiusMm,EndKBps")!=std::string::npos &&
        balanceReport.find("Baseline retest: 10 paired locations")!=std::string::npos &&
        balanceReport.find("Pioneer CD Check: no uncorrectable bytes")!=std::string::npos &&
        state.cdStops>100 && speedRow("CD Check 4x ~4x"),
        "26: CAV at every setting qualifies the startup, ten paired retests and Pioneer radial checks");
    setLength(345426);
    for (int extra:{0,1,2}) {
        radialDisc();
        state.plextorFloor=state.audioRateReadback=state.confirmationFaults=state.slowBalanceRepeats=true;
        state.edgeMismatch=extra==1;
        state.oneTargetFault=extra==2;
        check(runBalance(balanceReport) && balanceScore==(extra==0 ? 27 : extra==1 ? 24 : 25) &&
            balanceHistory.score==balanceScore && inBoth(extra ? "Worst pass: 4/34" : "Worst pass: 4/25") &&
            inBoth("scored against 25 planned reads"),
            "26: expanding confirmation after an extra mismatch or failed read lowers an already low score");
    }
    for (bool warmup:{true,false}) {
        radialDisc();
        state.plextorFloor=state.audioRateReadback=true;
        state.warmupDissent=warmup;
        state.recoveredDissent=!warmup;
        check(runBalance(balanceReport) && balanceScore==(warmup ? 90 : 73) &&
            inBoth("Prepared audio comparisons: ") && inBoth("Audio differed outside prepared comparisons at 1 additional LBA") &&
            inBoth("audio mismatch at 1 LBA") && inBoth("LBA 0 (Track 1, 00:00.000)"),
            "26: warm-up and recovered cross-speed mismatches remain separate from prepared comparisons");
    }
    radialDisc();
    state.plextorFloor=state.audioRateReadback=state.edgeDrops=true;
    check(runBalance(balanceReport) && balanceScore==66 && balanceHistory.score==66 &&
        !balanceHistory.comparable && balanceReport.find("Timed site/speed pairs: 150/300")!=std::string::npos &&
        balanceReport.find("speed dropped ~24x to ~16x at LBA 306810")!=std::string::npos &&
        balanceReport.find("speed dropped ~32x to ~16x at LBA 325886")!=std::string::npos &&
        balanceReport.find("speed dropped ~40x to ~32x at LBA 325886")!=std::string::npos &&
        balanceReport.find("High-speed slowdowns: timing score 100 -> 66")!=std::string::npos &&
        output.find("66 / 100 (FAIR)")!=std::string::npos &&
        balanceReport.find("Suggested rip setting: request")==std::string::npos,
        "26: PX-891SAF PLUS outer drops reduce even perfect timing and reach screen, file and history");
    {
        const auto singleTrack=disc;
        // The final four TOC starts of the 30-track scan. The cache
        // command starts 448 sectors before the affected timing site.
        for (DWORD start:{299613UL,310384UL,321248UL,334764UL}) {
            disc.tracks.back().endLBA=start-122;
            auto& next=disc.tracks.emplace_back();
            next.trackNumber=25+static_cast<int>(disc.tracks.size());
            next.startLBA=start;
            next.pregapLBA=start-121;
            next.endLBA=disc.leadOutLBA-1;
        }
        radialDisc();
        state.plextorFloor=state.audioRateReadback=state.edgeDrops=state.edgeCacheError=true;
        check(runBalance(balanceReport) && balanceScore==59 && balanceHistory.score==59 &&
            inBoth("Primary read deductions: 66 -> 59 (preparation/probe failures)") &&
            inBoth("speed dropped ~24x to ~16x at LBA 306810 (Track 27, 01:35.960)") &&
            inBoth("speed dropped ~32x to ~16x at LBA 325886 (Track 29, 01:01.840)") &&
            inBoth("speed dropped ~40x to ~32x at LBA 325886 (Track 29, 01:01.840)") &&
            inBoth("Cache eviction at LBA 325438 (Track 29, 00:55.867): medium error, sense 3/11/5") &&
            balanceReport.find("32x at LBA 325886 (Track 29, 01:01.840): 5645 -> 2823")!=std::string::npos &&
            balanceReport.find("EndKBps,Track,TrackTime")!=std::string::npos &&
            balanceReport.find(",5645,29,01:01.840")!=std::string::npos,
            "26: display each drop and the actual failed cache LBA with track-relative times in both outputs");
        radialDisc();
        state.plextorFloor=state.audioRateReadback=state.edgeDrops=state.edgeCacheError=state.edgeMismatch=true;
        check(runBalance(balanceReport) && balanceScore==53 && balanceHistory.score==53 &&
            inBoth("Primary read deductions: 66 -> 59 (preparation/probe failures) -> 53 (audio mismatch at 1 LBA)") &&
            inBoth("LBA 297446") && inBoth("primary 24x audio differed") &&
            balanceReport.find("Distinct audio mismatch LBAs: 1 | keep 90%")!=std::string::npos &&
            balanceReport.find("Primary score = 53")!=std::string::npos &&
            inBoth("Suggested rip setting: NOT ESTABLISHED"),
            "26: a mismatch on an excluded speed further reduces the score after slowdowns and a failed cache read");
        disc=singleTrack;
    }
    setLength(299110);
    state.localRates=state.rateJump=true;
    check(runBalance(balanceReport) && !balanceHistory.comparable && balanceScore<100 &&
        balanceReport.find("High-speed slowdowns:")!=std::string::npos &&
        balanceReport.find("PARTIAL SPEED COVERAGE")!=std::string::npos &&
        balanceReport.find("Suggested rip setting: request")==std::string::npos,
        "26: an unexplained local rate drop excludes the speed and blocks advice");
    for (WORD spike:{WORD{0},WORD{7058}}) {
        radialDisc();
        state.localRates=true;
        state.spikeRequest=32;
        state.spikePoll=43; // All three regions were sampled before the bad poll.
        state.spikeKB=spike;
        const bool completed=runBalance(balanceReport);
        if (spike)
            check(!completed && state.spinDowns==1 && !state.requests.count(40) &&
                balanceReport.find("peak 7058 kB/s exceeds")!=std::string::npos &&
                balanceReport.find("Primary score")==std::string::npos,
                "26: raw overspeed still aborts a well-established local CAV pass");
        else
            check(completed && !balanceHistory.comparable &&
                balanceReport.find("Excluded 32x request: speed unverified")!=std::string::npos &&
                balanceReport.find("High-speed slowdowns:")==std::string::npos && balanceScore==100 &&
                balanceReport.find("Suggested rip setting: request")==std::string::npos,
                "26: a missing local reading disqualifies the entire CAV pass");
    }
    radialDisc();
    state.localRates=state.slowBalanceRepeats=true;
    check(runBalance(balanceReport) && balanceScore==60 &&
        output.find("Peak repeat delay (RMS): 50.0% at ~16x")!=std::string::npos,
        "26: CAV correction never erases slow repeats at a single location");
    radialDisc();
    state.localRates=state.failBalanceRepeats=true;
    check(runBalance(balanceReport) && balanceScore==3 &&
        output.find("Primary read failures: 300/905")!=std::string::npos,
        "26: 300 failed reads still reduce the score on a smooth radial sweep");
    state={};state.balance=state.hardwareBalance=state.plextorFloor=state.audioRateReadback=true;
    state.bufferKB=512;state.sectors=disc.leadOutLBA;
#endif
    const bool fullCompleted=runBalance(balanceReport);
    check(fullCompleted && speedRow("Timing 4x ~10x 1764 55") &&
        speedRow("Timing 8x ~10x 1764 53 adjusted - duplicate after sampling") &&
        speedRow("Timing 16x ~16x 2823 53") && speedRow("Timing 24x ~24x 4234 53") &&
        speedRow("Timing 32x ~32x 5645 53") && speedRow("Timing 40x ~40x 7057 53") &&
        state.primaryReads[40].size()==151 && state.primaryReads.size()==6,
        "26: Full completes all 50 addresses at the Plextor's reported 7057 kB/s");
    check(fullCompleted && state.requests[40]==3 && state.pass==5 && state.stops==5 &&
        speedRow("Confirmation 40x ~40x 7057") && speedRow("Hardware 40x ~40x 7057 28") &&
        balanceReport.find("Hardware checks: COMPLETE")!=std::string::npos &&
        balanceReport.find("errors through 40x")!=std::string::npos &&
        output.find("Wider range")!=std::string::npos,
        "26: Full confirms and hardware-scans 7057 kB/s and publishes the wider score");
    state={};state.balance=state.hardwareBalance=state.plextorFloor=state.audioRateReadback=true;
    state.bufferKB=512;state.sectors=disc.leadOutLBA;state.lowerHardwareOnly=true;
    const bool lowerOnly=runBalance(balanceReport);
    check(lowerOnly && state.pass==2 && state.stops==2 && state.primaryReads[40].size()==151 &&
        speedRow("Timing 40x ~40x 7057 53") &&
        balanceReport.find("hardware errors through 16x\n  Wider range")!=std::string::npos &&
        balanceReport.find("Wider score =")==std::string::npos &&
        balanceReport.find("errors through 40x")==std::string::npos && output.find("errors through 40x")==std::string::npos,
        "26: 40x timing with hardware only through 16x never implies 40x error coverage");
    const std::string missing="Hardware error coverage incomplete at timing speeds: 24x, 32x, 40x";
    check(lowerOnly && balanceReport.find(missing)!=std::string::npos && output.find(missing)!=std::string::npos &&
        balanceReport.find("N/A  |  no wider error coverage")!=std::string::npos &&
        output.find("N/A  |  no wider error coverage")!=std::string::npos &&
        balanceReport.find("Only the error range changes")==std::string::npos &&
        balanceReport.find("Suggested rip setting: request")==std::string::npos,
        "26: the screen and report identify the missing hardware passes and withhold unsupported results");
    disc.leadOutLBA=3000;disc.tracks.front().endLBA=2999;
    state={};state.balance=state.hardwareBalance=state.pioneer=true;state.sectors=3000;
    state.primaryC2=true;state.missingPoll=10;state.radial=Radial::StartRejected;
    check(runBalance(balanceReport) && state.pass==6 && state.stops==6 &&
        balanceReport.find("Hardware coverage: INCOMPLETE (1800/1875")!=std::string::npos &&
        balanceReport.find("E22 observed total: 15")!=std::string::npos &&
        output.find("Sampling checks: COMPLETE")==std::string::npos &&
        balanceReport.find("Suggested rip setting: request")==std::string::npos &&
        balanceReport.find("Hardware CU observed")==std::string::npos &&
        balanceReport.find("hardware C2 corrections reported in an unrated pass")==std::string::npos,
        "26: missing Pioneer startup coverage withholds the target grade and retains E22 separately");
    check(state.metadataQueries==1 && state.firstProbeSpeed==4 && state.firstProbePolls==2 &&
        state.requests.count(40) && state.requests.rbegin()->first==40 &&
        speedRow("Startup 4x ~4x"),
        "26: Pioneer Full starts at verified 4x and keeps the 40x request limit");
    auto setup=[&] {
        state={};state.balance=true;state.sectors=3000;
        state.hardwareBalance=state.pioneer=true;
        state.radial=Radial::Good;
    };
    auto withheld=[&] {return balanceReport.find("Suggested rip setting: request")==std::string::npos;};
    setup();state.radial=Radial::StopFailure;
    check(!runBalance(balanceReport) && closesAtReturn==1 && state.cdStops==1 && !state.spinDowns &&
        balanceReport.find("Pioneer CD Check cleanup failed")!=std::string::npos &&
        balanceReport.find("Primary score")==std::string::npos && withheld(),
        "26: failed radial stop closes the drive, retains a limited report and fails the batch step");
    setup();state.radialShift=true;
    check(runBalance(balanceReport) && !state.cdStarts && closesAtReturn==0 &&
        balanceReport.find("baseline speed mismatch")!=std::string::npos && withheld(),
        "26: a stable 24x radial readback cannot substitute for the verified 4x baseline");
    setup();state.pioneerQuiet=true;state.radial=Radial::StartRejected;
    check(runBalance(balanceReport) && state.cdStarts==1 && !closesAtReturn && withheld() &&
        balanceReport.find("Pioneer C1 activity unverified")!=std::string::npos &&
        balanceReport.find("Score basis: READ CD")!=std::string::npos,
        "26: E22 alone cannot qualify a quiet baseline, ordinary unsupported CD Check remains optional");
    setup();state.pioneer=false;state.balanceC2=state.silentRecheck=true;
    check(runBalance(balanceReport) && inBoth("C2 VERIFICATION (4x requested)") &&
        inBoth("Track 1               ") && inBoth("Targeted rescan       0 C2 corrections") &&
        inBoth("The drive reported corrections on the first read.") &&
        inBoth("Further testing recommended") && !inBoth("Replacement disc recommended") &&
        inBoth("Neither read reported uncorrectable errors.") &&
        inBoth("[CAUTION] All rescan counters were zero.") &&
        inBoth("or the counters may have been inactive.") && withheld(),
        "26: an all-zero verification keeps its speed and the same caution in both reports");
    setup();state.pioneer=false;state.balanceC2=state.recheckCU=true;
    check(runBalance(balanceReport) && state.sessions.size()>2 &&
        state.sessions[1].first==state.sessions[0].first+825 &&
        state.sessions[1].second==state.sessions[1].first+74 &&
        inBoth("C2 VERIFICATION (4x requested)") && inBoth("Original scan         1 C2 correction") &&
        inBoth("Targeted rescan       0 C2 corrections") && inBoth("0 original, 1 on rescan") &&
        balanceReport.find("Neither read reported uncorrectable errors.")==std::string::npos &&
        output.find("Neither read reported uncorrectable errors.")==std::string::npos &&
        inBoth("Replacement disc recommended") && !inBoth("Further testing recommended") &&
        inBoth("[BAD] Uncorrectable errors were detected.") && inBoth("Hardware CU observed: 1") && withheld() &&
        balanceReport.find(",Verification,1,")!=std::string::npos,
        "26: Disc Balance rechecks only the flagged interval at that speed and retains CU separately");
    setup();state.pioneer=false;state.balanceC2=state.failRecheckReset=true;
    check(runBalance(balanceReport) && state.pass==2 && state.stops==2 &&
        inBoth("Hardware CU observed: 2") && inBoth("Counter reset failed.") &&
        inBoth("Hardware checks: LIMITED") && withheld(),
        "26: a final targeted reset failure preserves CU and halts later hardware speeds");
    setup();state.pioneer=false;state.balanceC2=state.extremeRecheck=true;
    check(!runBalance(balanceReport) && state.pass==2 && state.polls==0 && state.stops==2 &&
        balanceReport.find("above the mode limit")!=std::string::npos && withheld(),
        "26: a targeted restart above the balance ceiling stops before its first sector");
    setup();state.pioneer=false;state.balanceC2=true;state.failStopPass=2;
    check(!runBalance(balanceReport) && state.pass==2 && closesAtReturn==1 && !state.vendorCommandsAfterClose &&
        balanceReport.find("C2 verification cleanup failed")!=std::string::npos && withheld(),
        "26: a failed C2 recheck stop closes the drive and cancels all higher speeds");
    setup();state.pioneer=false;state.bridgeSpeed=true;
    check(runBalance(balanceReport) && balanceReport.find("Hardware checks: LIMITED")!=std::string::npos && withheld(),
        "26: 704 timing, 760 startup and 732 active exceed the joint five percent tolerance");
    setup();state.pioneer=false;state.primaryCU=true;state.failStopPass=1;
    check(!runBalance(balanceReport) && closesAtReturn==1 && state.stops==2 && !state.vendorCommandsAfterClose && withheld() &&
        balanceReport.find("Hardware CU observed: 1")!=std::string::npos &&
        output.find("Hardware CU observed: 1")!=std::string::npos,
        "26: failed LiteOn cleanup keeps CU on screen and in the incomplete report");
    setup();state.pioneer=false;state.failedReset=true;
    check(runBalance(balanceReport) && state.pass==1 && state.polls==12 && withheld() &&
        inBoth("hardware 4x target interval start") &&
        balanceReport.find("ElapsedMilliseconds,Track,TrackTime")!=std::string::npos &&
        balanceReport.find("Hardware CU observed: 2")!=std::string::npos,
        "26: a valid sample survives a failed counter reset without another poll");
    state={};state.balance=state.roundedPair=true;
    check(runBalance(balanceReport) && balanceReport.find("1168 1296")!=std::string::npos,
        "26: two distinct raw readbacks rounded to 7x can still be scored");
    state={};state.balance=state.mmcRetry=true;
    check(!runBalance(balanceReport) && withheld() && balanceReport.find("Failed MMC read commands:")!=std::string::npos &&
        inBoth("LBA 0 (Track 1, 00:00.000) | primary 4x failed") &&
        balanceReport.find("LBA 0 (Track 1, 00:00.000) | 1 failed of 2 MMC commands")!=std::string::npos &&
        balanceReport.find("3/11/0 (medium error)")!=std::string::npos &&
        balanceReport.find("ErrorBlock 0xfa OK")!=std::string::npos,
        "26: a sweep of recovered medium errors supplies no single-command timings");
    for (bool conflict:{false,true}) {
        state={};state.balance=true;
        state.fingerprintFailure=!conflict;state.fingerprintConflict=conflict;
        check(runBalance(balanceReport) && withheld() && balanceReport.find(conflict ?
            "Fingerprint audio differed at LBA 125" : "Fingerprint read failed at LBA 125")!=std::string::npos &&
            balanceReport.find("confirm,4,125,")!=std::string::npos &&
            inBoth("Audio differed outside prepared comparisons at 1 additional LBA")==conflict,
            "26: fingerprint I/O failure or disagreement targets the LBA for confirmation and blocks advice");
    }
    state={};state.balance=state.fingerprintFailure=true;state.lostStartupPoll=5;
    check(!runBalance(balanceReport) && !state.balanceReads && state.audioReads==2 &&
        balanceReport.find("Startup speed no longer verified")!=std::string::npos &&
        balanceReport.find("Fingerprint read failed at LBA 125")!=std::string::npos &&
        inBoth("Fingerprint read failed at LBA 125 (Track 1, 00:01.667)"),
        "26: a second startup fault preserves the failed fingerprint address without extra reads");
    state={};state.balance=state.spread=true;
    check(runBalance(balanceReport) && withheld() && speedRow("Confirmation 4x ~4x") &&
        balanceReport.find("distinct readbacks")!=std::string::npos &&
        balanceReport.find("Timing checks: LIMITED")!=std::string::npos &&
        balanceReport.find("confirm,4,")==std::string::npos,
        "26: confirmation at 737 cannot bridge 675 and 704 kB/s at one request");
    state={};state.balance=state.justAbove16=true;
    check(runBalance(balanceReport) && withheld() && balanceReport.find("Limited low-speed coverage")!=std::string::npos,
        "26: a 2903 kB/s floor rounded to 16x is still above the audio ceiling");
    {
        const auto savedDisc=disc;
        state={};state.balance=state.swapOnUnlock=true;
        check(!runBalance(balanceReport) && disc.tracks.empty() && balanceHistory.layout.empty(),
            "26: a new generation during tray release invalidates Disc Balance history");
        disc=savedDisc;
        state={};state.balance=true;disc.mediaIdentity=MediaIdentity{1,999};
        check(!runBalance(balanceReport) && disc.tracks.empty() && balanceHistory.layout.empty() &&
            !state.pioneerProbes && !state.liteOnProbes,"26: a stale generation blocks all Balance discovery");
        disc=savedDisc;
    }
    state={};state.balance=state.probeCu=true;
    check(runBalance(balanceReport) && withheld() && !balanceHistory.comparable && balanceReport.find("Hardware CU observed: 2")!=std::string::npos &&
        inBoth("LiteOn preliminary probe: C2 corrections 0, CU 2"),
        "26: preliminary CU survives fallback to a clean MMC sweep on screen and in the report");
    for (bool medium:{false,true}) {
        state={};state.balance=true;state.probeMedium=medium;state.probePointers=!medium;
        check(runBalance(balanceReport) && withheld() && !balanceHistory.comparable && balanceReport.find("C2 probe at LBA 0")!=std::string::npos &&
            balanceScore==90 &&
            (medium || (output.find("Sample C2 pointers: 0  |  Probe C2 pointers: 1")!=std::string::npos &&
                balanceReport.find("Sample C2 pointers: 0  |  Probe C2 pointers: 1")!=std::string::npos)) &&
            balanceReport.find(medium ? "last sense 3/11/0" : "C2 pointers 1")!=std::string::npos &&
            balanceReport.find("confirm,4,0,")!=std::string::npos &&
            balanceReport.find("Timing checks: LIMITED")!=std::string::npos,
            "26: preliminary C2 or medium error targets confirmation and blocks advice");
    }
    {
        state={};state.balance=state.slowBalanceRepeats=true;
        check(runBalance(balanceReport) && balanceScore==60 && balanceHistory.score==60 &&
            balanceHistory.method.find("balance scoring v8")!=std::string::npos &&
            speedRow("16x ~16x 4.0 0.000 2.00 50.0") &&
            output.find("Peak repeat delay (RMS): 50.0% at ~16x")!=std::string::npos &&
            balanceReport.find("Primary score = max(0, min(60, 100) - 0) = 60")!=std::string::npos &&
            balanceReport.find("60 / 100 (FAIR)")!=std::string::npos &&
            output.find("60 / 100 (FAIR)")!=std::string::npos,
            "26: slow repeats with perfect fastest times reach the display, report and history");
        state={};state.balance=state.recoveryDuringEviction=true;
        check(runBalance(balanceReport) && withheld() && !balanceHistory.comparable &&
            balanceReport.find("Timing checks: LIMITED")!=std::string::npos &&
            balanceReport.find("Cache eviction at LBA")!=std::string::npos &&
            output.find("medium error, sense 3/11/0")!=std::string::npos,
            "26: a recovered cache eviction error limits confidence and blocks advice");
        state={};state.balance=state.hardwareBalance=state.overlapHardware=true;state.sectors=3000;
        check(runBalance(balanceReport) && withheld() && !balanceHistory.comparable && balanceScore==49 &&
            balanceReport.find("Hardware checks: LIMITED")!=std::string::npos &&
            balanceReport.find("256.00  POOR")!=std::string::npos &&
            output.find("hardware speed is not distinct")!=std::string::npos,
            "26: overlapping completed hardware ranges keep raw rates but cannot establish a speed trend");
        for (WORD kb:{WORD{2824},WORD{2950}}) {
            state={};state.balance=state.hardwareBalance=true;state.finalHardwareKB=kb;state.sectors=3000;
            const std::string wider="Wider range       35 / 100 (POOR)";
            check(runBalance(balanceReport) && balanceScore==49 && withheld() &&
                balanceReport.find("hardware errors through 8x")!=std::string::npos &&
                balanceReport.find("target C1 reached the POOR range")!=std::string::npos &&
                balanceReport.find(wider)!=std::string::npos && output.find(wider)!=std::string::npos,
                "26: wider hardware score stays visible when timing ends at 16x");
        }
        for (int pass:{1,2,3}) for (int after:{1,4}) {
            if (pass!=1 && after==4) continue;
            const auto beforeChange=disc;
            state={};state.balance=true;state.changeAfter=after;state.spikePass=pass;
            const std::string text=std::string("READ CD C2 pointers before stop: ")+(after==1 ? "1" : "2")+
                " (includes repeats, first in "+(pass==1 ? "primary" : pass==2 ? "retest" : "confirm")+" at LBA ";
            check(!runBalance(balanceReport) && withheld() && disc.tracks.empty() &&
                balanceHistory.layout.empty() && !balanceHistory.comparable && state.readsAtChange==after+1 &&
                balanceReport.find(text)!=std::string::npos && output.find(text)!=std::string::npos,
                "26: medium change preserves C2 from the unfinished point once and invalidates the disc");
            disc=beforeChange;
        }
        state={};state.balance=state.overlapSpeeds=true;
        check(!runBalance(balanceReport) && withheld() && !balanceHistory.comparable &&
            balanceReport.find("Two distinct stable readbacks")!=std::string::npos,
            "26: equal averages in overlapping timing ranges do not qualify a comparison");
        state={};state.balance=state.hardwareBalance=state.widerOnly=state.noC2=true;state.sectors=3000;
        check(runBalance(balanceReport) && balanceScore==49 && withheld() &&
            balanceReport.find("timing and read failures only")!=std::string::npos &&
            balanceReport.find("35 / 100 (POOR)  |  hardware errors through")!=std::string::npos &&
            output.find("35 / 100 (POOR)  |  hardware errors through")!=std::string::npos,
            "26: independent wider hardware degradation remains visible without READ CD C2");
        state={};state.balance=state.hardwareBalance=state.uniformPoorC1=true;state.sectors=3000;
        check(runBalance(balanceReport) && balanceScore==49 && balanceHistory.score==49 && withheld() &&
            output.find("High target C1: 250.00/s")!=std::string::npos &&
            output.find("Suggested rip setting: NOT ESTABLISHED - target C1 reached the POOR range")!=std::string::npos &&
            balanceReport.find("49 / 100 (POOR)")!=std::string::npos &&
            balanceReport.find("POOR target C1 | limit 49")!=std::string::npos,
            "26: uniformly poor hardware C1 limits the stored score and vetoes maximum speed advice");
        state={};state.balance=state.hardwareBalance=state.maskReadErrors=true;state.sectors=3000;
        check(runBalance(balanceReport) && withheld() && balanceScore==35 &&
            output.find("35 / 100 (POOR)  |  READ CD errors through 16x")!=std::string::npos &&
            balanceReport.find("Primary read score 0  |  hardware score 100  |  lower score 0")!=std::string::npos,
            "26: even a qualified C1 signal cannot raise the score over severe READ CD evidence");
        state={};state.balance=state.hardwareBalance=state.primaryCap=true;state.sectors=3000;
        check(runBalance(balanceReport) && balanceScore==35 &&
            balanceReport.find("Wider read score 0  |  hardware score 98  |  lower score 0")!=std::string::npos &&
            output.find("35 / 100 (POOR)  |  READ CD errors through 40x")!=std::string::npos,
            "26: the lower read score and limiting source also survive wider C1 selection");
        state={};state.balance=state.recoveredFingerprint=true;
        check(runBalance(balanceReport) && withheld() && !balanceHistory.comparable &&
            balanceReport.find("confirm,4,125,")!=std::string::npos &&
            output.find("Fingerprint command at LBA 125")!=std::string::npos,
            "26: recovered identification reads retain warnings and targeted confirmation");
        for (int pass:{1,2,3}) {
            state={};state.balance=state.pointerBeforeStop=true;
            state.spikeRequest=4;state.spikePass=pass;state.spikePoll=pass==1 ? 6 : 3;state.spikeKB=8000;
            const std::string text=std::string("READ CD C2 pointers before stop: 7 (includes repeats, first in ")+
                (pass==1 ? "primary" : pass==2 ? "retest" : "confirm")+" at LBA ";
            check(!runBalance(balanceReport) && withheld() && !balanceHistory.comparable &&
                balanceReport.find(text)!=std::string::npos && output.find(text)!=std::string::npos,
                "26: interrupted primary, retest and confirmation reads report each C2 pointer once");
        }
    }
    for (auto failure:{Radial::MediumError,Radial::LaterMediumError,Radial::ShortRead}) {
        setup();state.radial=failure;
        check(runBalance(balanceReport) && withheld() && !balanceHistory.comparable && state.cdStops==state.cdStarts &&
            balanceReport.find("Hardware checks: LIMITED")!=std::string::npos &&
            output.find(failure==Radial::ShortRead ? "short result" : "03/11/00")!=std::string::npos,
            "26: failed or partial Pioneer measurements limit hardware confidence and block advice");
    }
    setup();state.radial=Radial::StartRejected;
    check(runBalance(balanceReport) && !withheld() && balanceReport.find("Hardware checks: COMPLETE")!=std::string::npos,
        "26: an unsupported optional Pioneer command alone does not create a media fault");
    for (bool early:{false,true}) {
        const auto beforeChange=disc;
        state={};state.balance=true;
        state.changeAtMetadata=early;state.changeAtSpeed=!early;
        check(!runBalance(balanceReport) && withheld() && disc.tracks.empty() && balanceHistory.layout.empty() &&
            balanceReport.find("Disc changed or removed")!=std::string::npos &&
            (early ? state.requests.empty() : !state.balanceReadsByRequest.count(8)),
            "26: media change during metadata or speed verification invalidates prior disc data");
        disc=beforeChange;
    }
    for (bool radial:{false,true}) {
        const auto beforeChange=disc;
        setup();state.changeAtProbe=!radial;state.radial=Radial::MediaChange;
        check(!runBalance(balanceReport) && withheld() && disc.tracks.empty() && balanceHistory.layout.empty() &&
            !balanceHistory.comparable && balanceReport.find("Disc changed or removed")!=std::string::npos &&
            (radial ? state.cdReads==1 && state.cdStops==1 : !state.balanceReads && !state.audioReads),
            "26: medium change invalidates the TOC and history and stops after required cleanup");
        disc=beforeChange;
    }
    return failures==0?0:1;
}
