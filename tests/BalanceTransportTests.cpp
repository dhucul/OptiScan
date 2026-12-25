#define NOMINMAX
#include "../ScsiDrive.h"
#include "../ScsiFieldPointer.h"
#include "../QuickC2.h"
#include "../BalanceMeasurements.h"
#include "../DriveCapabilityParsing.h"
#include <cstring>
#include <bit>
#include <iostream>
#include <stdexcept>

// Link the production probe, READ CD decoder and Balance measurement loop.
// Only the device boundary is simulated. No drive handle is opened.
namespace {
enum class Reply { Clean, MediumError, Unsupported, BothFail, Conflict, BlockOnly, Positive, Short,
    Silent, FailedAlternate, Replaced, FailedC2Alternate, Hardware, Transport, MediaChange,
    ShortPrimary, ShortExtended, RawTail, BadSummary, PadOnly, FormError, FormChange, FormUnsupported,
    MixedBlock, RawSilent, ZeroFallback, FailedZeroFallback };
int bitmapByte=-1;
enum class BitCase { Valid, Repeated, Unconfirmed, DifferentPosition };
BitCase bitCase=BitCase::Valid;
int bitPosition=-1;
bool plextor=false, extendedOnly=false, probeCompact=false;
Reply reply=Reply::Clean;
int primary=0, fallback=0;
ScsiCommandSense seekSense;
WORD speedReadback=0;
std::vector<int> speedRequests;
struct Clock {
    static inline int tick=0;
    static auto now(){return std::chrono::milliseconds(++tick);}
};
}
bool ScsiDrive::Open(wchar_t) {m_handle=reinterpret_cast<HANDLE>(1);return true;}
void ScsiDrive::Close(){m_handle=INVALID_HANDLE_VALUE;}
bool ScsiDrive::TrySetSpeedAndVerify(int speed,int,WORD* read,WORD*) {
    speedRequests.push_back(speed);
    if (read) *read=speedReadback;
    return true;
}
bool ScsiDrive::SendSCSIWithDetails(void* command,BYTE length,void* data,DWORD size,
    ScsiCommandSense& details,bool dataIn,DWORD,DWORD*) {
    const auto* cdb=static_cast<BYTE*>(command);
    if (length!=10 || cdb[0]!=0x2b || data || size || dataIn)
        throw std::runtime_error("Unexpected SEEK command");
    details=seekSense;
    return details.key==0;
}
bool ScsiDrive::GetDriveInfo(std::string& vendor,std::string& model){
    vendor=plextor ? "PLEXTOR" : "TEST";model="MMC";return true;
}
bool ScsiDrive::SendSCSI(void*,BYTE,void*,DWORD,bool,DWORD){throw std::runtime_error("Unexpected command");}
bool ScsiDrive::SendSCSIWithSense(void* command,BYTE,void* data,DWORD size,
    BYTE* sk,BYTE* asc,BYTE* ascq,bool,DWORD,DWORD* transferred) {
    const auto* cdb=static_cast<BYTE*>(command);
    if (!transferred || !data || (cdb[0]!=SCSI_READ_CD && cdb[0]!=0xD8) || size<AUDIO_SECTOR_SIZE)
        throw std::runtime_error("Unexpected transport call");
    *transferred=0;
    if (sk) *sk=0;
    if (asc) *asc=0;
    if (ascq) *ascq=0;
    const int form=cdb[0]==0xD8 ? 4 : cdb[9]&6;
    if (reply==Reply::MixedBlock || reply==Reply::RawSilent) {
        auto* pcm=static_cast<BYTE*>(data);
        std::fill_n(pcm,size,BYTE(0));
        if (reply==Reply::MixedBlock && cdb[9]==0xf8) pcm[size-1]=42;
        if (reply==Reply::RawSilent) {
            // Nonzero P-W bytes on every sector, no audio in any sector.
            for (DWORD i=AUDIO_SECTOR_SIZE;i<size;i+=RAW_SECTOR_SIZE)
                pcm[i]=cdb[9];
        }
        *transferred=size;
        return true;
    }
    if (reply==Reply::ZeroFallback || reply==Reply::FailedZeroFallback) {
        if (cdb[1]==4) {
            std::memset(data,0xaa,size);
            *sk=5; *asc=0x24;
            return false;
        }
        // The any-type 0xF8 command returns GOOD without writing any bytes.
        if (cdb[9]==0x10) {
            if (reply==Reply::FailedZeroFallback) {
                *sk=3; *asc=0x11;
                return false;
            }
            std::memset(data,0,size);
            static_cast<BYTE*>(data)[size-1]=17;
        }
        *transferred=size;
        return true;
    }
    if (form==4) ++primary;
    if (form==2) ++fallback;
    if (!form && cdb[9]==0xf8 && (reply==Reply::FormError || reply==Reply::FormChange || reply==Reply::FormUnsupported)) {
        if (reply==Reply::FormUnsupported) { *sk=5; *asc=0x24; return false; }
        *sk=reply==Reply::FormChange ? 6 : 3;
        *asc=reply==Reply::FormChange ? 0x28 : 0x11;
        return false;
    }
    if (form==2 && extendedOnly) {
        *sk=5; *asc=0x24; return false;
    }
    const bool preferred=cdb[0]==0xD8 || form==2;
    if (preferred && (reply==Reply::Hardware || reply==Reply::Transport || reply==Reply::MediaChange)) {
        *sk=reply==Reply::Hardware ? 4 : reply==Reply::Transport ? 0xff : 6;
        *asc=reply==Reply::Hardware ? 0x44 : reply==Reply::Transport ? 0 : 0x28;
        return false;
    }
    if ((form==4 && reply==Reply::FailedC2Alternate && cdb[9]==0x14) ||
        (!form && reply==Reply::FailedAlternate && cdb[9]==0x10) ||
        (form && reply==Reply::BothFail) ||
        (form==(probeCompact ? 2 : 4) && (reply==Reply::MediumError || reply==Reply::Unsupported))) {
        if (sk) *sk=reply==Reply::Unsupported ? 5 : 3;
        if (asc) *asc=reply==Reply::Unsupported ? 0x24 : 0x11;
        return false;
    }
    auto* bytes=static_cast<BYTE*>(data);
    std::fill_n(bytes,size,BYTE(0));
    const bool verifyC2=reply==Reply::Replaced || reply==Reply::FailedC2Alternate;
    const bool replaced=verifyC2 && form && cdb[9]==0xfc;
    if (reply!=Reply::Silent && reply!=Reply::FailedAlternate &&
        !(verifyC2 && (!form || replaced))) std::fill_n(bytes,AUDIO_SECTOR_SIZE,BYTE(1));
    if (form==4 && cdb[0]==0xD8) {
        if (replaced || reply==Reply::Conflict || reply==Reply::Positive || reply==Reply::Short)
            bytes[AUDIO_SECTOR_SIZE]=1;
        if (replaced || reply==Reply::BlockOnly || reply==Reply::Positive)
            bytes[AUDIO_SECTOR_SIZE+295]=2;
    }
    if (form && cdb[0]==SCSI_READ_CD) {
        const bool extended=form==4;
        if (size!=static_cast<DWORD>(AUDIO_SECTOR_SIZE+(extended ? C2_ERROR_SIZE : C2_POINTER_BYTES)))
            throw std::runtime_error("Wrong MMC allocation");
        auto* field=bytes+AUDIO_SECTOR_SIZE;
        auto* bitmap=field+(extended ? 2 : 0);
        if (bitPosition>=0) {
            const int pos=!extended && bitCase==BitCase::DifferentPosition ? bitPosition^1 : bitPosition;
            if (extended || bitCase!=BitCase::Unconfirmed) bitmap[pos/8]=BYTE(1u<<(pos%8));
            if (extended && bitCase==BitCase::Valid) field[0]=bitmap[pos/8];
        }
        if (replaced || reply==Reply::Conflict || reply==Reply::Positive || reply==Reply::Short)
            bitmap[0]=1;
        if (reply==Reply::RawTail || (extended && reply==Reply::BadSummary))
            bitmap[C2_POINTER_BYTES-1]=0x20;
        if (extended) {
            if (reply==Reply::PadOnly) field[1]=0x20;
            if (reply==Reply::BlockOnly) field[0]=2;
            if (reply==Reply::Positive || replaced) field[0]=1;
            if (reply==Reply::RawTail) field[0]=0x20;
        }
    }
    if (bitmapByte>=0 && form) {
        auto* field=bytes+AUDIO_SECTOR_SIZE;
        const bool extended=cdb[0]==SCSI_READ_CD && form==4;
        auto* bitmap=field+(extended?2:0);
        bitmap[C2_POINTER_BYTES-1]=static_cast<BYTE>(bitmapByte);
        if (extended) {field[0]=static_cast<BYTE>(bitmapByte);field[1]=0x40;}
        if (cdb[0]==0xd8) field[295]=bitmapByte ? 1 : 0;
    }
    *transferred=((reply==Reply::Short && form) || (reply==Reply::ShortExtended && form==4) ||
        (reply==Reply::ShortPrimary && preferred)) ? size-1 : size;
    return true;
}
int main() {
    int failed=0;
    int diagnostic=24;
    auto check=[&](bool ok,const char* label){
        std::cout<<(ok?"[PASS] ":"[FAIL] ")<<diagnostic<<": "<<label<<"\n";if(!ok)++failed;
    };
    ScsiDrive drive;
    drive.Open(L'X');
    seekSense={0x70,5,0x20,0,true};
    check(!drive.SeekToLBA(100) && drive.LastSeekUnsupported(),
        "a current invalid opcode response identifies unsupported SEEK");
    seekSense.response=0x71;
    check(!drive.SeekToLBA(100) && !drive.LastSeekUnsupported(),
        "a deferred command error does not disable SEEK");
    seekSense={0x72,5,0x20,0,false};
    check(!drive.SeekToLBA(100) && !drive.LastSeekUnsupported(),
        "a missing qualifier cannot establish unsupported SEEK");
    seekSense={0x72,5,0x21,0,true};
    check(!drive.SeekToLBA(100) && !drive.LastSeekUnsupported(),
        "an invalid destination does not disable SEEK");
    seekSense={0x72,2,0x3a,0,true};
    check(!drive.SeekToLBA(100) && drive.LastSeekFoundNoMedium() && !drive.LastSeekUnsupported(),
        "an empty tray is distinct from a rejected opcode");
    seekSense={0x70,0,0,0,true};
    check(drive.SeekToLBA(100) && !drive.LastSeekFoundNoMedium() && !drive.LastSeekUnsupported(),
        "successful SEEK clears stale sense");
    speedReadback=CD_SPEED_MAX;
    check(drive.GetLowestHonoredSpeed(true)==1 && speedRequests==std::vector<int>{1,1},
        "the maximum-speed marker never becomes a 372x request");
    speedReadback=4*CD_SPEED_1X;
    check(drive.GetLowestHonoredSpeed(false)==4 && drive.GetLowestHonoredSpeed(false)==4 &&
        speedRequests==std::vector<int>{1,1,1},
        "an unknown speed is probed again and a measured floor is cached");
    diagnostic=14;
    for (auto response:{Reply::Silent, Reply::FailedAlternate, Reply::FormUnsupported, Reply::FormChange}) {
        ScsiDrive audio;
        audio.Open(L'X');
        BalanceProbeEvidence evidence;
        ScopedBalanceReads monitor(audio,&evidence);
        reply=response;
        std::vector<BYTE> buffer(20*AUDIO_SECTOR_SIZE);
        C2ReadTrace trace;
        const bool ok=audio.ReadSectorsAudioOnly(100,20,buffer.data(),&trace);
        if (response==Reply::Silent)
            check(ok && trace.attempts==2 && !trace.failures && trace.lastSuccess==1,
                "a verified silent block records the successful alternate");
        else if (response==Reply::FailedAlternate)
            check(ok && trace.attempts==2 && trace.failures==1 && trace.lastSuccess==0,
                "a failed zero-buffer check remains distinguishable from verified silence");
        else if (response==Reply::FormUnsupported)
            check(ok && trace.attempts==2 && trace.failures==1 && trace.lastSuccess==1,
                "a working alternate can supply a block after a rejected primary form");
        else
            check(!ok && evidence.mediumChanged && trace.attempts==1,
                "medium change on the first block prevents alternate reads");
    }
    for (auto response:{Reply::MixedBlock,Reply::RawSilent,Reply::ZeroFallback,Reply::FailedZeroFallback}) {
        ScsiDrive audio;
        audio.Open(L'X');
        reply=response;
        if (response==Reply::RawSilent) {
            BYTE sub[SUBCHANNEL_SIZE]{};
            check(audio.ReadRawPWAt(100,2,101,sub) && sub[0]==0x10,
                "P-W bytes between silent PCM sectors do not skip audio verification");
            continue;
        }
        std::vector<BYTE> buffer(20*AUDIO_SECTOR_SIZE);
        C2ReadTrace trace;
        const bool ok=audio.ReadSectorsAudioOnly(100,20,buffer.data(),&trace);
        if (response==Reply::MixedBlock)
            check(ok && trace.attempts==1 && buffer.back()==42,
                "a silent first sector cannot cause the rest of the audio block to be replaced");
        else if (response==Reply::FailedZeroFallback)
            check(ok && trace.attempts==4 && trace.lastSuccess==2 && trace.failures==3 &&
                trace.commands[3].flags==0x10 && !buffer.front(),
                "a failed any-type zero verification remains visible to the analyzer");
        else {
            check(ok && trace.attempts==4 && trace.lastSuccess==3 && trace.commands[3].flags==0x10 &&
                !buffer.front() && buffer.back()==17,
                "a good but empty fallback cannot reuse rejected data or hide a working 0x10 form");
            check(audio.ReadSectorsAudioOnly(120,20,buffer.data(),&trace) && trace.attempts==1 &&
                trace.commands[0].flags==0x10 && buffer.back()==17,
                "the verified any-type audio form is reused on the next block");
        }
    }
    reply=Reply::Clean;
    diagnostic=8;
    for (auto mode : {C2Mode::ErrorBlock,C2Mode::ErrorPointers,C2Mode::PlextorD8}) {
        ScsiDrive quick;
        quick.Open(L'X');
        BalanceProbeEvidence evidence;
        ScopedBalanceReads scope(quick,&evidence,true);
        plextor=mode==C2Mode::PlextorD8;
        extendedOnly=mode==C2Mode::ErrorPointers;
        reply=Reply::Clean;
        bool valid=quick.CheckBalanceC2Support(75,&evidence) && quick.ActiveC2Mode()==mode;
        C2ReadTrace commands;
        C2ReadOptions options;
        options.trace=&commands;
        Diagnostics::PCM pcm{};
        int bits=0;
        for (bitmapByte=0;bitmapByte<256;++bitmapByte) {
            valid=valid && quick.ReadSectorWithC2Ex(100,pcm.data(),nullptr,bits,nullptr,options) &&
                bits==std::popcount(static_cast<unsigned>(bitmapByte)) && commands.Usable(bits);
        }
        bitmapByte=-1;
        check(valid,"all 256 byte patterns at the bitmap tail count set bits without summary or pad bytes");
        reply=Reply::Short;
        check(!quick.ReadSectorWithC2Ex(100,pcm.data(),nullptr,bits,nullptr,options) &&
            commands.failures>0 && commands.commands[0].shortTransfer,
            "a short transfer retains the failed attempt even with sense zero");
    }
    plextor=false;
    diagnostic=26;
    for (bool extended:{false,true}) {
        extendedOnly=extended;
        for (auto response:{Reply::PadOnly,Reply::RawTail,Reply::BadSummary}) {
            reply=response;
            Diagnostics::BalanceMeasurements reads;
            const bool conflict=extended && response==Reply::BadSummary;
            const int expected=response==Reply::RawTail || conflict ? 1 : 0;
            const auto mode=extended ? C2Mode::ErrorPointers : C2Mode::ErrorBlock;
            check(drive.CheckBalanceC2Support(0,&reads.probe) && drive.ActiveC2Mode()==mode &&
                reads.probe.pointers==expected && reads.probe.blocks==-1 && reads.probe.mmc.Mismatch()==conflict,
                "MMC probe distinguishes optional padding, final bitmap bit and inconsistent summary");
            const auto point=reads.Measure<Clock>(drive,300,{{0,1000}},true,
                [](DWORD){return true;},[]{return false;},[]{});
            std::ostringstream warnings;
            reads.ReadWarnings(warnings);
            check(point.FullyTimed() && point.raw.c2Total==3*expected && !reads.unverifiedBlocks &&
                point.summaryConflict==conflict && reads.summaryConflicts==(conflict ? 3 : 0) &&
                warnings.str().find("block count")==std::string::npos &&
                (warnings.str().find("bitmap OR 0x20")!=std::string::npos)==conflict,
                "0x20 is one bit in a bitmap, ignored in padding, never 32 error blocks");
        }
    }
    reply=Reply::Clean;
    check(drive.CheckBalanceC2Support(0),"MMC extended fallback probe accepted");
    extendedOnly=false; // Allow a later successful retry of the compact form.
    auto sample=[&](Reply next) {
        primary=fallback=0;reply=next;
        Diagnostics::BalanceMeasurements observations;
        return observations.Measure<Clock>(drive,300,{{0,1000}},true,
            [](DWORD){return true;},[]{return false;},[]{});
    };
    auto clean=sample(Reply::Clean);
    check(clean.FullyTimed() && primary==3 && !fallback,"clean samples still supply three independent timings");
    auto recovered=sample(Reply::MediumError);
    check(primary==3 && fallback==3 && recovered.raw.successfulReads==3 &&
        recovered.raw.failedReads==3 && !recovered.timed.successfulReads,
        "three medium errors and three successful alternate formats supply no retry latency");
    auto failedReads=sample(Reply::BothFail);
    check(failedReads.raw.failedReads==6 && !failedReads.raw.successfulReads,
        "two failed commands per repeat are counted exactly once each");
    reply=Reply::Unsupported;
    C2ReadTrace trace;
    C2ReadOptions opts;
    opts.trace=&trace;
    Diagnostics::PCM audio{};
    int c2=0;
    check(drive.ReadSectorWithC2Ex(300,audio.data(),nullptr,c2,nullptr,opts) &&
        trace.failures==1 && trace.ChangedFormat() && !trace.commands[0].ok &&
        trace.commands[0].key==5 && trace.commands[0].asc==0x24 &&
        trace.commands[1].ok && trace.commands[1].key==0 && trace.commands[1].ErrorBlock(),
        "unsupported form retains distinct sense and fallback format");
    auto fresh=sample(Reply::Conflict);
    reply=Reply::Clean;
    extendedOnly=true;
    check(drive.CheckC2Support() && !drive.SupportsC1BlockErrors() && drive.CheckBalanceC2Support(0),
        "neither general nor batch discovery infers C1 counters from extended MMC");
    {
        BalanceProbeEvidence probe;
        ScopedBalanceReads balance(drive,&probe,true);
        extendedOnly=false;
        check(drive.CheckBalanceC2Support(0,&probe) && drive.ActiveC2Mode()==C2Mode::ErrorBlock,
            "Disc Balance can select the compact bitmap on an existing batch handle");
    }
    check(drive.ActiveC2Mode()==C2Mode::ErrorPointers && !drive.SupportsC1BlockErrors(),
        "ending Disc Balance restores the previous read mode without inventing C1 counters");
    auto reused=sample(Reply::Conflict);
    check(fresh.raw.c2Total==3 && reused.raw.c2Total==3 &&
        drive.ReadSectorWithC2Ex(300,audio.data(),nullptr,c2,nullptr,opts) && trace.conflictingCounters && c2==1,
        "changing discovery paths preserves conflicting C2 pointers");
    check(drive.ReadSectorWithC2(300,audio.data(),nullptr,c2) && c2==1,
        "ordinary reads preserve the same pointer without a diagnostic trace");
    for (auto response:{Reply::Unsupported,Reply::MediumError,Reply::Positive,Reply::BlockOnly,Reply::Short}) {
        reply=response;
        BalanceProbeEvidence probe;
        probeCompact=true;
        extendedOnly=response==Reply::Positive || response==Reply::BlockOnly;
        const bool supported=drive.CheckBalanceC2Support(123,&probe);
        check(probe.lba==123 && supported==(response!=Reply::Short) &&
            probe.mediumErrors==(response==Reply::MediumError ? 1 : 0) &&
            (!probe.mediumErrors || probe.asc==0x11) &&
            probe.pointers==(response==Reply::Positive ? 1 : 0) &&
            probe.blocks==-1 && probe.mmc.Mismatch()==(response==Reply::BlockOnly) &&
            probe.ReadWarning()==(response!=Reply::Unsupported) &&
            (response!=Reply::Short || (!probe.faults.empty() && probe.faults.front().shortTransfer)),
            "C2 discovery separates unsupported commands, medium errors, valid counters and short transfers");
    }
    for (auto failure:{Reply::Hardware,Reply::Transport,Reply::ShortPrimary}) {
        reply=failure;
        Diagnostics::BalanceMeasurements observations;
        auto& probe=observations.probe;
        check(drive.CheckBalanceC2Support(320,&probe) && drive.ActiveC2Mode()==C2Mode::ErrorPointers &&
            observations.TransportLimited() && probe.faults.size()==1 && probe.faults[0].at==320 &&
            probe.faults[0].shortTransfer==(failure==Reply::ShortPrimary),
            "successful extended negotiation cannot erase hardware, transport or short transfer failures");
    }
    for (bool d8:{false,true}) {
        plextor=d8;
        reply=Reply::MediaChange;
        primary=fallback=0;
        BalanceProbeEvidence probe;
        check(!drive.CheckBalanceC2Support(321,&probe) && probe.mediumChanged && primary+fallback==1,
            "medium change prevents any further D8 or MMC negotiation");
    }
    plextor=false;
    for (bool changed:{false,true}) {
        ScsiDrive freshDrive;
        freshDrive.Open(L'X');
        reply=changed ? Reply::FormChange : Reply::FormError;
        BalanceProbeEvidence probe;
        check(freshDrive.CheckBalanceC2Support(350,&probe)==!changed && probe.mediumChanged==changed &&
            probe.faults.size()==1 && probe.faults[0].at==350 &&
            probe.faults[0].phase==BalanceProbeEvidence::Phase::AudioForm,
            "format discovery records a failed form once and stops on medium change");
    }
    for (bool eviction:{false,true}) for (bool unsupported:{false,true}) {
        ScsiDrive freshDrive;
        freshDrive.Open(L'X');
        Diagnostics::BalanceMeasurements reads;
        ScopedBalanceReads scope(freshDrive,&reads.probe);
        reply=Reply::Silent;
        freshDrive.ReadSectorAudioOnly(125,audio.data());
        reply=unsupported ? Reply::FormUnsupported : Reply::FormError;
        auto point=reads.Measure<Clock>(freshDrive,0,{{0,1000}},false,
            [&](DWORD){return !eviction || freshDrive.ReadSectorsAudioOnly(226,1,audio.data());},
            []{return false;},[]{});
        std::ostringstream log;
        reads.ReadWarnings(log);
        const auto where=eviction ? "Cache eviction at LBA 226" : "Head positioning at LBA 150";
        check(point.FullyTimed() && !point.raw.failedReads && !reads.commandFailures &&
            reads.TransportLimited()==!unsupported && reads.probe.faults.size()==(unsupported ? 0 : 1) &&
            (unsupported || log.str().find(std::string(where)+": medium error, sense 3/11/0")!=std::string::npos),
            "recovered preparation faults retain phase and sense once, while unsupported forms stay benign");
    }
    for (bool silent:{false,true}) {
        ScsiDrive freshDrive;
        freshDrive.Open(L'X');
        reply=silent ? Reply::FailedAlternate : Reply::FormError;
        Diagnostics::BalanceMeasurements observations;
        observations.probe.audioPhase=BalanceProbeEvidence::Phase::Fingerprint;
        ScopedBalanceReads scope(freshDrive,&observations.probe);
        const bool ok=freshDrive.ReadSectorAudioOnly(125,audio.data());
        std::ostringstream log;
        observations.ReadWarnings(log);
        check(ok && observations.probe.faults.size()==1 && observations.TransportLimited() &&
            log.str().find("Fingerprint command at LBA 125: medium error, sense 3/11/0")!=std::string::npos,
            "fingerprint success retains primary and silent alternate failures");
    }
    for (bool d8:{false,true}) {
        plextor=d8;
        reply=Reply::Clean;
        extendedOnly=true;
        check(drive.CheckBalanceC2Support(0) &&
            drive.ActiveC2Mode()==(d8 ? C2Mode::PlextorD8 : C2Mode::ErrorPointers),
            "selected the requested MMC or Plextor transport");
        for (auto response:{Reply::BlockOnly,Reply::Conflict}) {
            reply=response;
            const bool block=response==Reply::BlockOnly;
            check(drive.ReadSectorWithC2Ex(300,audio.data(),nullptr,c2,nullptr,opts) &&
                trace.attempts==1 && trace.conflictingCounters &&
                trace.commands[0].blocks==(d8 ? (block ? 2 : 0) : -1) && trace.commands[0].mmc.Mismatch()==!d8 && c2==(block ? 0 : 1),
                "both disagreement directions preserve independent C2 counters");
            Diagnostics::BalanceMeasurements reads;
            const auto point=reads.Measure<Clock>(drive,300,{{0,1000}},true,
                [](DWORD){return true;},[]{return false;},[]{});
            Diagnostics::History history;
            reads.Record(point,300,{{0,1000}},4,"primary",history,true,true);
            std::ostringstream warnings;
            reads.ReadWarnings(warnings);
            check(point.raw.successfulReads==3 && reads.TransportLimited() && reads.suspects.contains(300) &&
                bool(history.sites[300]&Diagnostics::C2)==!block &&
                point.raw.c2Total==(block ? 0 : 3) && reads.unverifiedBlocks==(block && d8 ? 6 : 0) && point.summaryConflict==!d8 &&
                warnings.str().find("unverified")!=std::string::npos,
                "counter disagreement forces follow-up without inventing pointer bits");
        }
    }
    plextor=false;
    for (auto response:{Reply::Silent,Reply::FailedAlternate,Reply::Replaced,Reply::FailedC2Alternate}) {
        ScsiDrive unknown;
        unknown.Open(L'X');
        reply=response;
        const bool c2Mode=response==Reply::Replaced || response==Reply::FailedC2Alternate;
        if (c2Mode) check(unknown.CheckBalanceC2Support(300),"silent discovery permits C2 verification");
        Diagnostics::BalanceMeasurements reads;
        const auto point=reads.Measure<Clock>(unknown,300,{{0,1000}},c2Mode,
            [](DWORD){return true;},[]{return false;},[]{});
        const auto log=reads.commands.str();
        if (response==Reply::FailedC2Alternate) {
            check(!point.timed.successfulReads && point.raw.successfulReads==3 &&
                point.raw.failedReads==3 && point.raw.c2Total==3 && !reads.replacedPointers,
                "a failed alternate counts the original successful buffer and its C2 exactly once");
        } else if (c2Mode) {
            check(!point.different && point.raw.c2Total==1 && point.timed.successfulReads==2 && !point.timed.c2Total &&
                reads.replacedPointers==1 && reads.retries==1 && !reads.commandFailures &&
                log.find("0xfc OK sense 0/0/0 C2 pointers 1 summary 0x1 bitmap OR 0x1")!=std::string::npos &&
                log.find("0x14 OK sense 0/0/0 C2 pointers 0 summary 0x0 bitmap OR 0x0")!=std::string::npos,
                "two successful forms preserve the first bitmap without timing the retry");
        } else {
            const bool failedCheck=response==Reply::FailedAlternate;
            check(!point.timed.successfulReads && point.raw.successfulReads==3 &&
                point.raw.failedReads==(failedCheck ? 3 : 0) && reads.retries==3 &&
                log.find("audio-only 0xf8 OK")!=std::string::npos &&
                (log.find("3/11/0 (medium error)")!=std::string::npos)==failedCheck,
                "silent audio-only retries never supply timings and only real failures carry sense");
        }
    }
    diagnostic=22;
    {
        ScsiDrive test;
        test.Open(L'X');
        plextor=probeCompact=extendedOnly=false;
        reply=Reply::Clean;
        check(test.CheckC2Support() && test.ActiveC2Mode()==C2Mode::ErrorBlock &&
            !test.SupportsC1BlockErrors(),"ordinary MMC discovery prefers the 294-byte bitmap");
        extendedOnly=true;
        check(test.CheckC2Support() && test.ActiveC2Mode()==C2Mode::ErrorPointers &&
            !test.SupportsC1BlockErrors(),"extended MMC fallback has no separate C1 counters");
        extendedOnly=false; // Permit the compact retry after extended discovery.
        BYTE raw[C2_ERROR_SIZE]{};
        auto read=[&](Reply r) {
            reply=r;
            return test.ReadCheckedC2(300,audio.data(),nullptr,c2,raw);
        };
        check(read(Reply::PadOnly) && !c2 && !raw[0],"validation ignores extended padding");
        check(read(Reply::RawTail) && c2==1 && raw[C2_POINTER_BYTES-1]==0x20,
            "validation captures the last bitmap byte");
        check(read(Reply::Positive) && c2==1 && raw[0]==1,"the summary cannot erase a valid pointer");
        check(!read(Reply::BadSummary),"mismatched summary is unusable for validation");
        check(!read(Reply::MediumError),"a successful compact retry cannot hide a medium error");
        check(!read(Reply::ShortExtended),"a successful compact retry cannot hide a short extended transfer");
        check(read(Reply::Unsupported),"negotiated compact reads remain usable");
        plextor=true;
        reply=Reply::Clean;
        check(test.CheckBalanceC2Support(300) && !read(Reply::BlockOnly) && read(Reply::Positive),
            "Plextor block and pointer evidence must agree");
        plextor=false;
        extendedOnly=true;
        for (auto r:{Reply::FailedC2Alternate,Reply::Replaced}) {
            ScsiDrive silent;
            silent.Open(L'X');
            reply=r;
            check(silent.CheckBalanceC2Support(300) && !silent.ReadCheckedC2(300,audio.data(),nullptr,c2,raw),
                "a failed or contradictory alternate cannot validate a silent response");
        }
    }
    // A valid location anywhere in the bitmap must survive, including the
    // last 0x20. A different compact bit with the same count is distinct.
    for (bool extended : {false,true}) {
        ScsiDrive test;
        test.Open(L'X');
        reply=Reply::Clean;
        extendedOnly=extended;
        bool ok=test.CheckC2Support() && test.ActiveC2Mode()==
            (extended ? C2Mode::ErrorPointers : C2Mode::ErrorBlock);
        extendedOnly=false;
        for (auto variant : {BitCase::Valid,BitCase::Repeated,BitCase::Unconfirmed,BitCase::DifferentPosition}) {
            if (!extended && variant!=BitCase::Valid) continue;
            bitCase=variant;
            const bool recheck=variant!=BitCase::Valid;
            const int counted=variant==BitCase::Unconfirmed ? 0 : 1;
            const int pending=variant==BitCase::Unconfirmed || variant==BitCase::DifferentPosition;
            for (bitPosition=0;bitPosition<C2_POINTER_BYTES*8;++bitPosition) {
                auto e=QuickC2::ReadSweepSector(test,300,1,audio.data());
                ok &= e.readable && e.Flagged() && e.pointers==counted && e.trace.unconfirmed==pending &&
                    e.trace.attempts==1+int(recheck) && e.trace.conflictingCounters==recheck &&
                    e.trace.recheck==(recheck ? C2ReadTrace::Recheck::SameAudio : C2ReadTrace::Recheck::None);
            }
            bitPosition=-1;
        }
        check(ok,extended ? "all 2352 positions survive valid extended reads, repeat checks and separate disputed bits"
                          : "all 2352 compact positions count in the shared scan reader");
    }
    BYTE capacity[12]={0,10,0,0,0,1,0,1};
    using DriveCapabilityParsing::ReadBufferKiB;
    check(ReadBufferKiB(capacity,12)==65 && !ReadBufferKiB(capacity,7) && !ReadBufferKiB(capacity,13),
        "capacity requires an exact transfer and rounds a partial KiB up");
    capacity[1]=9;
    check(!ReadBufferKiB(capacity,12),"capacity rejects a truncated declared response");
    return failed ? 1 : 0;
}
