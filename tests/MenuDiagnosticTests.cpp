#define NOMINMAX
#include "../OpticalDrive.h"
#include "../BuildInfo.h"
#include "../MainMenu.h"
#include "../CopyWorkflow.h"
#include "../ArtifactTransaction.h"
#include "../RecoveryRipWorkflow.h"
#include "../CopyQRecovery.h"
#include "../GuiSink.h"
#include "../SurfaceMapPlot.h"
#include "../SurfaceMapView.h"
#include "../MultiPassVerification.h"
#include "../PlayerCompatibility.h"
#include "../SubchannelBurnCheck.h"
#include "../ComprehensiveQuality.h"
#include "../Preservation.h"
#include "../DiagnosticAssessment.h"
#include "../ProtectionCheck.h"
#include "../InterruptHandler.h"
#include "../Recording.h"
#include "../BurnFidelity.h"
#include "../WriteDiscInternal.h"
#include "../PioneerVendor.h"
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <functional>
#include <cstring>
#include <cmath>
#include <set>
#include <stdexcept>

std::array<BYTE, AUDIO_SECTOR_SIZE> RecoveryMode1Sector(DWORD lba);

// Link-time drive double for the actual diagnostic .cpp files. No device is
// opened. Keep transport failures distinct from readable zero-filled data.
namespace {
enum class Mode { SecureCapture, Good, NoAudio, HalfAudio, NoRaw, EmptyRaw, HalfRaw, FormattedOnly, RawRW, BadCrc,
    BadQ, FailSeeks, PartialSeeks, PairFail, OriginFail, CancelControl, CancelQProbe };
Mode mode = Mode::Good;
bool readOnlyCD=false;
using Packet = BurnFidelity::Q;
std::filesystem::path logRoot;
std::function<std::optional<Packet>(DWORD,unsigned)> scripted;
std::map<DWORD,unsigned> attempts;
std::map<DWORD,std::vector<std::pair<unsigned,DWORD>>> qWindows;
std::function<void(DWORD,unsigned,BurnFidelity::PW&)> mutatePW;
int formatted=0, tocReads=0;
BYTE leadOut=70;
Packet Position(DWORD at, BYTE index=1) {
    Packet q{};
    const DWORD absolute=at+150;
    BuildPositionQ(q.data(),0,1,index,BYTE(at/4500),BYTE(at/75%60),BYTE(at%75),
        BYTE(absolute/4500),BYTE(absolute/75%60),BYTE(absolute%75));
    return q;
}
// Track 2 has a TOC start at 500. The original Q transition can differ.
Packet TwoTrackQ(DWORD at,DWORD edge,DWORD start,bool frozen=false) {
    if (at<edge) return Position(at);
    const DWORD relative=at<start ? (frozen ? 0 : start-at) : at-start;
    Packet q{};
    BuildPositionQ(q.data(),0,2,at<start ? 0 : 1,0,BYTE(relative/75),BYTE(relative%75),
        0,BYTE(2+at/75),BYTE(at%75));
    return q;
}
bool verificationFixture=false;
std::function<bool(DWORD,BYTE*)> verifyRead;
std::function<void(DWORD,BYTE*,BYTE*,C2ReadTrace::Command&)> validationRead;
std::function<bool(DWORD,DWORD,BYTE*)> recoveryWindow;
std::function<bool(DWORD,BYTE*,BYTE*,BalanceProbeEvidence*)> recoveryDataRead;
std::function<bool(DWORD,DWORD,BYTE*,C2ReadTrace&)> onAudioBlock;
int audioBlocks=0;
int comparisonBufferKB=2048;
bool rejectMax=false;
std::vector<int> speedRequests;
int fullReadAttempt = 0, targetReads = 0;
int audioReads = 0, rawReads = 0, seekCalls = 0;
struct SeekFixture {
    std::function<bool(DWORD)> onSeek;
    std::function<WORD()> speed;
    int unsupportedAt=0, mediumChangeAt=0, requested=0;
    bool acceptSpeed=true, changeOnUnlock=false;
} seekFixture;
std::vector<DWORD> boundaryReads;
std::vector<int> leadReads;
DWORD leadProbe=MAXDWORD;
std::vector<DWORD> leadProbes;
C2Mode leadMode=C2Mode::ErrorBlock;
bool probeStartedWithDefaultForm=false;
bool allowNegative=false;
std::function<void(BalanceProbeEvidence&)> onLeadProbe;
std::function<void(int,C2ReadTrace::Command&,C2ReadTrace&)> onLeadRead;
std::function<bool(DWORD,int&)> surfaceRead;
std::function<void(DWORD,C2ReadTrace&)> surfaceTrace;
std::shared_ptr<const SurfaceMapPlot> consolePlot;
bool surfacePioneer=false, surfaceC2=true;
DWORD geometryAddress=0;
std::optional<MediaIdentity> surfaceMedia;
bool trayReady=true, lockAccepted=true, signalChange=false;
std::vector<BYTE> fullToc;
DWORD aaAddress=0;
int fullTocReads=0,aaReads=0;
bool cancelFullToc=false,failFullToc=false,shortPlain=false;
std::vector<DWORD> plainOverreads;
std::function<void(DWORD,C2ReadTrace::Command&)> onPlainOverread;

void AppendLeadRecord(int session,int point,int value,bool data=false) {
    const bool number=point==0xa0 || point==0xa1;
    const int frames=value+150;
    const BYTE record[]={BYTE(session),BYTE(data?0x14:0x10),0,BYTE(point),0,0,0,0,
        BYTE(number?value:frames/4500),BYTE(number?0:frames/75%60),BYTE(number?0:frames%75)};
    fullToc.insert(fullToc.end(),std::begin(record),std::end(record));
    fullToc[0]=BYTE((fullToc.size()-2)>>8);
    fullToc[1]=BYTE(fullToc.size()-2);
}
void SingleSessionToc() {
    fullToc={0,0,1,1};
    AppendLeadRecord(1,0xa0,1);
    AppendLeadRecord(1,0xa1,1);
    AppendLeadRecord(1,0xa2,1000);
    AppendLeadRecord(1,1,0);
}
int trayDepth=0, lockCalls=0, unlockCalls=0, identityQueries=0;
void Reset(Mode next) {
    seekFixture={};
    validationRead={}; recoveryWindow={}; recoveryDataRead={}; verifyRead={};
    comparisonBufferKB=2048; rejectMax=false; speedRequests.clear();
    onAudioBlock={}; audioBlocks=0;
    fullToc.clear();aaAddress=0;fullTocReads=aaReads=0;cancelFullToc=failFullToc=shortPlain=false;
    plainOverreads.clear();onPlainOverread={};
    leadProbes.clear();leadMode=C2Mode::ErrorBlock;probeStartedWithDefaultForm=false;
    leadReads.clear();leadProbe=MAXDWORD;allowNegative=false;onLeadProbe={};onLeadRead={};
    consolePlot.reset();
    surfaceRead={};surfaceTrace={};surfacePioneer=false;surfaceC2=true;geometryAddress=0;
    surfaceMedia=MediaIdentity{1,7};trayReady=lockAccepted=true;signalChange=false;
    trayDepth=lockCalls=unlockCalls=identityQueries=0;
    scripted={}; mutatePW={}; attempts.clear(); qWindows.clear(); formatted=tocReads=0; leadOut=70;
    mode = next; readOnlyCD=false; audioReads = rawReads = seekCalls = 0; boundaryReads.clear();
    g_interrupt.SetInterrupted(false);
}
std::string Capture(const std::function<void()>& run) {
    std::ostringstream text;
    auto* previous = std::cout.rdbuf(text.rdbuf());
    try { run(); } catch (...) { std::cout.rdbuf(previous); throw; }
    std::cout.rdbuf(previous);
    return text.str();
}

int RunCopyChecks(OpticalDrive& drive, const std::filesystem::path& folder) {
    namespace fs = std::filesystem;
    int failures=0;
    auto check=[&](bool ok,const char* label) {
        std::cout<<(ok ? "[PASS] " : "[FAIL] ")<<"1: "<<label<<'\n';
        if (!ok) ++failures;
    };
    constexpr DWORD A=AUDIO_SECTOR_SIZE;
    DiscInfo disc;
    SecureRipConfig cfg;
    SecureRipResult result;
    CopyQRecovery::Report q;
    auto add=[&](DWORD first,DWORD last,bool audio) {
        auto& t=disc.tracks.emplace_back();
        t.trackNumber=static_cast<int>(disc.tracks.size());
        t.startLBA=t.pregapLBA=t.index01LBA=first;
        t.endLBA=last;
        t.isAudio=audio;
        t.session=1;
        disc.leadOutLBA=last+1;
    };
    auto setup=[&](DWORD count=1,bool audio=true) {
        Reset(Mode::Good);
        disc={}; cfg={}; result={}; q={};
        disc.mediaIdentity=surfaceMedia;
        disc.includeSubchannel=false;
        disc.loggingOutput=LogOutput::File;
        cfg.useC2=false;
        cfg.minPasses=cfg.maxPasses=cfg.requiredMatches=2;
        add(0,count-1,audio);
    };
    auto read=[&](bool burst=false,std::function<void(int,int)> progress={}) {
        bool ok=false;
        Capture([&] {
            ok=burst ? drive.ReadDiscBurst(disc,progress) : drive.ReadDiscSecure(disc,cfg,result,progress);
        });
        return ok;
    };
    auto contents=[](const fs::path& file) {
        std::ifstream stream(file);
        return std::string(std::istreambuf_iterator<char>(stream),{});
    };
    auto hash=[](const std::vector<BYTE>& sector) {
        uint32_t value=2166136261u;
        for (size_t i=0;i<A;++i) value=(value^sector[i])*16777619u;
        return value;
    };
    auto stopped=[] { return g_interrupt.IsInterrupted(); };

    {
        setup(100);
        disc.includeSubchannel=true;
        disc.rawSectors.assign(100,std::vector<BYTE>(RAW_SECTOR_SIZE,0x5a));
        std::vector<BurnFidelity::PW> before;
        for (DWORD at=0;at<100;++at) {
            BurnFidelity::PW pw{};
            pw[0]=0x81;
            auto packet=Position(at>=40 && at<45 ? at-3 : at);
            if (at==65) {
                EncodeMCN(packet.data(),"0075677229726",BYTE(at));
                packet[0]|=0x40;
                SubchannelFillCRC(packet.data());
            }
            BurnFidelity::Overlay(pw,packet);
            before.push_back(pw);
            std::copy(pw.begin(),pw.end(),disc.rawSectors[at].begin()+A);
            disc.readLog.emplace_back(at,1,1.0);
        }
        const auto saved=disc.rawSectors;
        scripted=[](DWORD at,unsigned){return Position(at);};
        bool copied=false;
        Capture([&]{copied=CopyQRecovery::Run(drive.GetDriveRef(),disc,q,4);});
        bool bytesUnchanged=true;
        for (DWORD at=0;at<100;++at) {
            auto expected=before[at];
            BurnFidelity::Overlay(expected,Position(at));
            bytesUnchanged=bytesUnchanged && std::equal(expected.begin(),expected.end(),disc.rawSectors[at].begin()+A)
                && std::equal(saved[at].begin(),saved[at].begin()+A,disc.rawSectors[at].begin());
        }
        check(copied && q.recovered.size()==6 && q.reads==12 && q.timingErrors==6 && q.displaced==5 &&
            q.recoveredDisplaced==5 && q.validatedAudio==100 && q.originalPW==before && bytesUnchanged,
            "targeted recovery replaces displaced and invalid metadata Q only after matching rereads");
        const auto base=(folder/L"captured").wstring();
        ArtifactTransaction publication(base,stopped);
        PreservationManifestContext context;
        context.qRecovery=&q;
        bool published=DiscCopy::StageLogs(drive,disc,q,nullptr,publication,base,context.artifacts) &&
            PublishPreservationSet(publication,disc,context,base+L".manifest.json");
        std::ifstream file(base+L".original.sub",std::ios::binary);
        const std::string original(std::istreambuf_iterator<char>(file),{});
        check(published && original==std::string(reinterpret_cast<const char*>(before.data()),before.size()*96) &&
            contents(base+L".manifest.json").find("captured.original.sub")!=std::string::npos &&
            contents(base+L".log").find("Validated coverage 100 / 100")!=std::string::npos,
            "the untouched original P-W and the capture report participate in manifest publication");
        disc.rawSectors=saved;
        const auto status=CopyQRecovery::CheckCopy(disc,q,
            [](const auto& t,unsigned){return Position(t.lba-1);},stopped,{});
        check(status==CopyQRecovery::Status::Complete && q.unresolved.size()==6 && q.vetoed.size()==6 &&
            q.validatedAudio==94 && disc.rawSectors==saved,
            "consistent repeats at the wrong address never become repairs");
        unsigned reads=0;
        const auto interrupted=CopyQRecovery::CheckCopy(disc,q,
            [&](const auto& t,unsigned){++reads;return Position(t.lba);},[&]{return reads>=7;},{});
        check(interrupted==CopyQRecovery::Status::Cancelled && disc.rawSectors==saved,
            "cancelling after a reread pair leaves the working capture untouched");
        disc.tracks[0].endLBA=39;
        add(40,99,true);
        auto& second=disc.tracks[1];
        second.index01LBA=second.startLBA=50;
        auto clock=[](DWORD at){
            auto packet=Position(at);
            if(at>=40) BuildPositionQ(packet.data(),0,2,at<50 ? 0 : 1,0,0,
                BYTE(at<50 ? 50-at : at-50),0,BYTE(2+at/75),BYTE(at%75));
            return packet;
        };
        for (DWORD at=0;at<100;++at) {
            auto packet=clock(at);
            if (at==40) { packet[5]=9; SubchannelFillCRC(packet.data()); }
            BurnFidelity::PW pw{};
            BurnFidelity::Overlay(pw,packet);
            std::copy(pw.begin(),pw.end(),disc.rawSectors[at].begin()+A);
        }
        const auto gap=CopyQRecovery::CheckCopy(disc,q,
            [&](const auto& t,unsigned){return clock(t.lba);},stopped,{});
        check(gap==CopyQRecovery::Status::Complete && q.reads==2 && q.recovered==std::vector<DWORD>{40} &&
            q.validatedAudio==100 && q.timingErrors==1,"a bad first countdown is the only pregap reread target");
    }

    for (bool frozen:{false,true}) {
        setup(500);
        add(500,999,true);
        disc.includeSubchannel=true;
        auto& second=disc.tracks[1];
        second.pregapUnresolved=!frozen;
        const DWORD edge=frozen ? 503 : 490, start=frozen ? 505 : 500;
        if (frozen) second.qIndexes=QTrackIndexes{edge,start};
        std::vector<BurnFidelity::PW> captured(1000);
        for (DWORD at=0;at<1000;++at) {
            auto& pw=captured[at];
            pw.fill(at>=edge && at<start ? 0x82 : 0x02);
            BurnFidelity::Overlay(pw,TwoTrackQ(at,edge,start,frozen));
            auto& bytes=disc.rawSectors.emplace_back(RAW_SECTOR_SIZE,BYTE{0x55});
            std::copy(pw.begin(),pw.end(),bytes.begin()+A);
        }
        const auto saved=disc.rawSectors;
        auto repeat=[&](const CopyQRecovery::Target& t,unsigned) {
            return BurnFidelity::Extract(captured[t.lba]);
        };
        const auto status=CopyQRecovery::CheckCopy(disc,q,repeat,stopped,{});
        const auto file=(folder/(frozen ? L"flat.sub" : L"unresolved.sub")).wstring();
        std::ofstream(file,std::ios::binary).write(reinterpret_cast<const char*>(captured.data()),1000*96);
        std::vector<bool> veto(1000);
        for (DWORD at:q.vetoed) veto.at(at)=true;
        BurnFidelity::Image image;
        image.sectors=1000;
        image.tracks.emplace_back(1,0,0);
        image.tracks.emplace_back(2,500,500);
        image.mode=frozen ? BurnMode::Playback : BurnMode::Archival;
        check(status==CopyQRecovery::Status::Complete && q.originalPW==captured && saved==disc.rawSectors &&
            disc.tracks[0].endLBA==499 && second.pregapLBA==500 && second.startLBA==500 &&
            second.pregapUnresolved==!frozen && second.qIndexes.has_value()==frozen &&
            q.validatedAudio==1000 && !q.reads && q.unresolved.empty() && q.vetoed.empty() &&
            image.Load(file,stopped,{},{},{},{},veto) &&
            (frozen ? image.tracks[1].playbackEdge==498ul : image.sub==captured),
            frozen ? "a confirmed displaced frozen gap survives copy and playback preparation" :
            "a captured countdown resolves a provisional split for archival writing without changing the TOC");
        if (frozen) {
            second.qIndexes.reset();
            second.pregapUnresolved=true;
            check(CopyQRecovery::CheckCopy(disc,q,repeat,stopped,{})==CopyQRecovery::Status::Complete &&
                q.originalPW==captured && saved==disc.rawSectors && !q.reads && q.validatedAudio==1000 &&
                !second.qIndexes && second.pregapLBA==500 && second.startLBA==500,
                "independent elapsed clocks resolve a missing Q start after the provisional TOC edge");
            second.pregapUnresolved=false;
            second.qIndexes=QTrackIndexes{edge,start};
        }
        // A bad elapsed clock cannot confer credibility on the gap.
        auto bad=TwoTrackQ(start+1,edge,start,frozen);
        bad[5]=0;
        SubchannelFillCRC(bad.data());
        BurnFidelity::Overlay(captured[start+1],bad);
        std::copy(captured[start+1].begin(),captured[start+1].end(),disc.rawSectors[start+1].begin()+A);
        const auto damaged=disc.rawSectors;
        check(CopyQRecovery::CheckCopy(disc,q,repeat,stopped,{})==CopyQRecovery::Status::Complete &&
            q.originalPW==captured && disc.rawSectors==damaged &&
            std::find(q.vetoed.begin(),q.vetoed.end(),edge)!=q.vetoed.end(),
            frozen ? "a broken elapsed clock cannot validate a frozen gap" :
            "a provisional split still rejects an uncorroborated countdown");
    }

    setup(3);
    cfg.minPasses=cfg.maxPasses=cfg.requiredMatches=1;
    verifyRead=[](DWORD at,BYTE* bytes) {
        std::memset(bytes,++attempts[at],AUDIO_SECTOR_SIZE);
        return true;
    };
    disc.readLog.emplace_back(123,9,1.0);
    check(read() && audioReads==3 && result.singlePassSectors==3 && !result.secureSectors &&
        !result.log.entries.back().verified && disc.rawSectors[2][0]==1 && disc.readLog.size()==3 &&
        std::get<0>(disc.readLog.front())==0 && std::get<1>(disc.readLog.back())==1,
        "standard single pass retains the first clean audio without claiming independent matches");
    verifyRead=[](DWORD at,BYTE* data) {
        std::memset(data,0xcd,12);
        return at!=1 || ++attempts[50]>1;
    };
    check(read() && audioReads==7 && !disc.errorCount && disc.readLog.size()==3,
        "single pass retries just the failed transfer and resets the previous read log");

    setup(30);
    check(read(true) && disc.readLog.size()==30 && std::get<0>(disc.readLog.back())==29 &&
        std::get<1>(disc.readLog[26])==1 && std::get<2>(disc.readLog[0])>=0,
        "burst logs every sector including the last short batch");
    for (bool burst:{false,true}) {
        setup();
        recoveryWindow=[](DWORD,DWORD,BYTE* bytes) {bytes[0]=0x56;return false;};
        verifyRead=[](DWORD,BYTE* bytes) {std::memset(bytes,0x91,100);return false;};
        check(read(burst) && disc.errorCount==1 && disc.badSectors==std::vector<DWORD>{0} &&
            disc.rawSectors[0]==std::vector<BYTE>(A,0) && disc.readLog.size()==1 &&
            DiscCopy::MustAbort(disc,1,false) && !DiscCopy::MustAbort(disc,2,false),
            burst ? "burst clears short batch and single transfers" : "secure never publishes a short transfer prefix");

        setup(3);
        ++surfaceMedia->changeCount;
        check(!read(burst) && !disc.mediaIdentity && !audioReads && !trayDepth,
            burst ? "burst rejects a disc swapped during setup" : "secure rejects a disc swapped during setup");
        setup(3);
        check(!read(burst,[](int completed,int total){if(completed==total) ++surfaceMedia->changeCount;}) &&
            !disc.mediaIdentity && !trayDepth,
            burst ? "burst checks identity after its final batch" : "secure checks identity before a second pass");
        setup(1,false);
        disc.mediaIdentity.reset();
        surfaceMedia.reset();
        recoveryDataRead=[](DWORD,BYTE*,BYTE*,BalanceProbeEvidence* evidence) {
            if (evidence) evidence->mediumChanged=true;
            return false;
        };
        check(!read(burst) && !trayDepth,
            burst ? "burst stops on unit attention without an insertion counter" :
                "secure stops on unit attention without an insertion counter");
    }

    setup(12);
    disc.includeSubchannel=true;
    scripted=[](DWORD at,unsigned) {
        auto packet=Position(at);
        if (at==4) packet[11]^=1;
        return packet;
    };
    bool ok=read(true);
    scripted=[](DWORD at,unsigned) {++surfaceMedia->changeCount;return Position(at);};
    {
        RecoverySource source(drive.GetDriveRef(),disc);
        Capture([&] {ok=ok && !CopyQRecovery::Run(drive.GetDriveRef(),disc,q,4,nullptr,
            [&]{return !source.Current();});});
    }
    check(ok && !disc.mediaIdentity && q.reads==1 && q.recovered.empty(),
        "changed media cannot supply a Q repair to a full-disc copy");

    for (int preparation:{0,1,2}) {
        setup(256);
        cfg.mode=SecureRipMode::Fast;
        disc.driveSupportsAccurateStream=true;
        comparisonBufferKB=preparation ? 8 : 0;
        onAudioBlock=[&](DWORD,DWORD,BYTE*,C2ReadTrace&) {return preparation==2;};
        verifyRead=[](DWORD,BYTE* bytes) {std::memset(bytes,0x55,AUDIO_SECTOR_SIZE);return true;};
        ok=read() && disc.badSectors.empty() && disc.rawSectors[0][0]==0x55;
        if (preparation==2)
            check(ok && audioBlocks>0 && result.secureSectors==256 && audioReads==512,
                "successful disjoint eviction permits matching audio votes on Accurate Stream drives");
        else
            check(ok && !result.secureSectors && result.unsecureSectors==256 && !result.securityConfidence &&
                audioReads==256 && (preparation==0 ? !audioBlocks : audioBlocks>0),
                preparation ? "a failed eviction cannot certify cached audio" :
                    "unknown cache size leaves Accurate Stream audio unconfirmed");
    }
    setup(256);
    cfg.mode=SecureRipMode::Standard;
    comparisonBufferKB=8;
    verifyRead=[](DWORD at,BYTE* bytes) {
        bytes[0]=(at==2 && ++attempts[at]==1) ? 1 : 2;
        return true;
    };
    onAudioBlock=[](DWORD,DWORD,BYTE*,C2ReadTrace&) {return attempts[2]<3;};
    recoveryWindow=[](DWORD,DWORD n,BYTE* bytes) {std::memset(bytes,2,n*AUDIO_SECTOR_SIZE);return true;};
    check(read() && result.secureSectors==255 && result.unsecureSectors==1 &&
        result.problemSectors.front().lba==2 && !result.byteRecoveredSectors,
        "failed cache preparation in final retry and byte rescue cannot earn quorum");

    setup(16);
    cfg.mode=SecureRipMode::Fast;
    comparisonBufferKB=0;
    disc.includeSubchannel=true;
    scripted=[](DWORD at,unsigned)->std::optional<Packet> {
        if(at==3) return {};
        return Position(at);
    };
    recoveryWindow=[](DWORD,DWORD n,BYTE* bytes) {
        std::memset(bytes,0x73,n*AUDIO_SECTOR_SIZE);
        return true;
    };
    check(read() && result.partialSectors==1 && result.unconfirmedBytes==A && !result.secureSectors &&
        !disc.errorCount && disc.missingSubchannelSectors==1 && disc.rawSectors[3][0]==0x73 &&
        result.log.entries.back().hash==hash(disc.rawSectors[3]),
        "unavailable cache leaves other sectors unconfirmed without suppressing a readable partial rescue");

    setup(256);
    cfg.mode=SecureRipMode::Standard;
    cfg.minPasses=cfg.maxPasses=3;
    comparisonBufferKB=8;
    verifyRead=[](DWORD at,BYTE* bytes) {
        if (at!=3) return true;
        const auto pass=++attempts[at];
        bytes[0]=pass<=2 ? 0x52 : 0x12;
        return pass<=3;
    };
    recoveryWindow=[](DWORD,DWORD,BYTE*) {return false;};
    check(read() && result.unsecureSectors==1 && !disc.errorCount &&
        disc.rawSectors[3][0]==0x52 && result.problemSectors.front().matchingPasses==2 &&
        result.log.entries.back().hash==hash(disc.rawSectors[3]),
        "two matching earlier captures survive a later outlier followed by failed retries");

    for (unsigned validAttempt:{0u,2u,3u}) {
        setup(1,false);
        recoveryDataRead=[&](DWORD at,BYTE* bytes,BYTE*,BalanceProbeEvidence*) {
            const auto pass=++attempts[at];
            auto data=RecoveryMode1Sector(at+(pass==1));
            if (pass>1 && pass!=validAttempt) data[25]^=1;
            std::copy(data.begin(),data.end(),bytes);
            return true;
        };
        ok=read();
        if (validAttempt)
            check(ok && attempts[0]==validAttempt && result.secureSectors==1 && !disc.errorCount &&
                ValidateRawDataSector(disc.rawSectors.front().data(),0).valid,
                validAttempt==2 ? "a valid retry replaces wrong-address data" :
                    "final per-sector retry rejects bad EDC and ECC before accepting valid MODE1");
        else
            check(ok && attempts[0]>=3 && !result.secureSectors && result.unsecureSectors==1 &&
                disc.errorCount==1 && DiscCopy::MustAbort(disc,1,false),
                "repeated corrupt MODE1 reads cannot be reported secure");
    }
    setup(1,false);
    recoveryDataRead=[](DWORD at,BYTE* bytes,BYTE*,BalanceProbeEvidence*) {
        auto data=RecoveryMode1Sector(at);
        data[21]^=4;
        std::copy(data.begin(),data.end(),bytes);
        return true;
    };
    DataValidationSummary validation;
    check(read(true) && ValidateDataTracks(disc,validation) && !validation.AllValid() &&
        DiscCopy::MustAbort(disc,1,!validation.AllValid()) && !DiscCopy::MustAbort(disc,3,true),
        "strict burst rejects a transport-successful invalid data sector while skip retains the report");

    setup(256);
    cfg.mode=SecureRipMode::Fast;
    comparisonBufferKB=8;
    verifyRead=[](DWORD at,BYTE* bytes) {
        std::memset(bytes,0x44,AUDIO_SECTOR_SIZE);
        return at!=3 || ++attempts[at]==1;
    };
    int windows=0;
    recoveryWindow=[&](DWORD,DWORD n,BYTE* bytes) {
        std::memset(bytes,0x99,n*A);
        return ++windows==1;
    };
    check(read() && windows>1 && result.unsecureSectors==1 && !disc.errorCount && disc.badSectors.empty() &&
        disc.rawSectors[3]==std::vector<BYTE>(A,0x44) && result.problemSectors.front().matchingPasses==1 &&
        result.problemSectors.front().finalHash==hash(disc.rawSectors[3]),
        "a clean baseline survives failed retries and a weaker unconfirmed rescue");
    setup(256);
    cfg.mode=SecureRipMode::Fast;
    comparisonBufferKB=8;
    disc.includeSubchannel=true;
    scripted=[](DWORD at,unsigned)->std::optional<Packet> {
        if(at==3) return {};
        return Position(at);
    };
    recoveryWindow=[](DWORD,DWORD n,BYTE* bytes) {
        std::memset(bytes,0x73,n*AUDIO_SECTOR_SIZE);
        return true;
    };
    check(read() && result.byteRecoveredSectors==1 && !disc.errorCount && disc.missingSubchannelSectors==1 &&
        DiscCopy::MustAbort(disc,1,false) && !DiscCopy::MustAbort(disc,2,false),
        "strict mode still requires physical P-W after successful audio-only rescue");
    check(!result.log.entries.empty() && result.log.entries.back().phase==3 &&
        result.log.entries.back().bytesConfirmed==A && result.log.entries.back().rescuePasses>=2 &&
        result.log.entries.back().hash==hash(disc.rawSectors[3]) && disc.rawSectors[3][0]==0x73,
        "final secure log hash follows the selected rescue payload");

    for (int offset:{-1,1}) {
        setup(10);
        add(20,21,true);
        disc.tracks[1].pregapLBA=10;
        disc.pregapMode=PregapMode::Skip;
        disc.driveOffset=offset;
        disc.rawSectors.assign(12,std::vector<BYTE>(RAW_SECTOR_SIZE,0x71));
        std::fill_n(disc.rawSectors[10].begin(),A,BYTE{0x22});
        Capture([&] {DiscCopy::CorrectOffset(drive,disc);});
        check(disc.rawSectors[9][A-1]==(offset>0 ? 0 : 0x71) &&
            disc.rawSectors[10][0]==(offset<0 ? 0 : 0x22) &&
            disc.rawSectors[9][A]==0x71 && disc.rawSectors[10][A]==0x71,
            "copy pads missing offset samples on the appropriate side of a skipped gap");
    }
    setup(2,false);
    disc.rawSectors.assign(2,std::vector<BYTE>(RAW_SECTOR_SIZE,0x61));
    check(!DiscCopy::MissingAudio(disc),"data-only selections do not trigger the silence guard");
    add(6,6,true);
    disc.tracks[1].pregapLBA=2;
    disc.pregapMode=PregapMode::Skip;
    disc.rawSectors.emplace_back(RAW_SECTOR_SIZE,BYTE{});
    disc.rawSectors.back()[A]=0x81;
    check(DiscCopy::MissingAudio(disc),"nonzero data sectors and P-W cannot mask a silent audio track");
    disc.rawSectors.back()[A-1]=1;
    check(!DiscCopy::MissingAudio(disc),"the final audio byte counts even in a packed mixed-mode image");

    const auto plain=DiscCopy::SpaceRequired(disc,false,cfg);
    const auto generated=DiscCopy::SpaceRequired(disc,true,cfg);
    disc.includeSubchannel=true;
    const auto raw=DiscCopy::SpaceRequired(disc,false,cfg);
    disc.pregapMode=PregapMode::Separate;
    const auto split=DiscCopy::SpaceRequired(disc,false,cfg);
    cfg.mode=SecureRipMode::Paranoid;
    cfg.maxPasses=8;
    check(plain>3*A && generated>=plain+3*SUBCHANNEL_SIZE && raw>=generated &&
        split>=raw+4*RAW_SECTOR_SIZE && DiscCopy::SpaceRequired(disc,false,cfg)>split,
        "disk preflight includes generated and physical SUB, separate gaps, reports and secure passes");
    disc.tracks[1].endLBA=MAXDWORD;
    check(DiscCopy::SpaceRequired(disc,false,cfg)>uint64_t{MAXDWORD}*RAW_SECTOR_SIZE,
        "space estimates widen sectors before addition and multiplication");

    setup(8);
    verifyRead=[](DWORD at,BYTE* data) {
        data[0]=0x28;
        return at!=1 && (at!=5 || ++attempts[at]==1);
    };
    recoveryWindow=[](DWORD,DWORD,BYTE*) {return false;};
    const auto base=(folder/L"menu1").wstring();
    const fs::path image=base+L".bin", manifest=base+L".manifest.json";
    const fs::path log=base+L".log", secureLog=base+L"_secure.log";
    ok=read();
    {
        ArtifactTransaction files(base,stopped);
        PreservationManifestContext context;
        context.workflow="Full-disc copy";
        context.copyReadMode="Fast";
        context.copyRead=&result;
        std::vector<DWORD> mismatches;
        Capture([&] {
            ok=ok && drive.StageImage(disc,base,files) &&
                drive.VerifyWrittenArtifacts(files.NamedPath(base).wstring(),disc,mismatches);
            context.artifacts=CollectPreservationArtifacts(files.NamedPath(base).wstring(),disc);
            ok=ok && DiscCopy::StageLogs(drive,disc,q,&result,files,base,context.artifacts) &&
                PublishPreservationSet(files,disc,context,manifest.wstring());
        });
    }
    const auto json=contents(manifest);
    check(ok && json.find("\"unreadable_sectors\": 1")!=std::string::npos &&
        json.find("\"unreadable_lbas\": [1]")!=std::string::npos &&
        json.find("\"unconfirmed_sectors\": 1")!=std::string::npos &&
        json.find("\"unconfirmed_lbas\": [5]")!=std::string::npos,
        "manifest separates unreadable LBAs from usable but unconfirmed captures");
    check(ok && contents(log).find("LBA,Track,ReadTimeMs\n0,1,")!=std::string::npos &&
        contents(secureLog).find("RescuePasses,BytesConfirmed")!=std::string::npos &&
        json.find("menu1.log")!=std::string::npos && json.find("menu1_secure.log")!=std::string::npos,
        "copy publishes and hashes both required logs without a Q report");
    for (bool secure:{false,true}) {
        ArtifactTransaction files(base,stopped);
        std::vector<std::wstring> artifacts;
        fs::create_directories(files.NamedPath(secure ? secureLog : log));
        check(!DiscCopy::StageLogs(drive,disc,q,&result,files,base,artifacts) &&
            contents(manifest)==json,secure ? "secure log write failure blocks publication" :
                "read log write failure blocks publication");
    }
    const auto original=contents(image);
    {
        bool asked=false;
        ArtifactTransaction files(base,stopped,[&](const auto& paths) {
            asked=paths==std::vector<fs::path>{image,log}; return false;
        });
        std::ofstream(files.StageNamed(image))<<"replacement";
        std::ofstream(files.StageNamed(log))<<"replacement";
        check(!files.Commit() && asked && contents(image)==original,
            "declining replacement protects the full existing set including logs");
    }
    const fs::path late=base+L"_late.log";
    {
        ArtifactTransaction files(base,stopped,[&](const auto&) {
            std::ofstream(late)<<"other writer";
            return true;
        });
        std::ofstream(files.StageNamed(image))<<"replacement";
        std::ofstream(files.StageNamed(late))<<"replacement";
        check(!files.Commit() && contents(image)==original && contents(late)=="other writer",
            "a destination created during confirmation is protected and earlier installs roll back");
    }
    {
        std::vector<DWORD> mismatches;
        ArtifactTransaction files(base,stopped);
        std::ofstream(files.StageNamed(image))<<"replacement";
        g_interrupt.SetInterrupted(true);
        bool verified=true,staged=true;
        Capture([&] {verified=drive.VerifyWrittenArtifacts(base,disc,mismatches);staged=drive.StageImage(disc,base,files);});
        check(!verified && !staged && !files.Commit() && contents(image)==original,
            "Stop after Q blocks staging, write-back verification and commit");
        g_interrupt.SetInterrupted(false);
    }
    {
        int polls=0;
        ArtifactTransaction files(base,[&] {return ++polls>=3;});
        PreservationManifestContext context;
        const auto staged=files.StageNamed(image);
        std::ofstream(staged,std::ios::binary)<<std::string(1100000,'x');
        context.artifacts.push_back(staged.wstring());
        check(!PublishPreservationSet(files,disc,context,manifest.wstring()) && polls==3 && contents(image)==original,
            "Stop interrupts streaming artifact hashes before publication");
    }
    {
        ArtifactTransaction files(base,[&] {return contents(image)=="replacement";},[](const auto&){return true;});
        std::ofstream(files.StageNamed(image))<<"replacement";
        check(!files.Commit() && contents(image)==original,"Stop after the final rename restores the old image");
    }
    {
        ArtifactTransaction files(base,stopped,[](const auto&){return true;});
        std::ofstream(files.StageNamed(image))<<"replacement";
        check(files.Commit() && contents(image)=="replacement" && MenuOutcome::StepOutcome(1,0,true)==0 &&
            MenuOutcome::StepOutcome(1,1,true)==2,
            "approved replacement commits and a later Stop does not relabel the published copy");
    }
    Reset(Mode::Good);
    return failures;
}

int RunRecoveryChecks(OpticalDrive& drive, const std::filesystem::path& folder) {
    int failures=0;
    auto check=[&](bool ok,const char* label) {
        std::cout<<(ok ? "[PASS] " : "[FAIL] ")<<"6: "<<label<<'\n';
        if (!ok) ++failures;
    };
    constexpr DWORD A=AUDIO_SECTOR_SIZE;
    DiscInfo disc;
    RecoveryRipConfig cfg;
    RecoveryRipResult result;
    RecoveryCheckpoint state;
    RecoveryCheckpointEntry saved;
    std::vector<BYTE> payload;
    std::wstring path;
    auto add=[&](DWORD start,DWORD end,bool audio) {
        TrackInfo track;
        track.trackNumber=static_cast<int>(disc.tracks.size())+1;
        track.startLBA=track.pregapLBA=track.index01LBA=start;
        track.endLBA=end;
        track.isAudio=audio;
        disc.tracks.push_back(track);
        disc.leadOutLBA=end+1;
    };
    auto setup=[&](const wchar_t* name=L"",bool mixed=false) {
        if (!path.empty()) state.RemoveFiles();
        Reset(Mode::Good);
        disc={}; cfg={};
        cfg.cacheDefeat=cfg.useC2TieBreak=false;
        disc.includeSubchannel=false;
        disc.mediaIdentity=surfaceMedia;
        disc.pregapMode=PregapMode::Include;
        add(0,mixed ? 31 : 63,!mixed);
        if (mixed) add(32,63,true);
        path=*name ? (folder/name).wstring() : L"";
    };
    auto run=[&](std::function<void(int,int)> progress={}) {
        state.Close();
        result={};
        bool ok=false;
        Capture([&]{ok=drive.ReadDiscRecovery(disc,cfg,result,progress,path,&state);});
        return ok;
    };
    // A reproducible byte pattern with enough variation to identify frame shifts.
    auto fill=[](DWORD at,DWORD count,BYTE* dest,int shift=0) {
        for (DWORD j=0;j<count*A;++j) {
            unsigned v=at*A+j+shift;
            v^=v>>16; v*=0x7feb352du; v^=v>>15;
            dest[j]=BYTE(v>>8);
        }
    };
    auto matches=[&](DWORD lba,int shift=0) {
        std::array<BYTE,A> expected{};
        fill(lba,1,expected.data(),shift);
        return disc.rawSectors.size()>lba && disc.rawSectors[lba].size()>=A &&
            std::equal(expected.begin(),expected.end(),disc.rawSectors[lba].begin());
    };
    auto misses=[](DWORD first,DWORD count,DWORD bad) {
        return first<=bad && bad<first+count;
    };

    setup(L"recover-empty");
    int readShift=0;
    recoveryWindow=[&](DWORD at,DWORD count,BYTE* bytes){fill(at,count,bytes,readShift);return true;};
    verifyRead=[&](DWORD at,BYTE* bytes){fill(at,1,bytes,readShift);return true;};
    onAudioBlock=[&](DWORD at,DWORD count,BYTE* bytes,C2ReadTrace&){fill(at,count,bytes,readShift);return true;};
    bool empty=!run([](int n,int){if (!n) g_interrupt.SetInterrupted(true);}) &&
        state.IsOpen() && !state.LoadedSectorCount();
    g_interrupt.SetInterrupted(false);
    disc.driveOffset=1;
    readShift=-4;
    check(empty && run() && state.ReferenceDriveOffset()==1 && !result.resumedSectors,
        "a header-only checkpoint adopts the next drive's coordinate before accepting sectors");
    disc.driveOffset=0;
    readShift=0;
    const bool reopened=run() && result.resumedSectors==64 && disc.driveOffset==1 && result.verifiedAudio==64;
    if (reopened) Capture([&]{drive.ApplyOffsetCorrection(disc,true);});
    check(reopened && matches(10),
        "the new reference survives reopening the checkpoint on the original drive");

    setup(L"recover-pw");
    disc.includeSubchannel=true;
    scripted=[](DWORD at,unsigned)->std::optional<Packet>{
        if (at==10) return {};
        return Position(at);
    };
    recoveryWindow=[&](DWORD first,DWORD count,BYTE* bytes) {
        fill(first,count,bytes); return true;
    };
    bool ready=run() && result.subchannelFailures==1 && state.ReadSector(10,payload,saved) &&
        !saved.subchannelValid && saved.confirmedBytes==A && matches(10);
    int pcmAttempts=0;
    recoveryWindow=[&](DWORD first,DWORD count,BYTE* bytes) {
        if (misses(first,count,10)) {fill(first,count,bytes,4);return !pcmAttempts++;}
        fill(first,count,bytes);return true;
    };
    scripted=[](DWORD at,unsigned){return Position(at);};
    check(ready && run() && !pcmAttempts && !result.partial && !result.subchannelFailures &&
        state.ReadSector(10,payload,saved) && saved.confirmedBytes==A && saved.subchannelValid && matches(10),
        "a P-W retry preserves all confirmed PCM and replaces only the missing subchannel");
    saved.status=CheckpointSectorStatus::Partial;
    saved.confirmedBytes=A-2;
    ready=state.WriteSector(10,payload,saved) && state.Flush();
    check(ready && run() && result.partial==1 && matches(10) && state.ReadSector(10,payload,saved) &&
        saved.confirmedBytes==A-2, "a worse partial audio attempt cannot degrade saved audio evidence");

    for (int shift : {-4,4}) {
        setup();
        verifyRead=[](DWORD at,BYTE* dest){std::memset(dest,0,A);return at!=10;};
        int windows=0;
        recoveryWindow=[&](DWORD first,DWORD count,BYTE* dest) {
            fill(first,count,dest,windows++ ? 0 : shift);return true;
        };
        check(run() && windows==3 && result.recovered==1 && matches(10) && !result.sectorResults.empty() &&
            result.sectorResults.front().maxJitterSamples==1,
            "the nominal majority anchors a first read displaced by one stereo frame");
    }

    setup();
    cfg.cacheDefeat=true;
    comparisonBufferKB=1;
    disc.tracks.front().endLBA=255; disc.leadOutLBA=256;
    verifyRead=[](DWORD at,BYTE* bytes){std::memset(bytes,0,A);return at!=10;};
    onAudioBlock=[](DWORD,DWORD,BYTE*,C2ReadTrace&){return false;};
    check(run() && audioBlocks>0 && !result.recovered && !result.verifiedAudio && result.partial==256 &&
        result.confidence==0 && !result.sectorResults.empty() && result.sectorResults.front().passesUsed==1,
        "failed eviction cannot turn cached copies into independent votes");
    onAudioBlock={};
    check(run() && result.recovered==1 && result.verifiedAudio==255 && result.confidence==100,
        "sufficient independent eviction traffic permits normal rescue");
    comparisonBufferKB=0;
    check(run() && result.partial==256 && result.confidence==0,
        "unknown cache size leaves reads unconfirmed");

    for (int offset : {-1,1}) {
        setup();
        disc.pregapMode=PregapMode::Skip;
        disc.driveOffset=offset;
        disc.tracks[0].endLBA=9;
        add(20,63,true);
        disc.tracks[1].pregapLBA=10;
        for (const auto& t:disc.tracks) {
            for (DWORD at=t.startLBA;at<=t.endLBA;++at) {
                auto& row=disc.rawSectors.emplace_back(RAW_SECTOR_SIZE,BYTE{42});
                std::fill_n(row.begin(),A,BYTE(t.trackNumber));
            }
        }
        Capture([&]{drive.ApplyOffsetCorrection(disc,true);});
        const auto& before=disc.rawSectors[9];
        const auto& after=disc.rawSectors[10];
        check(before[A-1]==(offset>0 ? 0 : 1) && after[0]==(offset<0 ? 0 : 2) &&
            before[A-5]==1 && after[4]==2 && before[A]==42 && after[A]==42,
            "offset padding never borrows samples across an omitted pregap or shifts P-W");
    }

    setup(L"recover-last-pw");
    disc.includeSubchannel=true;
    scripted=[](DWORD at,unsigned attempt)->std::optional<Packet> {
        if (at==63 && attempt==1) return {};
        if (at==63) surfaceMedia=MediaIdentity{1,8};
        return Position(at);
    };
    check(!run() && !disc.mediaIdentity && state.ReadSector(63,payload,saved) &&
        !saved.subchannelValid && saved.status==CheckpointSectorStatus::Baseline,
        "the last audio P-W retry checks insertion identity before saving");

    setup(L"recover-media");
    surfaceMedia=MediaIdentity{1,8};
    check(!run() && !state.IsOpen() && !disc.mediaIdentity && !audioReads,
        "a swapped disc after prescan cannot open recovery files");
    setup();
    check(!run([](int n,int total){if (n==total) surfaceMedia=MediaIdentity{1,8};}) &&
        !disc.mediaIdentity,"a changed generation at the end of baseline aborts the sweep");
    setup(L"recover-attention",true);
    recoveryDataRead=[](DWORD at,BYTE*,BYTE*,BalanceProbeEvidence* evidence) {
        if (at==31 && ++attempts[at]>1 && evidence) evidence->mediumChanged=true;
        return false;
    };
    // All earlier data retries must finish first. The last read signals unit attention.
    check(!run() && attempts[31]==2 && !disc.mediaIdentity && state.ReadSector(31,payload,saved) &&
        saved.status==CheckpointSectorStatus::Baseline,
        "the final data retry cannot commit a sector after a medium change");

    setup(L"recover-q-change");
    disc.includeSubchannel=true;
    scripted=[](DWORD at,unsigned) {
        auto q=Position(at);
        if (at==10) q[11]^=1;
        return q;
    };
    ready=run() && state.ReadSector(10,payload,saved);
    const auto beforeQ=payload;
    scripted=[](DWORD at,unsigned) {
        surfaceMedia=MediaIdentity{1,8};
        return Position(at);
    };
    bool qOk=false;
    CopyQRecovery::Report q;
    {
        RecoverySource source(drive.GetDriveRef(),disc);
        Capture([&]{qOk=CopyQRecovery::Run(drive.GetDriveRef(),disc,q,4,&state,
            [&]{return !source.Current();});});
    }
    check(ready && !qOk && !disc.mediaIdentity && q.reads==1 && state.ReadSector(10,payload,saved) &&
        payload==beforeQ && saved.qVotes.empty() && saved.qRepair==CheckpointQRepair::None,
        "a swapped disc during a Q reread supplies neither votes nor a saved repair");

    setup(L"recover-probes");
    recoveryWindow=[&](DWORD first,DWORD count,BYTE* bytes) {
        if (misses(first,count,31)) return false;
        std::memset(bytes,0,count*A);
        return true;
    };
    ready=run() && result.verifiedAudio==64;
    recoveryWindow={};
    check(ready && run() && result.resumedSectors==64 && !state.PreservedInvalidFiles(),
        "alternate stable probe positions remain reusable when the midpoint is readable again");
    recoveryWindow=[](DWORD,DWORD,BYTE*){return false;};
    check(!run() && !state.IsOpen() && std::filesystem::exists(path+L".recovery.state"),
        "no stable content sample means no automatic reuse or checkpoint removal");

    setup(L"recover-small");
    disc.tracks[0].endLBA=4;
    disc.leadOutLBA=5;
    recoveryWindow=[&](DWORD first,DWORD count,BYTE* bytes) {
        if (misses(first,count,2)) return false;
        std::memset(bytes,0,count*A);
        return true;
    };
    check(run() && state.IsOpen(),"a bad neighbour does not prevent a stable probe on a short track");

    for (int offset : {-1,1}) {
        setup(offset>0 ? L"recover-right" : L"recover-left");
        verifyRead=[](DWORD at,BYTE* bytes){std::memset(bytes,0,A);return at!=10;};
        recoveryWindow=[&](DWORD first,DWORD count,BYTE* dest) {
            if (misses(first,count,10)) return false;
            fill(first,count,dest);return true;
        };
        ready=run() && result.unrecovered==1;
        disc.driveOffset=offset;
        recoveryWindow=[&](DWORD first,DWORD count,BYTE* dest) {
            if (misses(first,count,offset>0 ? 9 : 11)) return false;
            fill(first,count,dest,-4*offset);return true;
        };
        check(ready && run() && result.resumedSectors==64 && result.recovered==1 && matches(10) &&
            !result.unrecovered && !disc.driveOffset,
            "cross-drive window shrink retains translated samples despite a bad opposite neighbour");
    }

    auto data=[](DWORD at,BYTE* bytes,BYTE* pw,BalanceProbeEvidence*) {
        auto sector=RecoveryMode1Sector(at);
        std::copy(sector.begin(),sector.end(),bytes);
        if (pw) std::memset(pw,42,SUBCHANNEL_SIZE);
        return true;
    };
    setup(L"recover-corrupt",true);
    recoveryDataRead=[&](DWORD at,BYTE* bytes,BYTE* pw,BalanceProbeEvidence* evidence) {
        data(at,bytes,pw,evidence);
        if (at==10) bytes[130]^=1;
        return true;
    };
    DataValidationSummary validation;
    ready=run() && ValidateDataTracks(disc,validation);
    check(ready && validation.invalidEdc==1 && result.partial==1 && result.cleanFirstPass==31 &&
        !RecoveryComplete(result,validation,false) && !RecoveryComplete({},validation,false),
        "an invalid Mode 1 sector prevents success and checkpoint cleanup even if transport succeeds");
    ready=state.ReadSector(10,payload,saved) && saved.status==CheckpointSectorStatus::Partial;
    saved.status=CheckpointSectorStatus::Clean;
    ready=ready && state.WriteSector(10,payload,saved) && state.Flush();
    recoveryDataRead=data;
    check(ready && run() && result.recovered==1 && !result.partial &&
        ValidateDataTracks(disc,validation) && validation.AllValid() && RecoveryComplete(result,validation,false),
        "legacy clean data is revalidated and a later valid sector can complete the rip");

    setup(L"recover-valid",true);
    recoveryDataRead=[&](DWORD at,BYTE* bytes,BYTE* pw,BalanceProbeEvidence* evidence) {
        if (at==10 && !attempts[at]++) return false;
        return data(at,bytes,pw,evidence);
    };
    ready=run() && !result.partial && result.recovered==1 && attempts[10]==2;
    check(ready && run() && result.recovered==1 && !result.partial && attempts[10]==2 &&
        state.ReadSector(10,payload,saved) && saved.status==CheckpointSectorStatus::Recovered,
        "validated data after a transient error remains recovered on resume");

    setup(L"recover-data-sub",true);
    disc.includeSubchannel=true;
    recoveryDataRead=[&](DWORD at,BYTE* bytes,BYTE* pw,BalanceProbeEvidence* evidence) {
        return !(pw && at==10) && data(at,bytes,pw,evidence);
    };
    scripted=[](DWORD at,unsigned){return Position(at);};
    check(run() && result.partial==1 && !result.unrecovered && result.subchannelFailures==1 &&
        disc.missingSubchannelSectors==1 && ValidateRawDataSector(disc.rawSectors[10].data(),10).valid &&
        state.ReadSector(10,payload,saved) && !saved.subchannelValid,
        "missing data P-W is reported while a successful main-channel read is preserved");
    recoveryDataRead=data;
    check(run() && !result.partial && !result.subchannelFailures && !disc.missingSubchannelSectors &&
        state.ReadSector(10,payload,saved) && saved.subchannelValid && payload[A]==42,
        "a later P-W read completes the independently validated data sector");

    setup(L"",true);
    disc.includeSubchannel=true;
    scripted=[](DWORD at,unsigned){return Position(at);};
    recoveryDataRead=[&](DWORD at,BYTE* bytes,BYTE* pw,BalanceProbeEvidence* evidence) {
        return at!=10 && data(at,bytes,pw,evidence);
    };
    check(run() && result.unrecovered==1 && result.subchannelFailures==1 && disc.missingSubchannelSectors==1,
        "a completely unreadable data sector reports both missing channels");

    setup(L"",true);
    recoveryDataRead=data;
    verifyRead=[](DWORD,BYTE*){return false;};
    recoveryWindow=[](DWORD,DWORD,BYTE*){return false;};
    check(run() && result.unrecovered==32 && result.cleanFirstPass==32 && result.confidence==0,
        "data cannot inflate audio confidence when all audio is unreadable");
    setup(L"",true);
    recoveryDataRead=[](DWORD,BYTE*,BYTE*,BalanceProbeEvidence*){return false;};
    check(run() && result.unrecovered==32 && result.verifiedAudio==32 && result.confidence==100,
        "missing data cannot lower independently confirmed audio confidence");
    constexpr uint64_t sectors=360000;
    const auto main=RecoverySpaceRequired(DWORD(sectors),false);
    const auto sub=RecoverySpaceRequired(DWORD(sectors),true);
    check(main>sectors*(A+RAW_SECTOR_SIZE+36) && sub>=main+sectors*SUBCHANNEL_SIZE &&
        RecoverySpaceRequired(1000000,true)>MAXDWORD,
        "free-space estimate includes raw checkpoints, staged BIN/SUB and metadata using 64-bit sizes");
    Reset(Mode::Good);
    return failures;
}

int RunC2ValidationChecks(OpticalDrive& drive, const std::filesystem::path& folder) {
    using Status=OpticalDrive::C2Validation::Status;
    int failures=0;
    auto check=[&](bool ok,const char* label) {
        std::cout<<(ok ? "[PASS] " : "[FAIL] ")<<"22: "<<label<<"\n";
        if (!ok) ++failures;
    };
    auto& device=drive.GetDriveRef();
    DiscInfo disc;
    auto add=[&](DWORD first,DWORD last,int session=1) -> TrackInfo& {
        TrackInfo t;
        t.trackNumber=static_cast<int>(disc.tracks.size()+1);
        t.startLBA=t.pregapLBA=t.index01LBA=first;
        t.endLBA=last;
        t.isAudio=true;
        t.session=session;
        disc.tracks.push_back(t);
        disc.leadOutLBA=last+1;
        return disc.tracks.back();
    };
    auto setup=[&] {
        Reset(Mode::Good);
        disc={};
        disc.enableC2Detection=true;
        disc.includeSubchannel=false;
        disc.mediaIdentity=surfaceMedia;
        add(0,11999);
        device.SetSpeed(12);
        seekFixture.speed=[]() -> WORD {
            return WORD((seekFixture.requested ? seekFixture.requested : 24)*CD_SPEED_1X);
        };
    };
    OpticalDrive::C2Validation result;
    std::string text;
    auto run=[&] {text=Capture([&]{result=drive.ValidateC2Accuracy(disc);});};
    auto has=[&](const char* phrase){return text.find(phrase)!=std::string::npos;};
    setup();
    std::set<DWORD> away;
    onAudioBlock=[&](DWORD first,DWORD count,BYTE*,C2ReadTrace&) {
        for (DWORD i=0;i<count;++i) away.insert(first+i);
        return true;
    };
    run();
    check(result.status==Status::Consistent && !result.advisory && has("unverified") &&
        leadProbes.size()==1 && leadReads.size()==15 &&
        std::set<int>(leadReads.begin(),leadReads.end())==std::set<int>{2000,6000,10000},
        "fresh support probe and three regions on one track, clean readings give no error-detection trust");
    check(away.size()*AUDIO_SECTOR_SIZE>2048*1024 && !away.count(2000) &&
        speedRequests==std::vector<int>{8,4,8,16,0} && has("24.0x reported") &&
        device.GetCurrentSpeed()==12*CD_SPEED_1X && lockCalls==1 && !trayDepth,
        "checked independent sweeps expose reported rates and restore the drive");
    setup();
    disc.tracks.clear();
    add(0,999).isAudio=false;
    for (int i=0;i<4;++i) add(1000+1000*i,1999+1000*i);
    add(5000,19999,2).index01LBA=8000;
    disc.sessionCount=2;
    disc.selectedSession=2;
    bool outside=false;
    onAudioBlock=[&](DWORD at,DWORD count,BYTE*,C2ReadTrace&){
        outside|=at<8000 || at+count>20000;
        return true;
    };
    run();
    check(result.Completed() && !outside && leadProbe==10000 &&
        std::set<int>(leadReads.begin(),leadReads.end())==std::set<int>{10000,14000,18000},
        "selected session and INDEX 01 bound probes, samples and eviction reads");
    setup();
    disc.leadOutLBA=11999;
    run();
    check(!result.Completed() && leadProbes.empty(),"invalid lead-out stops before drive I/O");
    setup();
    surfaceC2=false;
    run();
    check(result.status==Status::Unavailable && leadReads.empty() && !has("unreliable"),
        "unsupported C2 is separate from a reliability fault");
    setup();
    onLeadProbe=[](auto& e){e.Failure(BalanceProbeEvidence::Phase::C2,2000,3,0x11,0);};
    surfaceC2=false;
    run();
    check(result.status==Status::Incomplete && leadProbes.size()==3,"probe errors retry bounded audio locations");
    setup();
    disc.tracks[0].endLBA=998;
    disc.leadOutLBA=999;
    run();
    check(result.status==Status::Incomplete && !audioBlocks && leadReads.empty(),"short disc cannot authorize out-of-range cache reads");
    setup();
    comparisonBufferKB=0;
    run();
    check(result.status==Status::Incomplete && !audioBlocks && has("buffer size"),"unknown cache size prevents independence claims");
    setup();
    onAudioBlock=[](DWORD,DWORD,BYTE*,C2ReadTrace&){return false;};
    run();
    check(result.status==Status::Incomplete && audioBlocks==1 && leadReads.empty(),"failed eviction invalidates the comparison");
    setup();
    onAudioBlock=[](DWORD,DWORD,BYTE*,C2ReadTrace& trace) {
        trace.Record({0xf8,true,0,0,0});
        trace.Record({0x10,false,3,0x11,0});
        return true;
    };
    run();
    check(result.status==Status::Incomplete && leadReads.empty(),"a failed silence check invalidates cache preparation");
    setup();
    seekFixture.acceptSpeed=false;
    run();
    check(result.status==Status::Incomplete && has("rejected") && leadReads.empty(),"rejected speed cannot count as measured");
    setup();
    seekFixture.speed=[](){return WORD(8*CD_SPEED_1X);};
    run();
    check(result.status==Status::Incomplete && has("distinct"),"fixed speed cannot pass a multiple-speed comparison");
    setup();
    seekFixture.speed=[](){return WORD(CD_SPEED_MAX);};
    run();
    check(result.status==Status::Incomplete && leadReads.empty(),"unverified speed cannot count as measured");
    setup();
    validationRead=[](DWORD,BYTE* audio,BYTE*,auto&){if (seekFixture.requested==4) audio[10]=9;};
    run();
    check(result.status==Status::Mismatch && !result.advisory && has("without matching"),"unflagged PCM change is reported");
    setup();
    validationRead=[](DWORD lba,BYTE*,BYTE* raw,auto& cmd){
        if (lba==2000 && leadReads.size()==1) {raw[0]=0x80;cmd.pointers=1;}
    };
    run();
    check(result.status==Status::Activity && !result.advisory && has("real read errors") &&
        std::count(leadReads.begin(),leadReads.end(),3000)==5,"flagged baseline triggers a reserve site without blaming the drive");
    setup();
    onLeadRead=[](int,auto&,auto& trace){trace.Record({0xfc,false,3,0x11,0});};
    run();
    check(result.status==Status::Incomplete && leadReads.size()==1,"a fallback cannot conceal a failed primary");
    setup();
    onLeadRead=[](int,auto&,auto& trace){trace.Record({0xfc,false,5,0x24,0});};
    run();
    check(result.status==Status::Consistent,"unsupported field negotiation is allowed");
    setup();
    onLeadRead=[](int,auto& cmd,auto&){cmd.blocks=1;};
    run();
    check(result.status==Status::Incomplete && !result.advisory,"conflicting block and pointer counts are inconclusive");
    setup();
    onLeadRead=[](int,auto&,auto&){surfaceMedia=MediaIdentity{1,8};};
    run();
    check(result.status==Status::Aborted && !disc.mediaIdentity && leadReads.size()==1 &&
        !trayDepth && !has("CONSISTENT"),"disc swap discards observations");
    setup();
    surfaceMedia=MediaIdentity{1,9};
    run();
    check(result.status==Status::Aborted && !disc.mediaIdentity && leadProbes.empty() && !trayDepth,
        "a stale TOC identity stops before probing");
    setup();
    signalChange=true;
    run();
    check(result.status==Status::Aborted && !disc.mediaIdentity && !has("CONSISTENT"),
        "unit attention during read preparation prevents a verdict");
    setup();
    seekFixture.changeOnUnlock=true;
    run();
    check(result.status==Status::Aborted && !disc.mediaIdentity && !has("CONSISTENT"),"unlock-time media changes invalidate the report");
    setup();
    onLeadRead=[](int,auto&,auto&){if(leadReads.size()==15)g_interrupt.SetInterrupted(true);};
    run();
    check(result.status==Status::Aborted && !trayDepth && !has("CONSISTENT") &&
        device.GetCurrentSpeed()==12*CD_SPEED_1X,"cancellation on the last read suppresses success and restores speed");
    setup();
    onAudioBlock=[](DWORD,DWORD,BYTE*,C2ReadTrace&){g_interrupt.SetInterrupted(true);return true;};
    run();
    check(result.status==Status::Aborted && audioBlocks==1 && leadReads.empty(),"cache preparation is interruptible");

    // Run the production Recovery engine, including its durable checkpoint.
    RecoveryRipConfig cfg;
    RecoveryRipResult rip;
    bool ok=false;
    auto recover=[&](const std::wstring& path=L"",RecoveryCheckpoint* state=nullptr) {
        text=Capture([&]{ok=drive.ReadDiscRecovery(disc,cfg,rip,nullptr,path,state);});
    };
    setup();
    validationRead=[](DWORD lba,BYTE* audio,BYTE*,auto&){if (lba==7) audio[0]=0x22;};
    recover();
    check(audioBlocks<1500,"verification batches share cache preparation across long sequential runs");
    check(ok && !rip.c2TieBreakActive && !rip.cleanFirstPass && rip.verifiedAudio==11999 &&
        rip.recovered==1 && disc.rawSectors[7][0]==0,"zero-only pointers cannot certify one corrupted baseline byte");
    setup();
    onLeadRead=[](int,auto&,auto&){g_interrupt.SetInterrupted(true);};
    recover();
    check(!ok && leadReads.size()==1 && !trayDepth,"rip stops inside the validation pass before reading the image");
    setup();
    disc.tracks[0].endLBA=63;
    disc.leadOutLBA=64;
    cfg.cacheDefeat=false;
    cfg.useC2TieBreak=false;
    RecoveryCheckpoint checkpoint;
    const auto path=(folder/L"c2-legacy").wstring();
    recover(path,&checkpoint);
    std::vector<BYTE> sector;
    RecoveryCheckpointEntry entry;
    bool prepared=ok && checkpoint.ReadSector(7,sector,entry) && entry.passesUsed==3;
    if (prepared) {
        sector[0]=0x22;
        entry.passesUsed=entry.confirmedBytes=0;
        entry.status=CheckpointSectorStatus::Clean;
        prepared=checkpoint.WriteSector(7,sector,entry) && checkpoint.Flush();
    }
    checkpoint.Close();
    recover(path,&checkpoint);
    check(prepared && ok && rip.resumedSectors==64 && rip.verifiedAudio==63 && rip.recovered==1 &&
        disc.rawSectors[7][0]==0,"legacy single-read checkpoint is rechecked while verified sectors remain reusable");
    checkpoint.Close();
    recover(path,&checkpoint);
    check(ok && rip.resumedSectors==64 && rip.recovered==1 && !rip.partial &&
        disc.rawSectors[7][0]==0,"confirmed recovery survives a second resume");
    checkpoint.RemoveFiles();

    // A flagged changed byte at 4x supplies positive mapping evidence.
    // At LBA 7 two window reads tie. Only matching C2 payloads may vote.
    for (bool mismatch:{false,true}) {
        setup();
        cfg={};
        cfg.maxPasses=2;
        cfg.quorum=2;
        cfg.maxJitterSamples=0;
        int windows=0;
        recoveryWindow=[&](DWORD first,DWORD count,BYTE* out){
            std::memset(out,0,count*AUDIO_SECTOR_SIZE);
            if (first==5 && count==5) out[2*AUDIO_SECTOR_SIZE]=++windows==1 ? 0x11 : 0x22;
            return true;
        };
        validationRead=[&](DWORD lba,BYTE* audio,BYTE* raw,auto& cmd){
            if (raw && lba==2000 && seekFixture.requested==4) {
                audio[0]=1; raw[0]=0x80; cmd.pointers=1;
            }
            if (lba!=7) return;
            if (!raw) {cmd.pointers=1;return;}
            audio[0]=windows==1 ? 0x11 : 0x22;
            if (windows==1) {raw[0]=0x80;cmd.pointers=1;}
            if (mismatch) audio[10]=1;
        };
        recover();
        check(ok && rip.c2TieBreakActive && rip.partial==1 && windows==2 && rip.confidence<100.0 &&
            text.find("Audio byte confidence: 100.000%")==std::string::npos &&
            disc.rawSectors[7][0]==(mismatch ? 0x11 : 0x22),
            mismatch ? "a differing C2 payload has no vote" : "matching mapped pointers can break a tie without creating quorum");
    }
    setup();
    disc.tracks[0].endLBA=9;disc.leadOutLBA=10;
    SecureRipConfig secure;
    secure.maxPasses=secure.minPasses=secure.requiredMatches=2;
    SecureRipResult resultSecure;
    text=Capture([&]{ok=drive.ReadDiscSecure(disc,secure,resultSecure);});
    check(ok && resultSecure.singlePassSectors==0 && resultSecure.multiPassSectors==10 &&
        leadReads.size()==20,"Secure also requires repeated audio when C2 stays zero");
    Reset(Mode::Good);
    return failures;
}

int RunSpeedChecks(OpticalDrive& drive) {
    using Status=SpeedComparisonSummary::Status;
    int failures=0;
    auto check=[&](bool ok,const char* label) {
        std::cout<<(ok ? "[PASS] " : "[FAIL] ")<<"23: "<<label<<"\n";
        if (!ok) ++failures;
    };
    std::vector<SpeedComparisonResult> rows;
    SpeedComparisonSummary summary;
    auto& device=drive.GetDriveRef();
    DiscInfo disc;
    bool ok=false;
    std::string text;
    auto add=[&](DWORD lo,DWORD hi) -> TrackInfo& {
        TrackInfo track;
        track.trackNumber=static_cast<int>(disc.tracks.size()+1);
        track.pregapLBA=track.startLBA=lo;
        track.endLBA=hi;
        disc.tracks.push_back(track);
        disc.leadOutLBA=hi+1;
        return disc.tracks.back();
    };
    auto setup=[&] {
        Reset(Mode::Good);
        device.SetSpeed(8);
        disc={};
        disc.mediaIdentity=surfaceMedia;
        add(0,299999);
        rows={{2345,11,12,true}};
        summary.report="old";
        seekFixture.speed=[]()->WORD {return WORD((seekFixture.requested ? 4 : 16)*CD_SPEED_1X);};
    };
    auto run=[&] {text=Capture([&]{ok=drive.RunSpeedComparisonTest(disc,rows,&summary);});};
    auto contains=[&](const char* fragment){return text.find(fragment)!=std::string::npos;};
    auto discarded=[&] {
        return !ok && rows.empty() && summary.status==Status::Aborted && summary.report.empty() &&
            !contains("Assessment:") && !trayDepth && device.GetCurrentSpeed()==8*CD_SPEED_1X;
    };
    auto grade=[&] {
        ComprehensiveScanResult result;
        result.bler.hasC1Data=result.bler.c2PointerDataRecorded=true;
        result.bler.c1Samples={{0,75,1},{75,75,1},{150,75,1}};
        result.bler.c1=ScanQuality::SummarizeC1(result.bler.c1Samples,true);
        result.rot.rotRiskLevel="NONE";
        result.rot.totalRereadTests=1500;
        result.speedSummary=summary;
        result.speedComparison=rows;
        ComprehensiveQuality::Finalize(result);
        return result.overallRating;
    };

    setup();
    std::array<std::set<DWORD>,2> prep;
    onAudioBlock=[&](DWORD first,DWORD count,BYTE*,C2ReadTrace&) {
        for (DWORD i=0;i<count;++i) prep[seekFixture.requested ? 0 : 1].insert(first+i);
        return true;
    };
    run();
    check(ok && summary.Complete() && summary.paired==100 && rows.size()==100 && grade()=="A" &&
        contains("1x requested   Drive reported 4x") && contains("Maximum requested   Drive reported 16x") &&
        contains("No speed preference") && !contains("safe") && contains("View > Clear output"),
        "a clean comparison describes the actual two speeds and limits the conclusion to samples");
    check(speedRequests==std::vector<int>{1,0} && !seekCalls && leadReads.size()==200 &&
        std::equal(leadReads.begin(),leadReads.begin()+100,leadReads.begin()+100) &&
        std::is_sorted(leadReads.begin(),leadReads.begin()+100) &&
        std::set<int>(leadReads.begin(),leadReads.end()).size()==100 &&
        device.GetCurrentSpeed()==8*CD_SPEED_1X && !trayDepth && lockCalls==1 && unlockCalls==1,
        "two requests cover identical ordered sites, then release the tray and restore 8x");
    bool guarded=true;
    for (const auto& sectors:prep) {
        guarded &= sectors.size()*AUDIO_SECTOR_SIZE > static_cast<size_t>(comparisonBufferKB)*1024;
        for (auto at:sectors) for (auto& row:rows)
            guarded &= at+75<row.lba || at>row.lba+75;
    }
    check(guarded,"both passes read more than a buffer outside every sample and read-ahead guard");
    for (int dirty:{0,1,2}) {
        setup();
        onLeadRead=[&](int,C2ReadTrace::Command& cmd,C2ReadTrace&) {
            cmd.pointers=dirty==2 || seekFixture.requested==dirty ? 1 : 0;
        };
        run();
        check(ok && summary.warning && grade()!="A" && !contains("safe") &&
            contains(dirty==1 ? "Only the maximum request" : dirty==0 ? "Only the 1x request" :
                     "Both speeds showed C2 activity"),
            dirty==1 ? "low-only C2 activity favors the higher setting" : dirty==0 ?
            "high-only C2 activity favors the lower setting" : "equal errors never establish a safe speed");
    }
    for (int failed:{0,1,2}) {
        setup();
        onLeadRead=[&](int,C2ReadTrace::Command& cmd,C2ReadTrace&) {
            if (failed==2 || seekFixture.requested==failed) cmd={0x02,false,3,0x11,0};
        };
        run();
        check(!ok && !summary.paired && contains("Failed: 100") && contains("No speed recommendation") &&
            grade()=="INCOMPLETE" && !contains("Try that setting"),
            failed==2 ? "two failed passes cannot earn a clean composite grade" :
            failed==1 ? "a completely failed lower pass cannot be recommended" :
            "a completely failed upper pass has no valid pairs");
    }
    setup();
    onLeadRead=[](int,C2ReadTrace::Command& cmd,C2ReadTrace&) {
        if (leadReads.size()==1) cmd={0x02,false,3,0x11,0};
        if (leadReads.size()==101) cmd.pointers=9;
    };
    run();
    check(!ok && summary.paired==99 && contains("Higher speed: 0") &&
        !rows.front().paired && rows.front().highSpeedC2==9 && !rows.front().inconsistent,
        "an unmatched observation stays out of the speed totals and inconsistency rate");
    for (bool negotiation:{true,false}) {
        setup();
        onLeadRead=[&](int,C2ReadTrace::Command&,C2ReadTrace& trace) {
            if (seekFixture.requested==0) {
                if (negotiation) trace.Record({0xfc,false,5,0x24,0});
                else trace.Record({0xfc,false,3,0x11,0});
            }
        };
        run();
        check(ok && rows.front().highRecovered!=negotiation &&
            (negotiation ? !summary.warning && grade()=="A" :
                contains("Recovered: 100") && contains("No speed recommendation") && grade()=="B"),
            negotiation ? "unsupported fields alone do not count as read faults" :
            "a working fallback preserves every recovered error and withholds advice");
    }
    setup();
    onLeadRead=[](int,C2ReadTrace::Command& cmd,C2ReadTrace&){cmd.mmc.reported=1;};
    run();
    check(!ok && !summary.paired && contains("Unverified C2: 100"),
        "conflicting MMC summary and pointer data disqualify the comparison");
    setup();
    leadMode=C2Mode::PlextorD8;
    onLeadRead=[](int,C2ReadTrace::Command& cmd,C2ReadTrace&){cmd.blocks=1;};
    run();
    check(!ok && !summary.paired,"Plextor block-only evidence cannot masquerade as a clean C2 bitmap");
    setup();
    onLeadRead=[](int,C2ReadTrace::Command&,C2ReadTrace& trace) {
        C2ReadTrace::Command first{0xfa,true,0,0,0};
        first.pointers=2;
        trace.Record(first);
    };
    run();
    check(!ok && !summary.paired,"a replacement zero buffer cannot erase earlier C2 activity");

    for (int kind=0;kind<5;++kind) {
        setup();
        seekFixture.speed=[&]()->WORD {
            if (seekFixture.requested) return 4*CD_SPEED_1X;
            if (!kind) return CD_SPEED_MAX;
            if (kind==1) return 0;
            if (kind==2) return 4*CD_SPEED_1X;
            if (kind==3) return 2*CD_SPEED_1X;
            return 4*CD_SPEED_1X+10;
        };
        run();
        const char* label[]={"the maximum sentinel never becomes 372x","missing readback is incomplete",
            "identical speeds have no comparison or complete grade","reversed speeds are excluded",
            "small differences within the speed tolerance do not qualify"};
        check(!ok && !summary.paired && grade()=="INCOMPLETE" && !contains("372x") &&
            contains("No speed recommendation") && device.GetCurrentSpeed()==8*CD_SPEED_1X,label[kind]);
    }
    setup();
    seekFixture.speed=[]()->WORD {
        return WORD((seekFixture.requested || leadReads.size()>140 ? 4 : 16)*CD_SPEED_1X);
    };
    run();
    check(!ok && !summary.paired && contains("unverified speed"),
        "drift back to the lower speed invalidates an initially distinct pass");
    setup();
    rejectMax=true;
    run();
    check(!ok && rows.empty() && contains("rejected the maximum") && leadReads.size()==100 &&
        device.GetCurrentSpeed()==8*CD_SPEED_1X,"a rejected maximum request cannot inherit low-speed results");
    setup();
    seekFixture.acceptSpeed=false;
    run();
    check(!ok && rows.empty() && leadReads.empty() && contains("rejected the 1x"),
        "a rejected low-speed command stops before any target read");

    setup();
    comparisonBufferKB=0;
    run();
    check(!ok && rows.empty() && speedRequests.empty() && leadProbes.empty() &&
        contains("buffer size unavailable"),"an unknown buffer size cannot prove independent reads");
    setup();
    disc.tracks.front().endLBA=99;
    disc.leadOutLBA=100;
    run();
    check(!ok && !audioBlocks && contains("Too little unrelated audio"),
        "insufficient eviction space is disclosed before requesting a speed");
    setup();
    onAudioBlock=[](DWORD,DWORD,BYTE*,C2ReadTrace&){return seekFixture.requested!=0;};
    run();
    check(!ok && leadReads.size()==100 && rows.empty() && contains("Cache preparation failed"),
        "failed eviction between passes withholds the comparison");
    setup();
    surfaceC2=false;
    run();
    check(!ok && summary.status==Status::Unsupported && rows.empty() && grade()=="INCOMPLETE" &&
        contains("UNAVAILABLE") && !contains("old"),"unsupported C2 clears stale results and limits the grade");
    setup();
    disc.tracks.front().endLBA=999;
    disc.tracks.front().isAudio=false;
    add(1000,199999);
    auto& shortTrack=add(200000,201199);
    shortTrack.startLBA=200150;
    shortTrack.qIndexes=QTrackIndexes{200151,200153};
    add(201200,299999).session=2;
    disc.sessionCount=2;
    disc.selectedSession=1;
    disc.audioLeadOutLBA=201200;
    bool inside=true;
    auto program=[](DWORD at){return (at>=1000 && at<=199999) || (at>=200153 && at<=201199);};
    onAudioBlock=[&](DWORD first,DWORD count,BYTE*,C2ReadTrace&){
        for (DWORD i=0;i<count;++i) inside &= program(first+i);
        return true;
    };
    run();
    check(ok && inside && program(leadProbe) &&
        std::all_of(rows.begin(),rows.end(),[&](const auto& r){return program(r.lba);}) &&
        rows.back().lba>=200153,"probe, cache and both passes skip data, confirmed pregaps and unselected audio");
    setup();
    disc.audioLeadOutLBA=300000;
    add(300000,301000).isAudio=false;
    run();
    check(ok && rows.back().lba<300000,"a trailing data track is outside the audio-specific boundary");
    setup();
    onLeadProbe=[](BalanceProbeEvidence& e) {
        surfaceC2=leadProbes.size()>1;
        if (!surfaceC2) e.Failure(BalanceProbeEvidence::Phase::C2,leadProbe,3,0x11,0);
    };
    run();
    check(ok && leadProbes.size()==2 && leadProbes.front()!=leadProbes.back() &&
        summary.warning && contains("No speed recommendation"),
        "an unreadable probe retries another program address and keeps the warning");
    for (int kind=0;kind<5;++kind) {
        setup();
        if (kind==0) disc.tracks.front().endLBA=MAXDWORD;
        if (kind==1) disc.leadOutLBA=200000;
        if (kind==2) add(290000,310000).startLBA=300000;
        if (kind==3) disc.tracks.front().isAudio=false;
        if (kind==4) disc.tracks.front().qIndexes=QTrackIndexes{200,100};
        run();
        const char* label[]={"overflowing range","track past the lead-out","overlapping pregap",
            "no audio tracks","inverted confirmed indexes"};
        check(discarded() && !lockCalls && leadProbes.empty() && speedRequests.empty(),label[kind]);
    }
    setup();
    onLeadRead=[](int,C2ReadTrace::Command&,C2ReadTrace&){if(leadReads.size()==100)++surfaceMedia->changeCount;};
    run();
    check(discarded() && leadReads.size()==100 && !disc.mediaIdentity,
        "a change between passes invalidates the TOC and all samples");
    setup();
    signalChange=true;
    run();
    check(discarded() && !disc.mediaIdentity && leadReads.empty(),
        "a medium-change signal during preparation cancels the comparison");
    setup();
    seekFixture.changeOnUnlock=true;
    run();
    check(discarded() && leadReads.size()==200 && !disc.mediaIdentity,
        "a media change during tray release discards both passes");
    setup();
    disc.mediaIdentity.reset();
    surfaceMedia.reset();
    onLeadRead=[](int,C2ReadTrace::Command&,C2ReadTrace&){trayReady=false;};
    run();
    check(discarded() && leadReads.size()==1,"loss of readiness stops a drive without a media counter");
    for (size_t when:{0u,25u,200u}) {
        setup();
        if (!when) g_interrupt.SetInterrupted(true);
        else onLeadRead=[=](int,C2ReadTrace::Command&,C2ReadTrace&){
            if (leadReads.size()==when) g_interrupt.SetInterrupted(true);
        };
        run();
        check(discarded() && leadReads.size()==when && (when || !lockCalls),
            !when ? "pending cancellation performs no drive work" :
            when==25 ? "mid-pass cancellation neither publishes rows nor reads ahead" :
            "cancelling during the final read suppresses the report");
    }
    Reset(Mode::Good);
    return failures;
}

int RunAudioChecks(OpticalDrive& drive,const DiscInfo& original) {
    int failures=0;
    auto check=[&](bool ok,const char* label) {
        std::cout<<(ok ? "[PASS] " : "[FAIL] ")<<"14: "<<label<<"\n";
        if (!ok) ++failures;
    };
    auto disc=original;
    auto& device=drive.GetDriveRef();
    AudioAnalysisResult result;
    bool ok=false;
    std::string text;
    auto run=[&] {text=Capture([&]{ok=drive.AnalyzeAudioContent(disc,result);});};
    auto discarded=[&] {return !ok && !result.complete && !result.sampledSectors &&
        result.suspiciousLBAs.empty() && !trayDepth && text.find("AUDIO CONTENT ANALYSIS")==std::string::npos;};
    auto waveform=[&](auto sample) {
        Reset(Mode::Good);
        onAudioBlock=[sample](DWORD first,DWORD count,BYTE* bytes,C2ReadTrace&) {
            for (DWORD i=0;i<count*588;++i) {
                for (int ch=0;ch<2;++ch) {
                    const int16_t value=static_cast<int16_t>(sample(first*588+i,ch));
                    std::memcpy(bytes+i*4+ch*2,&value,2);
                }
            }
            return true;
        };
        run();
    };
    waveform([](DWORD f,int){return std::lround(12000*std::sin(6.283185307179586*(f%882)/882.0));});
    check(ok && result.dcAnalyzedSectors==100 && !result.dcOffsetSectors && result.suspiciousLBAs.empty(),
        "a balanced 50 Hz tone does not trigger single-sector DC false positives");
    waveform([](DWORD f,int ch){return (f%2 ? 5000 : -5000)+(ch ? -1400 : 0);});
    check(ok && result.dcOffsetSectors==100 && result.suspiciousLBAs.size()==100,
        "persistent negative bias on the right channel survives a balanced left channel");
    check(text.find("Overall assessment: REVIEW")!=std::string::npos &&
        text.find("Abnormal DC offset        DETECTED")!=std::string::npos &&
        text.find("No concerning audio")==std::string::npos,
        "persistent bias calls for review without a clean verdict");
    waveform([](DWORD f,int){return std::lround(56*std::sin(6.283185307179586*20*(f%588)/588.0));});
    check(ok && result.lowLevelSectors==100 && !result.silentSectors,
        "a 1500 Hz tone at RMS 39.6 is quiet rather than missed");
    waveform([](DWORD f,int){return f%2 ? 10 : -10;});
    check(ok && result.silentSectors==100 && !result.lowLevelSectors,
        "a peak of ten is silent and never double counted as quiet");
    check(text.find("Overall assessment: REVIEW")!=std::string::npos &&
        text.find("All readable samples were silent")!=std::string::npos,
        "an entirely silent recording is distinguished from ordinary gaps");
    waveform([](DWORD f,int ch){return !ch && f%588>=100 && f%588<110 ? 32767 : (f%2 ? 4000 : -4000);});
    check(ok && result.clippedSectors==100 && !result.dcOffsetSectors,
        "ten consecutive positive full-scale frames on one channel trigger clipping");
    check(text.find("Overall assessment: REVIEW")!=std::string::npos &&
        text.find("Digital clipping          DETECTED")!=std::string::npos &&
        text.find("Clipped sectors 100 (100.0%)")!=std::string::npos &&
        text.find("No concerning audio")==std::string::npos,
        "the clipping summary identifies the finding and its extent");
    waveform([](DWORD f,int){return f%98==0 ? 32767 : (f%2 ? 4000 : -4000);});
    check(ok && !result.clippedSectors,"twelve isolated full-scale peaks per sector are not a flat top");
    waveform([](DWORD f,int ch){return (f%588<20 && !ch) ? (f%2 ? 32767 : -32768) : 2000;});
    check(ok && !result.clippedSectors,"opposite full-scale signs do not form a continuous clipped peak");
    waveform([](DWORD f,int ch){return ch && (f%588==587 || f%588<2) ? -32768 : (f%2 ? 4000 : -4000);});
    check(ok && result.clippedSectors==100,"a negative clipped peak spanning a sector boundary flags both sectors");

    Reset(Mode::Good);
    onAudioBlock=[](DWORD,DWORD,BYTE*,C2ReadTrace& trace) {
        trace.Record({0xf8,true,0,0,0});
        trace.Record({0x10,false,3,0x11,0});
        return true;
    };
    run();
    check(!ok && result.readFailures==100 && result.unverifiedSectors==100 && !result.analyzedSectors &&
        !result.silentSectors && text.find("NOT MEASURED")!=std::string::npos,
        "a failed alternate verification of zeros cannot supply silence");
    check(text.find("Overall assessment: INCOMPLETE")!=std::string::npos &&
        text.find("Silent passages           NOT MEASURED")!=std::string::npos &&
        text.find("No audio could be verified")!=std::string::npos &&
        text.find("EXCELLENT")==std::string::npos,
        "unverified silence cannot produce a reassuring summary");
    Reset(Mode::Good);
    onAudioBlock=[](DWORD,DWORD,BYTE*,C2ReadTrace& trace) {
        trace.Record({0xf8,false,5,0x24,0});
        trace.Record({0x10,true,0,0,0});
        return true;
    };
    run();
    check(ok && result.silentSectors==100,"a working alternate after a rejected format supplies valid audio");
    Reset(Mode::Good);
    onAudioBlock=[](DWORD,DWORD,BYTE*,C2ReadTrace&){return audioBlocks!=1;};
    verifyRead=[](DWORD,BYTE* bytes){std::memset(bytes,0,AUDIO_SECTOR_SIZE);return audioReads!=4;};
    run();
    verifyRead={};
    check(!ok && result.sampledSectors==100 && result.retriedWindows==1 && result.analyzedSectors==99 &&
        result.readFailures==1 && result.silentSectors==99 && result.dcAnalyzedSectors==80,
        "one failed sector excludes only itself from level tests and its entire window from DC analysis");
    check(text.find("Overall assessment: INCOMPLETE")!=std::string::npos &&
        text.find("Audio readability         PARTIAL")!=std::string::npos &&
        text.find("Readable sectors: 99 of 100")!=std::string::npos &&
        text.find("80 of 99 readable sectors")!=std::string::npos &&
        text.find("No concerning audio")==std::string::npos,
        "partial audio and DC coverage remain explicit in the summary");
    Reset(Mode::Good);
    disc.tracks[0].endLBA=6;
    disc.leadOutLBA=7;
    run();
    check(ok && result.silentSectors==7 && !result.dcAnalyzedSectors && text.find("NOT MEASURED")!=std::string::npos,
        "a short audio fragment supplies no unsupported DC verdict");
    waveform([](DWORD f,int){return f%2 ? 4000 : -4000;});
    check(ok && text.find("Overall assessment: LIMITED")!=std::string::npos &&
        text.find("Abnormal DC offset        NOT MEASURED")!=std::string::npos &&
        text.find("No concerning audio")==std::string::npos,
        "a short fragment without DC coverage cannot receive a normal assessment");

    Reset(Mode::Good);
    disc=original;
    disc.tracks.clear();
    for (DWORD i=0;i<20;++i) {
        TrackInfo t;
        t.trackNumber=static_cast<int>(i+1);
        t.pregapLBA=i*15000;
        t.startLBA=t.pregapLBA+150;
        t.endLBA=t.pregapLBA+14999;
        disc.tracks.push_back(t);
    }
    disc.leadOutLBA=300000;
    std::set<DWORD> seen;
    bool unique=true;
    int programSamples=0;
    seekFixture.speed=[]()->WORD{return 10*CD_SPEED_1X;};
    onAudioBlock=[&](DWORD at,DWORD count,BYTE* bytes,C2ReadTrace&) {
        for (DWORD i=0;i<count;++i) {
            unique &= seen.insert(at+i).second;
            if ((at+i)%15000<150) continue;
            const int level=programSamples++<96 ? 400 : 4000;
            for (int frame=0;frame<588;++frame) {
                const int16_t value=static_cast<int16_t>(frame%2 ? level : -level);
                auto* p=bytes+i*AUDIO_SECTOR_SIZE+frame*4;
                std::memcpy(p,&value,2);
                std::memcpy(p+2,&value,2);
            }
        }
        return true;
    };
    run();
    check(ok && unique && audioBlocks==100 && seen.size()==2000 && result.silentSectors==20,
        "1 percent silent pregaps occupy 1 percent of 2000 distinct samples in 100 transfers");
    check(result.lowLevelSectors==96 && result.suspiciousLBAs.size()==96 &&
        text.find("Overall assessment: NORMAL\n\n"
                  "  Audio readability         EXCELLENT\n"
                  "  Digital clipping          NONE DETECTED\n"
                  "  Abnormal DC offset        NONE DETECTED\n"
                  "  Quiet passages            NORMAL\n"
                  "  Silent passages           NORMAL\n\n"
                  "  All 2,000 sampled sectors were readable.\n"
                  "  No concerning audio characteristics detected.")!=std::string::npos &&
        text.find("1x requested, 10x at start and end")!=std::string::npos &&
        text.find("LBA")==std::string::npos && text.find("RMS")==std::string::npos &&
        text.find("Flagged sectors")==std::string::npos,
        "ordinary quiet and silent passages get the concise normal report without a sector list");

    disc=original;
    disc.tracks[0].endLBA=299999;
    disc.leadOutLBA=300000;
    waveform([](DWORD f,int){return std::lround(24000*std::sin(6.283185307179586*((f*16ULL)%44100)/44100.0));});
    check(ok && result.dcAnalyzedSectors==2000 && !result.dcOffsetSectors,
        "a balanced 16 Hz sine cannot alias into persistent DC offset");
    waveform([](DWORD f,int){return (f*57ULL)%88200<44100 ? 24000 : -24000;});
    check(ok && result.dcAnalyzedSectors==2000 && !result.dcOffsetSectors,
        "a 28.5 Hz square wave passes the shifted DC checks");
    waveform([](DWORD f,int){return (f%2 ? 5000 : -5000)+1400;});
    check(ok && result.dcOffsetSectors==2000,"a persistent positive offset survives shifted DC checks");

    auto tone=[](BYTE* bytes,DWORD sectors) {
        for (DWORD i=0;i<sectors*588;++i) {
            const int16_t v=i%2 ? 4000 : -4000;
            std::memcpy(bytes+i*4,&v,2);
        }
    };
    Reset(Mode::Good);
    onAudioBlock=[&](DWORD,DWORD,BYTE* bytes,C2ReadTrace&) {
        if (audioBlocks==1) tone(bytes,1);
        return true;
    };
    run();
    check(ok && result.silentSectors==1999 && text.find("Overall assessment: REVIEW")!=std::string::npos &&
        text.find("Silent sectors 1,999 (>99.9%)")!=std::string::npos &&
        text.find("No concerning audio")==std::string::npos,
        "one ordinary sector cannot hide 1999 silent sectors or round them up to 100 percent");
    disc.tracks[0].endLBA=299;
    TrackInfo second;
    second.trackNumber=2;
    second.startLBA=second.pregapLBA=300;
    second.endLBA=299999;
    disc.tracks.push_back(second);
    Reset(Mode::Good);
    onAudioBlock=[&](DWORD,DWORD count,BYTE* bytes,C2ReadTrace&) {
        tone(bytes,count);
        const int16_t rail=32767;
        if (audioBlocks==1) for (int i=0;i<3;++i) std::memcpy(bytes+i*4,&rail,2);
        return true;
    };
    run();
    check(ok && result.analyzedSectors==2020 && result.clippedSectors==1 &&
        text.find("Clipped sectors 1 (<0.1%)")!=std::string::npos,
        "one clipped sector among 2020 reads is never shown as zero percent");

    disc=original;
    disc.tracks[0].endLBA=99;
    disc.leadOutLBA=100;
    for (DWORD quiet:{89u,90u}) {
        waveform([=](DWORD f,int){return f/588<50 ? 0 : f/588<quiet ? 100 : (f%2 ? 4000 : -4000);});
        check(ok && result.silentSectors==50 && result.lowLevelSectors==static_cast<int>(quiet)-50 &&
            text.find(quiet==90 ? "Overall assessment: REVIEW" : "Overall assessment: NORMAL")!=std::string::npos,
            quiet==90 ? "combined quiet and silent audio at 90 percent warrants review" :
            "combined quiet and silent audio below 90 percent stays below the review threshold");
    }
    auto splitPeak=[](DWORD f,int ch) {
        return !ch && f>=20*588-1 && f<20*588+2 ? 32767 : (f%2 ? 4000 : -4000);
    };
    waveform(splitPeak);
    check(ok && result.clippedSectors==2 && result.suspiciousLBAs==std::vector<DWORD>{19,20},
        "a three-frame peak at a transfer boundary flags both consecutive sectors");
    waveform([](DWORD f,int ch) {
        return ch && f>=20*588-4 && f<20*588+2 ? -32768 : (f%2 ? 4000 : -4000);
    });
    check(ok && result.clippedSectors==2 && result.suspiciousLBAs==std::vector<DWORD>{19,20},
        "a peak already counted in the prior transfer adds no duplicate count or address");
    disc.tracks[0].endLBA=19;
    second.startLBA=second.pregapLBA=20;
    second.endLBA=39;
    disc.tracks.push_back(second);
    disc.leadOutLBA=40;
    waveform(splitPeak);
    check(ok && !result.clippedSectors,"clipping history resets at track boundaries");

    disc=original;
    Reset(Mode::Good);
    onAudioBlock=[](DWORD,DWORD,BYTE*,C2ReadTrace& trace) {
        trace.Record({0xf8,false,3,0x11,0});
        return false;
    };
    verifyRead=[&](DWORD,BYTE* bytes){tone(bytes,1);return true;};
    run();
    verifyRead={};
    check(ok && result.retriedWindows==5 && result.recoveredWindows==5 && result.analyzedSectors==100 &&
        !result.readFailures && text.find("Overall assessment: REVIEW")!=std::string::npos &&
        text.find("Audio readability         RECOVERED")!=std::string::npos &&
        text.find("Windows recovered after read errors: 5")!=std::string::npos &&
        text.find("EXCELLENT")==std::string::npos && text.find("No concerning audio")==std::string::npos,
        "full sector-by-sector recovery keeps the audio and reports the original read faults");
    for (bool unsupported:{false,true}) {
        Reset(Mode::Good);
        onAudioBlock=[&](DWORD,DWORD count,BYTE* bytes,C2ReadTrace& trace) {
            if (unsupported) trace.Record({0xf8,false,5,0x24,0});
            else trace.Record({0xf8,false,3,0x11,0});
            trace.Record({0x10,true,0,0,0});
            tone(bytes,count);
            return true;
        };
        run();
        check(ok && !result.retriedWindows && result.recoveredWindows==(unsupported ? 0 : 5) &&
            text.find(unsupported ? "Overall assessment: NORMAL" : "Overall assessment: REVIEW")!=std::string::npos,
            unsupported ? "negotiating a supported format does not signal a read fault" :
            "an alternate command recovering a medium error still reports the fault");
    }

    Reset(Mode::Good);
    bool dataRead=false;
    disc.audioLeadOutLBA=1000;
    second.startLBA=second.pregapLBA=1000;
    second.endLBA=1999;
    second.isAudio=false;
    disc.tracks.push_back(second);
    disc.leadOutLBA=2000;
    onAudioBlock=[&](DWORD at,DWORD count,BYTE*,C2ReadTrace&) {dataRead |= at+count>1000;return true;};
    run();
    check(ok && result.sampledSectors==100 && !dataRead,
        "trailing session-one data beyond the audio lead-out is valid and never sampled");
    disc.tracks[1].isAudio=true;
    Reset(Mode::Good);
    run();
    check(discarded() && !audioBlocks,"audio beyond the audio lead-out is still rejected");

    disc=original;
    disc.tracks[0].endLBA=2999;
    second.startLBA=second.pregapLBA=second.index01LBA=3000;
    second.endLBA=3367;
    second.isAudio=true;
    second.qIndexes=QTrackIndexes{3001,3003};
    disc.tracks.push_back(second);
    disc.leadOutLBA=3368;
    Reset(Mode::Good);
    bool crossedIndex=false, sampledProgram=false;
    onAudioBlock=[&](DWORD at,DWORD count,BYTE*,C2ReadTrace&) {
        crossedIndex |= (at<3001 && at+count>3001) || (at<3003 && at+count>3003);
        sampledProgram |= at>=3003 && at+count<=3368;
        return true;
    };
    run();
    check(ok && !crossedIndex && sampledProgram,"confirmed Q markers after the TOC split bound the sampled program");
    for (auto indices:{QTrackIndexes{3004,3003},QTrackIndexes{3001,3368}}) {
        disc.tracks[1].qIndexes=indices;
        Reset(Mode::Good);
        run();
        check(discarded() && !audioBlocks,indices.index01LBA==3368 ?
            "a confirmed program outside its track is rejected" : "inverted Q indexes are rejected");
    }

    Reset(Mode::Good);
    disc=original;
    disc.tracks[0].endLBA=298799;
    TrackInfo shortTrack;
    shortTrack.trackNumber=2;
    shortTrack.pregapLBA=298800;
    shortTrack.startLBA=298950;
    shortTrack.endLBA=299999;
    disc.tracks.push_back(shortTrack);
    disc.leadOutLBA=300000;
    bool program=false;
    onAudioBlock=[&](DWORD first,DWORD count,BYTE*,C2ReadTrace&) {
        if (first>=298950 && first+count<=300000) program=true;
        return true;
    };
    run();
    check(ok && program,"a short track receives a program sample even with a silent pregap");
    disc.tracks[0].isAudio=false;
    Reset(Mode::Good);
    onAudioBlock=[](DWORD first,DWORD,BYTE*,C2ReadTrace&){return first>=298800;};
    run();
    check(ok && !result.retriedWindows,"a leading data track never supplies audio");
    const char* invalidCases[]={
        "overlapping tracks are rejected before drive access",
        "a track extending past lead-out is rejected before drive access",
        "reversed track limits are rejected before drive access",
        "a wrapping sector range is rejected before drive access"
    };
    for (int invalid=0;invalid<4;++invalid) {
        Reset(Mode::Good);
        disc=original;
        if (invalid==0) {
            auto t=disc.tracks[0];
            t.trackNumber=2; t.startLBA=1000; t.pregapLBA=600; t.endLBA=1599;
            disc.tracks.push_back(t); disc.leadOutLBA=1600;
        } else if (invalid==1) disc.leadOutLBA=500;
        else if (invalid==2) disc.tracks.front().startLBA=1000;
        else disc.tracks.front().endLBA=MAXDWORD;
        run();
        check(discarded() && !lockCalls && !audioBlocks && !seekFixture.requested,
            invalidCases[invalid]);
    }

    disc=original;
    Reset(Mode::Good);
    device.SetSpeed(8);
    seekFixture.speed=[]()->WORD{return 4*CD_SPEED_1X;};
    run();
    check(ok && seekFixture.requested==1 && device.GetCurrentSpeed()==8*CD_SPEED_1X &&
        text.find("1x requested, 4x at start and end")!=std::string::npos && lockCalls==1 && unlockCalls==1,
        "the first speed request preserves the previous 8x setting and reports a measured 4x");
    Reset(Mode::Good);
    int polls=0;
    seekFixture.speed=[&]()->WORD{return ++polls==1 ? CD_SPEED_MAX : 4*CD_SPEED_1X;};
    run();
    check(ok && polls==3 && text.find("1x requested, 4x at start and end")!=std::string::npos,
        "a drive settling at 4x can replace its initial maximum-speed marker");
    Reset(Mode::Good);
    polls=0;
    seekFixture.speed=[&]()->WORD{++polls;g_interrupt.SetInterrupted(true);return CD_SPEED_MAX;};
    run();
    check(discarded() && polls==1 && audioBlocks==1 && device.GetCurrentSpeed()==8*CD_SPEED_1X,
        "cancelling during speed verification prevents subsequent polls and reads");
    Reset(Mode::Good);
    seekFixture.speed=[]()->WORD{return CD_SPEED_MAX;};
    run();
    check(!ok && result.analyzedSectors==100 && text.find("speed unverified")!=std::string::npos &&
        text.find("start unavailable")!=std::string::npos && text.find("372x")==std::string::npos,
        "unknown speed never becomes a confirmed multiplier or erases readable samples");
    check(text.find("Overall assessment: INCOMPLETE")!=std::string::npos &&
        text.find("No concerning audio")==std::string::npos,
        "missing speed confirmation keeps the overall assessment incomplete");
    Reset(Mode::Good);
    polls=0;
    seekFixture.speed=[&]()->WORD{return (++polls==1 ? 4 : 8)*CD_SPEED_1X;};
    run();
    check(ok && text.find("start 4x, end 8x")!=std::string::npos,
        "different start and end speeds remain visible");
    Reset(Mode::Good);
    seekFixture.acceptSpeed=false;
    run();
    check(!ok && text.find("request rejected")!=std::string::npos && device.GetCurrentSpeed()==8*CD_SPEED_1X,
        "a rejected speed request leaves the scan incomplete");

    Reset(Mode::Good);
    disc.mediaIdentity=surfaceMedia;
    ++surfaceMedia->changeCount;
    run();
    check(discarded() && !disc.mediaIdentity && !audioBlocks && !seekFixture.requested,
        "a stale TOC stops the scan before speed selection");
    Reset(Mode::Good);
    disc.mediaIdentity=surfaceMedia;
    onAudioBlock=[](DWORD,DWORD,BYTE*,C2ReadTrace&){if(audioBlocks==3) ++surfaceMedia->changeCount;return true;};
    run();
    check(discarded() && !disc.mediaIdentity && audioBlocks==3 && unlockCalls==1,
        "a changed media counter discards every earlier sample");
    Reset(Mode::Good);
    surfaceMedia.reset();lockAccepted=false;signalChange=true;
    run();
    check(discarded() && audioBlocks==1 && !audioReads && unlockCalls==1,
        "command sense alone can identify a swap when a drive lacks a counter or tray lock");
    Reset(Mode::Good);
    surfaceMedia.reset();
    onAudioBlock=[](DWORD,DWORD,BYTE*,C2ReadTrace&){trayReady=false;return false;};
    run();
    check(discarded() && audioBlocks==1 && !audioReads,"loss of readiness prevents retries on an empty drive");
    Reset(Mode::Good);
    disc.mediaIdentity=surfaceMedia;
    seekFixture.changeOnUnlock=true;
    run();
    check(discarded() && !disc.mediaIdentity,"a change on tray release suppresses the entire report");
    Reset(Mode::Good);
    g_interrupt.SetInterrupted(true);
    run();
    check(discarded() && !lockCalls && !seekFixture.requested && !audioBlocks,
        "a pending cancellation prevents any drive work");
    for (int at:{1,5}) {
        Reset(Mode::Good);
        onAudioBlock=[=](DWORD,DWORD,BYTE*,C2ReadTrace&){if(audioBlocks==at)g_interrupt.SetInterrupted(true);return true;};
        run();
        check(discarded() && audioBlocks==at && !audioReads && device.GetCurrentSpeed()==8*CD_SPEED_1X &&
            unlockCalls==1 && text.find("View > Clear output")!=std::string::npos,
            at==1 ? "cancelling on the first window releases the drive without reporting results" :
                    "cancelling on the final window releases the drive without reporting results");
    }
    Reset(Mode::Good);
    onAudioBlock=[](DWORD,DWORD,BYTE*,C2ReadTrace&){return false;};
    verifyRead=[](DWORD,BYTE*){g_interrupt.SetInterrupted(true);return true;};
    run();
    verifyRead={};
    check(discarded() && audioReads==1 && audioBlocks==1,"cancelling a retry prevents the next individual read");
    Reset(Mode::Good);
    return failures;
}
}

void GuiSink::AppendSurfaceMap(std::shared_ptr<const SurfaceMapPlot> plot) {
    consolePlot=std::move(plot);
}
std::wstring GetWorkingDirectory() { return logRoot.wstring(); }
bool ReadPlainLeadOut(const BYTE* cdb,DWORD size,BYTE* sk,BYTE* asc,DWORD* transferred) {
    if (!sk || !asc || !transferred || size!=AUDIO_SECTOR_SIZE || trayDepth!=1 ||
        cdb[6] || cdb[7] || cdb[8]!=1 || cdb[10] || (cdb[9]!=0x10 && cdb[9]!=0xf8))
        throw std::runtime_error("Unexpected plain overread command");
    const DWORD at=(DWORD(cdb[2])<<24)|(DWORD(cdb[3])<<16)|(DWORD(cdb[4])<<8)|cdb[5];
    plainOverreads.push_back(at);
    C2ReadTrace::Command cmd{cdb[9],true,0,0,0};
    if (onPlainOverread) onPlainOverread(at,cmd);
    *sk=cmd.key; *asc=cmd.asc;
    *transferred=shortPlain ? size-1 : size;
    return cmd.ok;
}
bool ReadLeadAreaToc(const BYTE* cdb,void* buffer,DWORD size,BYTE* sk,BYTE* asc,DWORD* transferred) {
    if (!transferred || !sk || !asc || trayDepth!=1 || cdb[7]*256u+cdb[8]!=size)
        throw std::runtime_error("Unchecked lead-area TOC transfer");
    *transferred=0;
    if(cdb[2]==2 && !cdb[6]) {
        ++fullTocReads;
        if(cancelFullToc) g_interrupt.SetInterrupted(true);
        if(failFullToc){*sk=3;*asc=0x11;return false;}
        if(!fullToc.empty()) {
            if(fullToc.size()>size)throw std::runtime_error("Full TOC buffer too small");
            std::memcpy(buffer,fullToc.data(),fullToc.size());
            *transferred=static_cast<DWORD>(fullToc.size());
            return true;
        }
    } else if (!cdb[1] && !cdb[2] && cdb[6]==0xaa && size==12) {
        ++aaReads;
        if(aaAddress) {
            const BYTE toc[]={0,10,1,1,0,0x10,0xaa,0,BYTE(aaAddress>>24),BYTE(aaAddress>>16),
                BYTE(aaAddress>>8),BYTE(aaAddress)};
            std::memcpy(buffer,toc,sizeof toc);
            *transferred=sizeof toc;
            return true;
        }
    } else throw std::runtime_error("Unexpected lead-area TOC command");
    *sk=5;*asc=0x24;
    return false;
}
bool ReadDiagnosticLeadOut(void* buffer,DWORD* transferred) {
    ++tocReads;
    const BYTE toc[12]={0,10,1,1,0,0x10,0xaa,0,0,0,0,leadOut};
    std::memcpy(buffer,toc,sizeof toc);
    *transferred=sizeof toc;
    return true;
}
bool ScsiDrive::ReadRawPWAt(DWORD first,DWORD count,DWORD at,BYTE* sub) {
    if (count>7 || at<first || at-first>=count)
        throw std::runtime_error("Out-of-range P-W retry");
    BYTE audio[AUDIO_SECTOR_SIZE]{};
    return ReadSector(at,audio,sub);
}
std::vector<ScsiDrive::QPosition> ScsiDrive::ReadPregapQBlock(DWORD first,DWORD count,PregapRead form,
    PregapReadStats& stats) {
    if (form!=PregapRead::RawPW || stats.trace.requested<first || stats.trace.requested>=first+count)
        throw std::runtime_error("Unexpected diagnostic Q read");
    BYTE audio[AUDIO_SECTOR_SIZE]{};
    BurnFidelity::PW pw{};
    if (scripted)
        qWindows[stats.trace.requested].emplace_back(attempts[stats.trace.requested]+1,count);
    if (ReadSector(stats.trace.requested,audio,pw.data())) {
        stats.trace.present=true;
        stats.trace.bytes=BurnFidelity::Extract(pw);
    }
    return {};
}

void ScsiDrive::SetSpeed(int speed, int) { m_currentSpeed = speed == 0 ? CD_SPEED_MAX : static_cast<WORD>(speed * CD_SPEED_1X); }
bool ScsiDrive::RequestSpeed(int speed,int write) {
    speedRequests.push_back(speed);
    if (!speed && rejectMax) return false;
    seekFixture.requested=speed;
    if (!seekFixture.acceptSpeed) return false;
    SetSpeed(speed,write);
    return true;
}
bool ScsiDrive::GetModePage2A(std::vector<BYTE>& page) {
    page.assign(22,0);
    page[0]=0x2a;
    page[12]=static_cast<BYTE>(comparisonBufferKB>>8);
    page[13]=static_cast<BYTE>(comparisonBufferKB);
    return true;
}
bool ScsiDrive::GetActualSpeed(WORD& read, WORD& write) {
    read=seekFixture.speed ? seekFixture.speed() : m_currentSpeed;
    write=0;
    return true;
}
ScsiDrive::SpeedSnapshot ScsiDrive::CaptureInspectionSpeeds(DriveCapabilities&) {
    return {OpenSession(), m_currentSpeed, 0, false};
}
bool ScsiDrive::VerifyInspectionSpeeds(const SpeedSnapshot&, DriveCapabilities&) {
    throw std::runtime_error("Unexpected speed restore on diagnostic drive");
}
bool ScsiDrive::RequestInspectionSpeed(const SpeedSnapshot&, WORD) {
    throw std::runtime_error("No speeds advertised by diagnostic drive");
}
int ScsiDrive::GetLowestHonoredSpeed(bool apply) { if (apply) SetSpeed(1); return 1; }
bool ScsiDrive::SpinDown() { return true; }
bool ScsiDrive::CheckC2Support() { return surfaceC2; }
bool PioneerVendor::IsPioneerDrive() { return surfacePioneer; }
bool PioneerVendor::GetCdPhysicalTrackParameters(uint32_t at,double& velocity,double& pitch) {
    geometryAddress=at; velocity=1.25; pitch=1.55; return surfacePioneer;
}
bool ScsiDrive::DetectCapabilities(DriveCapabilities& caps) {
    caps.model="Simulated";caps.firmware="1";caps.bufferSizeKB=1;
    caps.activeCDReadProbesPerformed=true;
    caps.supportsC2ErrorReporting=false;
    return true;
}
bool ScsiDrive::ReadDriveMetadata(DriveCapabilities&) {return false;}
std::wstring GetDriveCharacterizationProfilePath() {throw std::runtime_error("Unexpected profile access");}
bool ScsiDrive::GetDriveInfo(std::string& vendor,std::string& model) {
    vendor="TEST"; model="C2"; return true;
}
bool ScsiDrive::ReadSectorsAudioOnly(DWORD at,DWORD count,BYTE* data) {
    if (recoveryWindow) return recoveryWindow(at,count,data);
    std::memset(data,mode==Mode::SecureCapture ? 0x33 : 0,count*AUDIO_SECTOR_SIZE);
    return true;
}
bool ScsiDrive::ReadSectorsAudioOnly(DWORD at,DWORD count,BYTE* data,C2ReadTrace* trace) {
    if (!trace || !m_balanceReads || trayDepth<1 || !count || count>27)
        throw std::runtime_error("Expected a monitored audio window");
    ++audioBlocks;
    *trace={};
    if (signalChange) m_balanceReads->Failure(BalanceProbeEvidence::Phase::Sweep,at,6,0x28,0);
    if (mode==Mode::NoAudio || mode==Mode::HalfAudio) return false;
    std::memset(data,0,AUDIO_SECTOR_SIZE*count);
    return !onAudioBlock || onAudioBlock(at,count,data,*trace);
}
bool ScsiDrive::TestOverread(bool) { return false; }
bool ScsiDrive::GetMediaProfile(WORD& profile, std::string& name) {
    profile=readOnlyCD ? 0x0008 : 0x0009;
    name=readOnlyCD ? "CD-ROM" : "CD-R";
    return true;
}
bool ScsiDrive::ReadSectorAudioOnly(DWORD at, BYTE* audio, C2ReadTrace*) {
    ++audioReads;
    if (verifyRead) return verifyRead(at,audio);
    if (verificationFixture) {std::memset(audio,0x33,AUDIO_SECTOR_SIZE);return true;}
    if (mode == Mode::NoAudio || (mode == Mode::OriginFail && audioReads>2) || (mode == Mode::HalfAudio && audioReads % 2 == 0)) return false;
    std::memset(audio, 0, AUDIO_SECTOR_SIZE);
    return true;
}
bool ScsiDrive::ReadSector(DWORD lba, BYTE* audio, BYTE* sub) {
    ++rawReads;
    if (mode==Mode::BadQ) return false;
    if (scripted) {
        const auto q=scripted(lba,++attempts[lba]);
        if (!q) return false;
        BurnFidelity::PW pw{};
        BurnFidelity::Overlay(pw,*q);
        if (mutatePW) mutatePW(lba,attempts.at(lba),pw);
        std::copy(pw.begin(),pw.end(),sub);
        return true;
    }
    if (mode == Mode::SecureCapture) {
        if (lba == 12 && ++targetReads != fullReadAttempt) return false;
        std::memset(audio, 0x33, AUDIO_SECTOR_SIZE);
        BYTE q[12]{};
        BuildPositionQ(q, 0, 1, 1, 0, 0, BYTE(lba), 0, 2, BYTE(lba));
        // A real capture with quiet P and R-W looks just like a Q-only repair.
        for (int i = 0; i < 96; ++i) sub[i] = (q[i/8] & (0x80 >> (i%8))) ? 0x40 : 0;
        return true;
    }
    if (mode == Mode::NoRaw || mode == Mode::FormattedOnly || mode == Mode::CancelQProbe ||
        (mode == Mode::HalfRaw && rawReads % 2 == 0)) return false;
    std::memset(audio, 0, AUDIO_SECTOR_SIZE);
    std::memset(sub, 0, SUBCHANNEL_SIZE);
    if (mode == Mode::EmptyRaw) return true;
    BYTE q[12] = { 0x01, 0x01, 0x01 };
    DWORD frame = lba + 150;
    q[3]=BinToBcd(BYTE(lba/4500));
    q[4]=BinToBcd(BYTE(lba/75%60));
    q[5]=BinToBcd(BYTE(lba%75));
    q[7] = BinToBcd(static_cast<BYTE>(frame / 4500));
    q[8] = BinToBcd(static_cast<BYTE>((frame / 75) % 60));
    q[9] = BinToBcd(static_cast<BYTE>(frame % 75));
    const auto crc = static_cast<uint16_t>(~SubchannelCRC16(q, 10));
    q[10] = static_cast<BYTE>(crc >> 8); q[11] = static_cast<BYTE>(crc);
    if (mode == Mode::BadCrc) q[11] ^= 0x01;
    for (int i=0; i<96; ++i) if (q[i/8] & (1 << (7-i%8))) sub[i] |= 0x40;
    if (mode == Mode::RawRW) for (int i=0; i<96; ++i) sub[i] |= 0x09;
    return true;
}
bool ScsiDrive::ReadSectorWithC2(DWORD lba, BYTE*, BYTE*, int& c2) {
    boundaryReads.push_back(lba);
    if (signalChange && m_balanceReads)
        m_balanceReads->Failure(BalanceProbeEvidence::Phase::Sweep,lba,6,0x28,0);
    if (surfaceRead) return surfaceRead(lba,c2);
    c2 = 0; return mode != Mode::NoAudio;
}
bool ScsiDrive::ReadSectorQSingle(DWORD, int& track, int& index) {
    ++formatted;
    if (mode == Mode::CancelQProbe) { g_interrupt.SetInterrupted(true); return false; }
    track=1; index=1;
    return mode == Mode::FormattedOnly || mode == Mode::Good;
}
bool ScsiDrive::ReadSectorQAdaptive(DWORD, int& track, int& index, DWORD, DWORD) {
    track=1; index=1; return mode != Mode::BadQ;
}
bool ScsiDrive::ReadSectorQControl(DWORD, int& control) {
    control=0;
    if (mode == Mode::CancelControl) g_interrupt.SetInterrupted(true);
    return true;
}
bool ScsiDrive::SeekToLBA(DWORD at) {
    ++seekCalls;
    m_lastSeekUnsupported=seekCalls==seekFixture.unsupportedAt;
    if (m_lastSeekUnsupported) return false;
    if (seekCalls==seekFixture.mediumChangeAt && m_balanceReads) {
        m_balanceReads->Failure(BalanceProbeEvidence::Phase::Sweep,at,6,0x28,0);
        return false;
    }
    if (seekFixture.onSeek) return seekFixture.onSeek(at);
    // Successful trials seek away, position at the origin, then time the destination.
    if (mode == Mode::PairFail && seekCalls <= 15) return seekCalls % 3 != 0;
    if (mode == Mode::FailSeeks) return seekCalls % 3 != 0;
    if (mode == Mode::PartialSeeks) return seekCalls != 3;
    return true;
}
void OpticalDrive::EnsureCapabilitiesDetected() { throw std::runtime_error("Unexpected multi-pass workflow in menu diagnostic tests"); }
bool ScsiDrive::SendSCSI(void*, BYTE, void*, DWORD, bool, DWORD) {
    throw std::runtime_error("Unexpected raw SCSI command in menu diagnostic tests");
}
DWORD OpticalDrive::CalculateTotalAudioSectors(const DiscInfo& disc) const {
    DWORD count=0;
    for (const auto& t : disc.tracks) if (t.isAudio) count += t.endLBA - ((t.trackNumber==1) ? 0 : t.pregapLBA) + 1;
    return count;
}

// Exercise the production secure sweeps and final whole-sector retry. Only
// the drive is simulated, including its windowed PCM responses.
bool ScsiDrive::PreventMediumRemoval(bool lock) {
    if (lock) {++trayDepth; ++lockCalls;}
    else {
        --trayDepth;
        ++unlockCalls;
        if (seekFixture.changeOnUnlock && m_balanceReads) m_balanceReads->mediumChanged=true;
    }
    return lockAccepted;
}
std::optional<MediaIdentity> ScsiDrive::ReadMediaIdentity() const {
    ++identityQueries;
    return surfaceMedia;
}
bool ScsiDrive::TestUnitReady() {return trayReady;}
bool ScsiDrive::ReadDataSector(DWORD at, BYTE* bytes) {
    return recoveryDataRead && recoveryDataRead(at,bytes,nullptr,m_balanceReads);
}
bool ScsiDrive::ReadDataSectorWithSubchannel(DWORD at, BYTE* bytes, BYTE* pw) {
    return recoveryDataRead && recoveryDataRead(at,bytes,pw,m_balanceReads);
}
bool ScsiDrive::CheckC2SupportAt(DWORD at,bool measured,BalanceProbeEvidence* evidence) {
    if (!measured || !evidence || m_balanceReads!=evidence || trayDepth<1)
        throw std::runtime_error("Expected monitored C2 capability probe");
    leadProbe=at;
    leadProbes.push_back(at);
    probeStartedWithDefaultForm=m_cddaSectorType==4 && m_cddaMainChannelFlags==0xf8 &&
        !m_cddaFormDiscovered && !m_cddaReadFormProbed;
    if (onLeadProbe) onLeadProbe(*evidence);
    m_c2Mode=surfaceC2 ? leadMode : C2Mode::NotSupported;
    return surfaceC2;
}
bool ScsiDrive::ReadSectorWithC2Ex(DWORD lba,BYTE* audio,BYTE*,int& pointers,BYTE* bitmap,const C2ReadOptions& options,
    BYTE* sk,BYTE* asc,BYTE*,int*,int*) {
    if (!options.trace) return false; // untraced secure-read fixture
    if (!m_balanceReads || trayDepth<1) throw std::runtime_error("Unmonitored boundary read");
    if (options.recheckMmc) {
        const bool ok=ReadSectorWithC2(lba,audio,nullptr,pointers);
        if (surfaceTrace) surfaceTrace(lba,*options.trace);
        return ok;
    }
    const int at=static_cast<int>(lba);
    leadReads.push_back(at);
    const BYTE flags=m_c2Mode==C2Mode::PlextorD8 ? BYTE(0x02) :
        BYTE(m_cddaMainChannelFlags | (m_c2Mode==C2Mode::ErrorBlock ? 2 : 4));
    C2ReadTrace::Command cmd{flags,true,0,0,0};
    if (at<0 && !allowNegative) cmd={0x02,false,5,0x21,0};
    else if (mode==Mode::NoAudio) cmd={0x02,false,3,0x11,0};
    else if (onLeadRead) onLeadRead(at,cmd,*options.trace);
    if (validationRead) validationRead(lba,audio,bitmap,cmd);
    if (signalChange) m_balanceReads->Failure(BalanceProbeEvidence::Phase::Sweep,lba,6,0x28,0);
    options.trace->Record(cmd);
    if(sk)*sk=cmd.key;
    if(asc)*asc=cmd.asc;
    pointers=cmd.pointers;
    return cmd.ok;
}
ReadErrorRecoveryGuard::ReadErrorRecoveryGuard(ScsiDrive& drive, int, bool) : m_drive(drive) {}
ReadErrorRecoveryGuard::~ReadErrorRecoveryGuard() = default;
bool RunSecureCapture(OpticalDrive& drive, DiscInfo& disc, int successfulAttempt) {
    Reset(Mode::SecureCapture);
    targetReads = 0;
    fullReadAttempt = successfulAttempt;
    SecureRipConfig config;
    config.useC2 = false;
    config.minPasses = config.maxPasses = config.requiredMatches = 2;
    SecureRipResult result;
    const bool ok = drive.ReadDiscSecure(disc, config, result);
    Reset(Mode::Good);
    return ok && result.byteRecoveredSectors == 1 && disc.badSectors.empty();
}

namespace {
int RunBurnChecks(OpticalDrive& drive,DiscInfo sample) {
    int failures=0;
    auto check=[&](bool ok,const char* label) {
        std::cout<<(ok ? "[PASS] " : "[FAIL] ")<<"18: "<<label<<'\n';
        if (!ok) ++failures;
    };
    using BurnFidelity::PW;
    const auto path=logRoot/L"original.sub";
    auto source=[&](DWORD count, const std::function<void(DWORD,PW&)>& change={}) {
        std::ofstream file(path,std::ios::binary|std::ios::trunc);
        for (DWORD at=0;at<count;++at) {
            PW pw{};
            BurnFidelity::Overlay(pw,Position(at));
            if (change) change(at,pw);
            file.write(reinterpret_cast<const char*>(pw.data()),pw.size());
        }
        if (!file) throw std::runtime_error("Could not prepare test SUB");
    };
    auto bytes=[&] {
        std::ifstream file(path,std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file),{});
    };
    auto begin=[] {
        Reset(Mode::Good);
        scripted=[](DWORD at,unsigned){return Position(at);};
    };
    bool ok=false;
    std::string text,logText;
    SubchannelBurnResult r;
    using Execution=SubchannelBurnResult::Execution;
    auto outcome=[&]{return MenuOutcome::SubchannelBurn(r,false);};
    auto playerPanel=[&] {
        PlayerCompatibility::Layout layout;
        layout.audio=layout.assessed=static_cast<int>(sample.tracks.size());
        return Capture([&] {
            PlayerCompatibility::Print(layout,16,MenuOutcome::Completed(outcome()),SubchannelBurnCheck::Advice(r));
        });
    };
    {
        auto compare=[&](BYTE index, bool invalidSource) {
            SubchannelBurnResult result;
            result.mediaProfile=9;
            result.referenceLoaded=true;
            result.sourceCrcErrors=invalidSource;
            std::ostringstream log;
            SubchannelBurnCheck::Check probe(result,log);
            auto source=Position(0);
            source[2]=index;
            auto observed=source;
            if (index==2) observed[2]=1;
            else observed[5]=1;
            probe.reference.resize(1);
            BurnFidelity::Overlay(probe.reference[0],source);
            probe.sourceQuality.push_back(SubchannelBurnCheck::Check::SourceQ::Valid);
            probe.CompareValidated(0,observed,{.repeatedQ=true});
            return SubchannelBurnCheck::Advice(result);
        };
        auto secondary=compare(2,false), countdown=compare(0,false), invalid=compare(1,true);
        check(secondary.action==DiscAdvice::Action::Test && secondary.starts.items.empty() &&
            !secondary.timingWarning,"secondary indexes alone do not prove a shifted track start");
        check(countdown.action==DiscAdvice::Action::Test && countdown.starts.items.size()==1 &&
            countdown.starts.items.front().cause=="INDEX 00 countdown differs","countdown differences are not INDEX 01 shifts");
        check(invalid.evidence==DiscAdvice::Evidence::ReferenceFile && invalid.starts.items.empty() &&
            !invalid.timingWarning,"an invalid reference cannot attribute a shifted start to a disc");
        SubchannelBurnResult partial;
        partial.mediaProfile=8;
        check(!SubchannelBurnCheck::Advice(partial).recordable && secondary.recordable,
            "the listening checklist distinguishes CD-ROM from a recordable profile");
        partial.unresolved=partial.missingReads=1;
        const auto coverage=SubchannelBurnCheck::Advice(partial);
        check(coverage.incompleteQ && coverage.evidence==DiscAdvice::Evidence::Coverage &&
            !coverage.timingWarning,"a missing raw command is a coverage gap");
        partial.sourceCrcErrors=partial.remainingTimingErrors=1;
        const auto independent=SubchannelBurnCheck::Advice(partial);
        check(independent.timingWarning && independent.evidence==DiscAdvice::Evidence::Subchannel &&
            !independent.detail.empty(),"a bad source does not suppress the disc's own timing errors");
    }
    auto scanLog=[&]() -> std::string {
        const auto mark=text.find("Subchannel log: ");
        if (mark==std::string::npos) return {};
        const auto first=mark+std::strlen("Subchannel log: ");
        const auto name=text.substr(first,text.find('\n',first)-first);
        std::ifstream file(std::filesystem::path(std::u8string(name.begin(),name.end())));
        return std::string(std::istreambuf_iterator<char>(file),{});
    };
    auto scan=[&](bool full=true,bool compare=true) {
        text=Capture([&]{
            ok=drive.VerifySubchannelBurnStatus(sample,r,4,full,compare ? path.wstring() : L"");
        });
        logText=scanLog();
    };
    auto has=[&](const char* value){return text.find(value)!=text.npos;};
    auto logged=[&](const char* value){return logText.find(value)!=logText.npos;};
    auto logSummaryMatches=[&](const auto& matches) {
        const auto pos=logText.find("=== Subchannel check summary ===");
        return pos!=logText.npos && matches(logText.substr(pos));
    };
    // Read only the final console block, never progress messages or the log.
    constexpr auto title="SUBCHANNEL VERIFICATION RESULT";
    auto field=[&](const std::string& name,const std::string& value) {
        const auto label=text.find("\n"+name+" ",text.find(title));
        if (label==text.npos) return false;
        const auto start=text.find_first_not_of(' ',label+1+name.size());
        return start!=text.npos && text.substr(start,text.find('\n',start)-start)==value;
    };
    sample.rawSectors={{1,2,3}};
    const auto saved=sample.rawSectors;
    source(1000);
    begin();
    scan(false);
    check(ok && !r.verified && r.totalSampled==r.planned && r.compared==r.totalSampled &&
        r.planned<1000 && r.planned>=500 && attempts.count(0) && attempts.count(999) &&
        !attempts.count(13) && logged("SAMPLED MATCH"),"quick windows include endpoints and cannot verify the whole disc");
    check(field("Exact copy verified","NO") && field("R-W content detected","NONE IN SAMPLE") &&
        has("The sample matched. Use a full scan to verify the copy."),
        "a perfect sample is qualified on screen");
    check(r.ValidatedQ()==r.planned && r.validatedQMatches==r.planned &&
        field("Validated Q coverage","100.00% ("+std::to_string(r.planned)+" / "+std::to_string(r.planned)+")") &&
        has("CD-R vs SUB, sample"),"quick Q coverage is scoped to the planned sample");
    {
        const auto& build=BuildInfo::Current();
        const auto& log=logText;
        const auto exe=BuildInfo::ExecutablePath();
        const auto stamp=BuildInfo::FormatTimestamp(BuildInfo::LinkTimestamp());
        check(std::filesystem::path(exe).is_absolute() && build.startup.find(exe)!=build.startup.npos &&
            build.startup.find(stamp)!=build.startup.npos && log.starts_with("# OptiScan raw P-W burn check") &&
            log.find("# Executable: "+BuildInfo::Utf8(exe)+"\n")!=log.npos &&
            log.find("# Build date/time: "+BuildInfo::Utf8(stamp))!=log.npos &&
            log.find(build.log)<log.find("Planned raw P-W reads:") && log.find(build.log)==log.rfind(build.log),
            "startup and the burn log identify the same running executable and build once");
        const auto longPath=L"C:\\音楽\\"+std::wstring(300,L'x')+L"\\OptiScan.exe";
        const auto example=BuildInfo::Describe(longPath,1704067200);
        check(example.startup.find(longPath)!=example.startup.npos &&
            example.startup.find(L"2024-01-01 00:00:00 UTC")!=example.startup.npos &&
            example.log.find("C:\\音楽\\"+std::string(300,'x')+"\\OptiScan.exe")!=example.log.npos &&
            example.csv.find("# build_utc=2024-01-01 00:00:00 UTC\n")!=example.csv.npos &&
            BuildInfo::FormatTimestamp(0)==L"unavailable" && BuildInfo::FormatTimestamp(MAXDWORD)==L"unavailable",
            "long Unicode paths and UTC dates survive formatting without inventing missing timestamps");
    }
    begin();
    source(1000,[](DWORD at,PW& pw){if (at==13) pw[95]^=0x40;});
    scan(false);
    check(playerPanel().find("MODERATE")==std::string::npos &&
        playerPanel().find("Pre-gap Extraction 4")==std::string::npos &&
        SubchannelBurnCheck::Advice(r).evidence==DiscAdvice::Evidence::ReferenceFile,
        "18: a defective reference outside the sample does not implicate recorded timing");
    check(ok && !attempts.count(13) && r.sourceCrcErrors==1 && r.exactMatches==r.planned && !r.verified &&
        logSummaryMatches([](const auto& s) {
            return s.find("Sector coverage (quick)")!=s.npos && s.find("SAMPLED MATCH")!=s.npos &&
                s.find("Source SUB CRC errors: 1 (entire file)")!=s.npos && s.find("EXACT COPY NOT VERIFIED")!=s.npos;
        }),"quick scan reports whole-file source CRC errors separately from sampled matches");
    source(1000);
    begin();
    scripted=[](DWORD at,unsigned){
        auto q=Position(at);
        if (at==6 || at==12) q[11]^=3;
        return q;
    };
    scan(false);
    check(!ok && r.multiBit==1 && r.unresolved==1 && !attempts.count(13) && !r.verified,
        "holes cannot supply neighboring votes or cause retries outside a quick window");
    begin();
    scan();
    check(ok && r.fullScan && r.verified && r.pMatches==1000 && r.qMatches==1000 &&
        r.rwMatches==1000 && r.compared==1000 && logged("VERIFIED - every original P-W"),
        "only complete first-read P, Q and R-W matches verify the source");
    check(has("Initial P-W read complete") && !has("Q recovery in progress") && !has("  Done") &&
        logged("=== Subchannel check summary ===") && logged("Original SUB comparison: 0 / 1000 sectors differ") &&
        logged("Burn fidelity: VERIFIED") && logged("Q analysis complete."),
        "a clean scan logs a source verdict without announcing unnecessary recovery");
    check(text.find("Subchannel log: ")<text.find(title) && text.find(title)==text.rfind(title) &&
        !has("=== Raw Q measurements") && !has("=== Subchannel check summary") && !has("=== Burn fidelity") &&
        logged("=== Raw Q measurements") && logged("=== Burn fidelity") && field("Scan status","COMPLETED") &&
        field("Original SUB match","100.0000% (1000 / 1000)") && field("Exact copy verified","YES") &&
        !has("Incorrect P states") &&
        has("FINAL ASSESSMENT\nQ data is present.\nThe subchannels match the original SUB exactly."),
        "the console ends with one plain-language verdict and the log retains the technical sections");
    check(r.execution==Execution::Completed && !r.recoveryPasses && outcome()==0 &&
        MenuOutcome::StepOutcome(16,outcome(),true)==0 && logSummaryMatches([](const auto& s) {
            return s.find("Scan execution: COMPLETED\n")!=s.npos && s.find("Recovery passes: not needed")!=s.npos &&
                s.find("Exact P-W sector matches: 1000 / 1000 (100.0000%")!=s.npos &&
                s.find("EXACT COPY VERIFIED")!=s.npos && s.find("CANCELLED")==s.npos;
        }),"clean first reads publish a verified result with no recovery passes, even with a later Stop");
    check(field("Validated Q fidelity","100.0000% (1000 / 1000)") &&
        field("Validated Q coverage","100.00% (1000 / 1000)") &&
        field("Source SUB integrity","NO Q PACKET ERRORS DETECTED") && !r.confirmedQDifferences &&
        logged("Validated Q fidelity") && logged("Validated Q coverage"),
        "a full clean scan publishes both Q percentages on screen and in the log");

    // Valid control changes differ from a clock shift. They need a second
    // observation before a source disagreement can be called repeatable.
    auto controlChange=[](DWORD at) {
        auto q=Position(at);
        q[0]^=0x20;
        SubchannelFillCRC(q.data());
        return q;
    };
    {
        BurnFidelity::Image plan;
        plan.sectors=1000;
        plan.tracks.emplace_back(1,0,0);
        plan.sub.resize(plan.sectors);
        for (DWORD at=0;at<plan.sectors;++at) BurnFidelity::Overlay(plan.sub[at],Position(at));
        plan.sub[100][95]^=0x40;
        auto run=[&](bool raw,const std::function<bool()>& same=[] {return true;}) {
            std::ostringstream log;
            text=Capture([&]{drive.VerifyPreparedSubchannels(plan,raw,r,log,same);});
            logText=log.str();
            return WriteDiscInternal::WithSubchannels(Recording::Verified,r,raw);
        };
        begin();
        check(plan.Analyze([]{return false;}) && plan.repaired==1 && run(true)==Recording::Verified &&
            r.verified && r.validatedQMatches==1000 && logged("prepared raw P-W stream") &&
            field("Exact stream verified","YES") && !has("Exact copy verified") &&
            logged("Validated Q fidelity") && field("Validated Q coverage","100.00% (1000 / 1000)"),
            "Menu 3 comprehensive readback compares the actual prepared stream after in-memory repair");
        begin();
        scripted=[&](DWORD at,unsigned){return at==100 ? controlChange(at) : Position(at);};
        check(run(true)==Recording::Differences && r.confirmedQDifferences==1 &&
            logged("Confirmed burn differences"),"Menu 3 repeated Q differences override a clean audio readback");
        begin();
        scripted=[](DWORD at,unsigned n){return Position(at>=200 && at<210 && n==1 ? at-3 : at);};
        check(run(true)==Recording::Inconclusive && r.displacedQ==10 && r.recoveredDisplacedQ==10 &&
            !r.confirmedQDifferences && r.validatedQMatches==1000 && !r.verified,
            "Menu 3 displaced readback cannot prove either a burn error or an exact P-W copy");
        const auto detailed=scanLog();
        check(field("Stream matches on retry","10 sectors") &&
            has("All validated Q packets matched the prepared write stream at the requested address.") &&
            has("10 original reads differed from the prepared write stream.") &&
            logged("Stream matches on retry") && !logged("SUB ") && !has("the SUB") &&
            detailed.find("validated Q matches prepared write stream after rereads")!=std::string::npos &&
            detailed.find("matching the prepared stream at the requested address")!=std::string::npos &&
            detailed.find("SUB ")==std::string::npos,
            "Menu 3 console and both logs consistently identify the prepared stream on recovery");
        begin();
        check(run(false)==Recording::Verified && !r.referenceLoaded && !r.verified &&
            logged("Integrity only") && field("Validated Q fidelity","NOT COMPARED") &&
            WriteDiscInternal::WithSubchannels(Recording::Differences,r,false)==Recording::Differences,
            "Menu 3 recorder-generated subchannels have no fabricated exact reference");
        begin();
        check(run(true,[]{return rawReads<50;})==Recording::Inconclusive && !r.verified &&
            !r.validatedQMatches && logged("Results discarded") && !has("SUBCHANNEL VERIFICATION RESULT"),
            "Menu 3 disc changes discard comprehensive readback evidence");
        begin();
        scripted=[](DWORD at,unsigned) { if (at==95) g_interrupt.SetInterrupted(true); return Position(at); };
        check(run(true)==Recording::Inconclusive && r.execution==Execution::Cancelled &&
            !r.verified && logged("CANCELLED"),"Menu 3 stopping the extra scan preserves the recorded-disc outcome");
        for (bool frozen:{false,true}) {
            begin();
            plan={};
            plan.mode=BurnMode::Archival;
            plan.sectors=1000;
            plan.tracks.emplace_back(1,0,0);
            plan.tracks.emplace_back(2,500,500);
            plan.sub.resize(1000);
            scripted=[frozen](DWORD at,unsigned) {
                if (frozen) return TwoTrackQ(at,503,505,true);
                auto q=TwoTrackQ(at,499,499);
                if (at==499) EncodeMCN(q.data(),"0075677229726",BYTE(at%75));
                return q;
            };
            mutatePW=[frozen](DWORD at,unsigned,PW& pw) {
                if (frozen && at>=503 && at<505) for (auto& s:pw) s|=0x80;
            };
            for (DWORD at=0;at<1000;++at) {
                BurnFidelity::Overlay(plan.sub[at],*scripted(at,0));
                mutatePW(at,0,plan.sub[at]);
            }
            const auto before=plan.sub;
            const bool ready=plan.Analyze([]{return false;});
            const auto result=run(true);
            check(ready && r.execution==Execution::Completed && r.planned==1000 && r.compared==1000 &&
                r.validatedQMatches==1000 && !r.sourceLayoutErrors && !r.timingErrors && plan.sub==before &&
                (frozen ? result==Recording::Verified && !r.affected :
                    !plan.tracks[1].exactEdge && plan.tracks[1].index01==499 &&
                    logged("boundary unconfirmed") && has("for scan coverage only") &&
                    WriteDiscInternal::WithSubchannels(Recording::Inconclusive,r,true)==Recording::Inconclusive),
                frozen ? "Menu 3 reads a corroborated frozen countdown without spurious timing defects" :
                "Menu 3 scans every sector when metadata covers INDEX 01 before the CUE edge");
        }
    }
    for (bool original : {false,true}) {
        begin();
        readOnlyCD=original;
        scripted=[&](DWORD at,unsigned) { return at==100 ? controlChange(at) : Position(at); };
        scan();
        check(ok && !r.verified && attempts[100]==2 && r.confirmedQDifferences==1 &&
            !r.invalidSourceQDifferences && !r.unconfirmedQDifferences &&
            field("Validated Q fidelity","99.9000% (999 / 1000)") && field("  Q differences","1") &&
            has("Confirmed burn differences")==!original && has("Confirmed disc differences")==original &&
            logged("LBA 100 | confirmed Q difference vs valid SUB at requested address"),
            original ? "a repeatable difference on a CD-ROM is not attributed to a burn" :
                "a valid Q change outside a boundary is repeated before reporting a CD-R difference");
    }
    begin();
    scripted=[&](DWORD at,unsigned n) {return at==100 && n==1 ? controlChange(at) : Position(at);};
    scan();
    check(ok && !r.verified && r.exactMatches==999 && r.restoredQMatches==1 && !r.confirmedQDifferences &&
        field("Validated Q fidelity","100.0000% (1000 / 1000)") && field("Q matched SUB on retry","1 sector"),
        "a one-off difference is a readback problem when the accepted pair matches the SUB");
    begin();
    scripted=[&](DWORD at,unsigned n) {
        if (at!=100) return Position(at);
        if (n>1) return controlChange(at);
        auto q=Position(at);
        q[11]^=1;
        return q;
    };
    scan();
    check(ok && r.recovered==1 && r.confirmedQDifferences==1 && r.validatedQMatches==999 &&
        !r.restoredQMatches && field("Validated Q fidelity","99.9000% (999 / 1000)"),
        "an accepted reread pair is compared at the requested address, never assumed to match");
    begin();
    scripted=[&](DWORD at,unsigned) {
        if (at==100) { g_interrupt.SetInterrupted(true); return controlChange(at); }
        return Position(at);
    };
    scan();
    check(!ok && r.execution==Execution::Cancelled && r.unconfirmedQDifferences==1 &&
        !r.confirmedQDifferences && field("Unconfirmed Q diffs","1") &&
        field("Validated Q coverage","10.10% (101 / 1000)") && has("CD-R vs SUB, partial"),
        "cancellation before confirmation leaves a valid single observation unconfirmed");

    // Like the full-disc report, include a shifted run with both accepted and
    // unresolved clocks, a bad payload, a CRC-only inference and overlapping
    // P/Q/R-W differences. Nothing here changes the first-read comparison.
    begin();
    scripted=[](DWORD at,unsigned n) {
        if (at>=100 && at<110 && (n==1 || at==109)) return Position(at-3);
        auto q=Position(at);
        if (at==125) q[3]^=0x10;
        if (at==200) q[11]^=1;
        return q;
    };
    mutatePW=[](DWORD at,unsigned,PW& pw){if (at==100) pw[0]|=0x81;};
    scan();
    check(!ok && !r.complete && !r.verified && r.execution==Execution::Completed && r.recoveryPasses==4 &&
        outcome()==MenuOutcome::CompletedWithWarnings && MenuOutcome::StepOutcome(16,outcome(),true)==outcome() &&
        r.unresolved==2 && r.remainingCrcErrors==1 && r.remainingTimingErrors==1 &&
        logSummaryMatches([](const auto& s) {
            return s.find("Scan execution: COMPLETED WITH UNRESOLVED CHECKS")!=s.npos &&
                s.find("1000 / 1000 planned sectors readable (100.00%)")!=s.npos &&
                s.find("Recovery passes: 4 / 4 completed")!=s.npos &&
                s.find("Unresolved CRC errors: 1 | Unresolved timing/layout errors: 1")!=s.npos &&
                s.find("CANCELLED")==s.npos && s.find("interrupted")==s.npos;
        }),"completed scan with unresolved CRC and timing errors publishes a warning instead of cancellation");
    check(r.exactMatches==988 && r.displacedQ==10 && r.recoveredDisplacedQ==9 && r.singleBit==1 &&
        logSummaryMatches([](const auto& s) {
            return s.find("Exact P-W sector matches: 988 / 1000 (98.8000%")!=s.npos &&
                s.find("Detected Q displacement: -3 frames")!=s.npos &&
                s.find("Displacement recovery: 9 / 10 (90.00%)")!=s.npos &&
                s.find("R-W content: DETECTED")!=s.npos && s.find("CD+G graphics: UNCONFIRMED")!=s.npos &&
                s.find("FINAL VERDICT: SUBCHANNELS PRESENT | EXACT COPY NOT VERIFIED")!=s.npos &&
                s.find("Recommendation: Preserve raw subchannels.")!=s.npos;
        }),"summary counts overlapping differences once and separates displacement recovery from burn fidelity");
    check(field("Scan status","COMPLETED WITH UNRESOLVED CHECKS") && !has("CANCELLED") &&
        field("Sector coverage (full)","1000 / 1000 (100.00%)") && field("Recovery passes","4 completed") &&
        field("Subchannels present","YES") && field("R-W content detected","YES") &&
        field("CD+G graphics","UNCONFIRMED") && field("Original SUB match","98.8000% (988 / 1000)") &&
        field("Exact copy verified","NO") && field("  Valid first reads","988") &&
        field("  Recovered by rereads","9") && field("  Inferred repairs","1") && field("  Unresolved","2") &&
        field("  -3 frames","10 sectors") && field("  Recovery success","90.00% (9 / 10)") &&
        has("12 original reads differed from the SUB.\nAn exact reproduction could not be established.\nPreserve raw subchannels."),
        "completed console report separates coverage, original fidelity, Q recovery and unresolved checks");
    check(r.ValidatedQ()==997 && r.validatedQMatches==997 && r.restoredQMatches==9 &&
        !r.confirmedQDifferences && field("Validated Q coverage","99.70% (997 / 1000)") &&
        field("Validated Q fidelity","100.0000% (997 / 997)") && field("  Q matches shifted SUB","10 / 10") &&
        has("All validated Q packets matched the SUB at the requested address.") && !r.verified,
        "shifted reads, CRC inferences and unresolved packets never inflate validated Q fidelity or coverage");

    begin();
    scripted=[](DWORD at,unsigned n) {return Position(at>=20 && at<30 && n==1 ? at-3 : at);};
    scan();
    check(ok && r.displacedQ==10 && r.displacements.size()==1 && r.displacements[0].frames==-3 &&
        r.displacements[0].sourceMatches==10 && r.recovered==10 && logged("Q repeat disagreements: 10") &&
        r.qMatches==990 && !r.verified,
        "a correct immediate repeat preserves both the first-read shift and the disagreement");
    check(text.find("Initial P-W read complete")<text.find("Original SUB comparison: 10 / 1000") &&
        text.find("Original SUB comparison: 10 / 1000")<text.find("Q recovery in progress") &&
        text.find("Q recovery in progress")<text.find("Q recovery pass 1 | Sectors to reread: 10") &&
        has("\r  Q recovery pass 2 [") && has("Drive speed: no change") &&
        logged("matching the source at the requested address: 10 / 10") && logged("Burn fidelity: MISMATCH"),
        "show first-read differences before live retry progress and retain them after Q recovery");
    auto shiftedMatches=[](const std::string& report,int recovered) {
        return report.find("matching the source at the requested address: 10 / 10")!=report.npos &&
            report.find("Immediate P-W repeats: 10 / 10")!=report.npos &&
            report.find("Recovery passes: "+std::to_string(recovered)+" / 10")!=report.npos;
    };
    check(field("  Recovery success","100.00% (10 / 10)") && field("Exact copy verified","NO") &&
        shiftedMatches(logText,10),
        "overlapping immediate and recovery matches count each displaced sector once");
    check(r.execution==Execution::Completed && r.recoveryPasses==2 && outcome()==MenuOutcome::CompletedWithWarnings &&
        logged("Recovery passes: 2 / 4 completed (no further passes needed)") &&
        logged("Displacement recovery: 10 / 10 (100.00%)") && logged("EXACT COPY NOT VERIFIED"),
        "an early end after two good passes still reports original differences");
    begin();
    scripted=[](DWORD at,unsigned n) {return Position(at>=20 && at<30 && n!=2 ? at-3 : at);};
    scan();
    check(!ok && r.displacedQ==10 && r.qMatches==990 && !r.verified && !r.recovered && r.unresolved==10 &&
        field("  Recovery success","0.00% (0 / 10)") && shiftedMatches(logText,0) && logSummaryMatches([](const auto& s) {
            return s.find("Unresolved: 10")!=s.npos && s.find("Displacement recovery: 0 / 10 (0.00%)")!=s.npos;
        }),"immediate-only matches explain displaced Q without voting for recovery");

    begin();
    scan(true,false);
    check(ok && !r.referenceLoaded && logSummaryMatches([](const auto& s) {
        return s.find("1000 / 1000 attempted sectors had valid Q without CRC inference")!=s.npos &&
            s.find("Valid on first read: 1000")!=s.npos && s.find("Inferred CRC repairs: 0")!=s.npos &&
            s.find("Source SUB CRC errors:")==s.npos && s.find("Exact P-W sector matches:")==s.npos &&
            s.find("NO SOURCE COMPARISON")!=s.npos;
    }),"a clean scan without a SUB identifies all Q packets as valid first reads");
    check(field("Original SUB match","NOT COMPARED") && field("Exact copy verified","NOT CHECKED") &&
        field("Validated Q fidelity","NOT COMPARED") && field("Validated Q coverage","100.00% (1000 / 1000)") &&
        !has("Confirmed burn differences") && !has("Source SUB integrity") &&
        field("  Valid first reads","1000") && !has("Displacement detected") && !has("Source SUB CRC errors"),
        "console distinguishes an omitted SUB from a failed comparison");
    begin();
    scripted=[](DWORD at,unsigned) {
        auto q=Position(at);
        if (at==120) q[11]^=1;
        return q;
    };
    scan(true,false);
    check(ok && !r.referenceLoaded && r.validatedPW==1000 && r.singleBit==1 && logSummaryMatches([](const auto& s) {
        return s.find("999 / 1000 attempted sectors had valid Q without CRC inference")!=s.npos &&
            s.find("Valid on first read: 999")!=s.npos && s.find("Recovered by matching rereads: 0")!=s.npos &&
            s.find("Inferred CRC repairs: 1 (1 single-bit, 0 multi-bit)")!=s.npos && s.find("Unresolved: 0")!=s.npos;
    }),"a reconstructed CRC without a SUB is distinct from Q read back as valid");

    for (int mask : {0x80,0x01,0x81}) {
        begin();
        mutatePW=[mask](DWORD at,unsigned n,PW& pw) {
            if (at==10 && n==2) pw[0]^=BYTE(mask);
        };
        scan();
        const bool p=(mask&0x80)!=0, rw=(mask&1)!=0;
        if (!p && rw) check(playerPanel().find("MODERATE")==std::string::npos &&
            playerPanel().find("Pre-gap Extraction 4")==std::string::npos &&
            playerPanel().find("CD+G")!=std::string::npos,"18: unstable graphics do not imply timing failure");
        check(!ok && !r.complete && !r.verified && !r.affected && r.unstableP==int(p) && r.unstableRW==int(rw) &&
            field("Scan status","COMPLETED WITH UNRESOLVED CHECKS") && field("  Unresolved","0") &&
            field("Unconfirmed P repeats","1")==p && field("Unconfirmed R-W repeats","1")==rw &&
            !has("Incorrect P states") &&
            logSummaryMatches([&](const auto& s) {
                return s.find("COMPLETED WITH UNRESOLVED CHECKS")!=s.npos && s.find("CANCELLED")==s.npos &&
                    (s.find("Unconfirmed P repeats: 1")!=s.npos)==p &&
                    (s.find("Unconfirmed R-W repeats: 1")!=s.npos)==rw;
            }),p && rw ? "summary identifies both unstable channels on the same sector" :
                p ? "summary identifies a P-only repeat failure" : "summary identifies an R-W-only repeat failure");
    }

    begin();
    scripted=[](DWORD at,unsigned n) {
        auto q=Position(at);
        if ((at==110 || at==220) && n==1) q[11]^=1;
        if (at==220 && n==3) g_interrupt.SetInterrupted(true);
        return q;
    };
    mutatePW=[](DWORD at,unsigned n,PW& pw) {
        if ((at==110 || at==220) && n>=2) {pw[0]|=9;pw[1]|=6;}
    };
    scan();
    check(!ok && !r.complete && !r.verified && r.recovered==1 && r.validatedPW==999 &&
        r.pChannelCorrect==999 && r.rwDataPresent==1 && r.cdgPacketsFound==1 &&
        r.rwMatches==1000 && r.qMatches==998 && logged("Partial content assessment: 999 / 1000") &&
        logged("Sectors recovered before interruption: 1 (matching rereads: 1, CRC reconstructions: 0)") &&
        logged("INCOMPLETE") && logged("Q analysis interrupted") && !logged("RECOVERABLE"),
        "cancelling the second Q repair keeps P and R-W from the accepted first pair only");
    check(logged("Q recovery interrupted. Last pass 2 attempted 2 / 2 rereads.") &&
        logged("Q analysis incomplete. 999 / 1000") && logged("Sectors with repeated nonzero R-W data: 1.") &&
        logSummaryMatches([](const auto& s) {
            return s.find("Valid on first read: 998")!=s.npos && s.find("Recovered by matching rereads: 1")!=s.npos &&
                s.find("Unconfirmed at interruption: 1")!=s.npos && s.find("Unresolved:")==s.npos;
        }),
        "an interrupted pass reports attempts separately from accepted sectors in the final summary");
    check(r.execution==Execution::Cancelled && outcome()==2 && r.recoveryPasses==1 &&
        field("Scan status","CANCELLED by user") && field("  Unconfirmed at stop","1") &&
        has("Verification was cancelled.") && !has("Sectors not attempted") &&
        has("2 original reads differed from the SUB.") &&
        field("  Recovered by rereads","1") && !has("  Unresolved") && !has("COMPLETED WITH UNRESOLVED") &&
        logText.find(BuildInfo::Current().log)!=std::string::npos &&
        logSummaryMatches([](const auto& s) {
            return s.find("Scan execution: CANCELLED")!=s.npos && s.find("Recovery passes: 1 / 4 completed")!=s.npos &&
                s.find("Unresolved CRC errors:")==s.npos && s.find("Scan execution: COMPLETED")==s.npos;
        }),"Stop during the last reread of a pass counts only previously completed passes");
    begin();
    scripted=[](DWORD at,unsigned n) {
        auto q=Position(at);
        if ((at==220 && n==1) || ((at==110 || at==330) && n<=2)) q[11]^=1;
        if (at==330 && n==4) g_interrupt.SetInterrupted(true);
        return q;
    };
    scan();
    check(!ok && r.recovered==2 && r.validatedPW==999 && r.pChannelCorrect==999 &&
        r.qMatches==997 && !r.verified && logged("Sectors recovered before interruption: 2") &&
        has("Q recovery pass 3 | Sectors to reread: 2"),
        "partial analysis retains repairs completed in a different order from the physical LBAs");

    begin();
    scripted=[](DWORD at,unsigned) {return Position(at>=100 && at<900 && at%100<10 ? at-3 : at);};
    scan(true,false);
    {
        const auto& log=logText;
        auto previous=log.find("=== Q displacement");
        bool ordered=previous!=std::string::npos;
        for (int i=1;i<=8;++i) {
            const auto label="  LBA "+std::to_string(i*100)+"-"+std::to_string(i*100+9)+" | -3 frames";
            const auto current=log.find(label);
            ordered=ordered && current!=log.npos && current>previous && log.rfind(label)==current &&
                text.find(label)==text.npos;
            previous=current;
        }
        check(ordered && r.displacements.size()==8 && !has("Additional runs") && field("  -3 frames","80 sectors") &&
            log.find("Additional runs")==log.npos,
            "console totals all eight runs by shift and the log lists each run once in LBA order");
    }
    begin();
    scripted=[](DWORD at,unsigned) {
        if ((at>=110 && at<115) || (at>=410 && at<414)) return Position(at-3);
        if (at>=310 && at<317) return Position(at+1);
        return Position(at);
    };
    scan();
    check(field("  -3 frames","9 sectors") && field("  +1 frame","7 sectors") &&
        field("  Recovery success","0.00% (0 / 16)") && !has("=== Q displacement"),
        "the console groups repeated offsets by signed frame count and counts sectors, not runs");

    {
        const auto originalTracks=sample.tracks;
        auto next=sample.tracks.front();
        next.trackNumber=2;
        next.startLBA=next.pregapLBA=500;
        sample.tracks.front().endLBA=499;
        sample.tracks.push_back(next);
        auto clock=[](DWORD at) {
            auto q=Position(at);
            if (at>=500) BuildPositionQ(q.data(),0,2,1,0,BYTE((at-500)/75),BYTE((at-500)%75),
                0,BYTE((at+150)/75),BYTE(at%75));
            return q;
        };
        source(1000,[&](DWORD at,PW& pw){BurnFidelity::Overlay(pw,clock(at));});
        for (int shift : {-3,3}) {
            begin();
            const DWORD first=shift<0 ? 500 : 497;
            scripted=[=](DWORD at,unsigned) {
                return clock(at>=first && at<first+3 ? DWORD(int(at)+shift) : at);
            };
            scan();
            check(!ok && r.displacedQ==3 && r.displacements.size()==1 &&
                r.displacements[0].frames==shift && r.displacements[0].sourceMatches==3 &&
                r.qMatches==997 && r.unresolved==3 && logged("Track mismatches: 3 / 3") && !r.verified,
                shift<0 ? "backward displacement validates against the preceding track without moving Q" :
                    "forward displacement validates against the following track without moving Q");
        }
        sample.tracks.back().session=2;
        scan(true,false);
        check(!r.displacedQ && r.unresolved==3,"displacement cannot borrow a clock from a different session");
        sample.tracks.back().session=sample.tracks.front().session;
        // Both images have internally consistent clocks, but the reference
        // begins track 2 one sector earlier. Neither side has a bad packet.
        begin();
        scripted=[&](DWORD at,unsigned){return clock(at);};
        source(1000,[](DWORD at,PW& pw) {
            if (at<499) return;
            Packet q{};
            BuildPositionQ(q.data(),0,2,1,0,BYTE((at-499)/75),BYTE((at-499)%75),
                0,BYTE((at+150)/75),BYTE(at%75));
            BurnFidelity::Overlay(pw,q);
        });
        scan();
        check(ok && !r.sourceLayoutErrors && !r.invalidSourceQDifferences && r.confirmedQDifferences==501 &&
            has("Replacement disc recommended") && logged("Replacement disc recommended") &&
            r.confirmedLayoutDifferences==501 && r.validatedQMatches==499 && r.ValidatedQ()==1000 &&
            field("Source SUB integrity","NO Q PACKET ERRORS DETECTED") &&
            field("  Of these, layout","501 (track, index or relative time)") &&
            logged("LBA 499 | confirmed track, index or relative time difference") &&
            !has("suspect source packets"),"a one-frame track start change is a repeatable layout difference");
        const auto panel=playerPanel();
        check(panel.find("Track 2 - track start differs (1 frame later than reference) at LBA 499-999 (501 positions)")!=panel.npos &&
            r.starts.Tracks()==std::vector<int>{2},"group 501 Q differences as one track shift");
        check(panel.find("Track seeking risk    HIGH")!=panel.npos &&
            panel.find("NOT TESTED BY THIS CHECK")!=panel.npos &&
            panel.find("Write disc (3) > original CUE")!=panel.npos &&
            panel.find("Copy disc (1)")==panel.npos && panel.find("_Playback.cue")==panel.npos,
            "a confirmed timing mismatch calls for the verified original image even with internally valid track starts");
        sample.tracks=originalTracks;
    }

    // Reproduce the 200-sector burst in a 338-frame pause. Include a
    // catalog packet crossing a second and two damaged CRCs within the run.
    {
        const auto originalTracks=sample.tracks;
        auto next=sample.tracks.front();
        next.trackNumber=2;
        next.pregapLBA=500;
        next.startLBA=838;
        next.qIndexes=QTrackIndexes{500,838};
        sample.tracks.front().endLBA=499;
        sample.tracks.push_back(next);
        auto clock=[](DWORD at) {
            auto q=Position(at);
            if (at==597) EncodeMCN(q.data(),"0075677229726",BYTE(at%75));
            else if (at>=500) {
                const DWORD relative=at<838 ? 837-at : at-838;
                BuildPositionQ(q.data(),0,2,at<838 ? 0 : 1,0,BYTE(relative/75),BYTE(relative%75),
                    0,BYTE((at+150)/75),BYTE(at%75));
            }
            return q;
        };
        auto pause=[](DWORD at,PW& pw) {
            if (at>=500 && at<838) for (auto& b:pw) b|=0x80;
        };
        source(1000,[&](DWORD at,PW& pw) {
            BurnFidelity::Overlay(pw,clock(at));
            pause(at,pw);
            if (at==710) pw[95]^=0x40; // Source CRC fault overlaps the displaced region.
        });
        const auto snapshot=bytes();
        begin();
        scripted=[&](DWORD at,unsigned n) {
            if (at<553 || at>752 || n>2) return clock(at);
            auto q=clock(at-3);
            if (at==621 || at==663) q[11]^=1;
            return q;
        };
        mutatePW=[&](DWORD at,unsigned,PW& pw){pause(at,pw);};
        scan();
        check(ok && r.totalSampled==1000 && r.affected==200 && r.invalidQCrc==2 && r.timingErrors==198 &&
            r.recovered==200 && !r.unresolved && r.pChannelCorrect==1000 && !logged("Aborted after") &&
            logged("Peak error burst: 200 sectors starting at LBA 553"),
            "198 displaced pregap clocks and two CRC faults reach recovery and the end of the disc");
        check(r.displacedQ==198 && r.displacements.size()==3 && r.displacements[0].first==553 &&
            r.displacements[0].last==620 && r.displacements[0].frames==-3 &&
            r.displacements[0].sourceMatches==68 && logged("Q matches source at reported LBA: 68 / 68") &&
            r.qMatches==800 && !r.verified &&
            logged("MISMATCH") && bytes()==snapshot,
            "neighboring Q reads identify -3 frames without realigning the original SUB comparison");
        check(r.sourceOnlyBadCrc==1 && r.readOnlyBadCrc==2 && r.bothValidCrc==197 && !r.bothBadCrc &&
            r.displacements.size()==3 && r.displacements.back().sourceMatches==88,
            "a displaced read can also have a bad source CRC at its requested LBA");
        auto outlier=[&](DWORD at) {
            auto q=clock(at);
            if (at==500) {
                q[5]=BinToBcd(38); // 4:38 rather than the prevailing 4:37.
                SubchannelFillCRC(q.data());
            }
            return q;
        };
        for (bool onSource:{true,false}) {
            begin();
            source(1000,[&](DWORD at,PW& pw) {
                BurnFidelity::Overlay(pw,onSource ? outlier(at) : clock(at));
                pause(at,pw);
            });
            scripted=[&](DWORD at,unsigned){return onSource ? clock(at) : outlier(at);};
            mutatePW=[&](DWORD at,unsigned,PW& pw){pause(at,pw);};
            scan();
            check(!r.confirmedQDifferences && r.validatedQMatches==999 && (onSource ?
                ok && r.sourceLayoutErrors==1 && r.invalidSourceQDifferences==1 &&
                field("SUB timing/layout errors","1 (entire file)") :
                !ok && !r.sourceLayoutErrors && r.timingErrors==1 && r.unresolved==1 &&
                r.ValidatedQ()==999 && attempts[500]==6),
                onSource ? "one early source countdown outlier cannot invalidate the rest of the gap" :
                    "the drive countdown convention also comes from the gap, not the first packet");
        }
        sample.tracks=originalTracks;
    }
    begin();
    scripted=[](DWORD at,unsigned) {return Position(at>=100 && at<315 ? at+2 : at);};
    scan(true,false);
    check(!ok && r.totalSampled==1000 && r.displacedQ==215 && r.displacements.size()==1 &&
        r.unresolved==215 && r.validatedPW==785 && attempts[120]==5 && logged("+2 frames") &&
        !logged("Q matches source") && !logged("Aborted after") && !r.verified,
        "persistent forward displacement without a SUB remains unresolved after all four passes");
    begin();
    scripted=[](DWORD at,unsigned) {
        if (at>=100 && at<110) return Position(at+(at%2 ? 2 : 1));
        if (at>=120 && at<130) {
            Packet q{};
            EncodeMCN(q.data(),"0075677229726",BYTE((at-3)%75));
            return q;
        }
        return Position(at);
    };
    scan(true,false);
    check(!ok && !r.displacedQ && r.displacements.empty() && r.unresolved==20,
        "inconsistent neighboring clocks and metadata alone cannot establish a displacement");
    begin();
    scripted=[](DWORD at,unsigned) {return Position(at>=11 && at<=27 ? at+1 : at);};
    scan(false,false);
    check(!ok && r.timingErrors==4 && !r.displacedQ && !attempts.count(13),
        "a gap between quick windows separates two pairs of shifted reads");
    begin();
    scripted=[](DWORD at,unsigned n) {
        auto q=Position(at);
        if (at>=100 && at<=300 && n==1) q[11]^=1;
        return q;
    };
    scan(true,false);
    check(ok && r.totalSampled==1000 && r.invalidQCrc==201 && r.recovered==201 && !logged("Aborted after"),
        "more than 200 consecutive readable CRC failures can recover");
    begin();
    source(1000,[](DWORD at,PW& pw) {
        if (at==100 || at==102 || at==104) pw[95]^=0x40;
        if (at==103) BurnFidelity::Overlay(pw,Position(at+1));
    });
    scripted=[](DWORD at,unsigned n) {
        auto q=Position(at);
        if (n==1 && (at==101 || at==102 || at==104)) q[11]^=at==102 ? 2 : 1;
        return q;
    };
    scan();
    check(ok && r.compared==1000 && r.qMatches==996 && r.sourceOnlyBadCrc==1 && r.readOnlyBadCrc==1 &&
        r.bothBadCrc==1 && r.bothValidCrc==1 && r.identicalBadCrc==1 && r.recovered==3 &&
        !r.verified && logged("Q mismatches by CRC status: 4") && logged("included in matches): 1"),
        "CRC breakdown partitions original mismatches and counts identical bad packets separately");
    check(r.sourceCrcErrors==3 && r.exactMatches==996 && logged("Source SUB CRC errors: 3 (entire file)"),
        "source total includes identical bad packets and counts each invalid source once");
    check(r.sourceLayoutErrors==1 && r.invalidSourceQDifferences==4 && r.validatedQMatches==996 &&
        !r.confirmedQDifferences && field("Validated Q fidelity","99.6000% (996 / 1000)") &&
        field("Source SUB integrity","QUESTIONABLE") && field("Q diffs vs invalid SUB","4") &&
        logged("LBA 103 | validated Q differs from SUB with timing/layout conflict") &&
        has("All validated Q differences involved suspect source packets."),
        "bad source CRCs and CRC-valid misplaced source packets lower literal fidelity without accusing the burn");
    begin();
    source(1000,[](DWORD,PW& pw){pw[95]^=0x40;});
    scan();
    check(ok && !r.verified && r.invalidSourceQDifferences==1000 && !r.confirmedQDifferences &&
        field("Validated Q fidelity","0.0000% (0 / 1000)") && field("Confirmed differences","NOT ASSESSED") &&
        !has("Confirmed burn differences"),
        "a wholly invalid source has measurable literal fidelity but no trustworthy burn comparison");
    source(1000);
    begin();
    scripted=[](DWORD at,unsigned)->std::optional<Packet> {
        if (at>=100 && at!=299) return {};
        auto q=Position(at);
        if (at==299) q[11]^=1;
        return q;
    };
    mutatePW=[](DWORD at,unsigned,PW& pw) {
        if (at==12) {pw[0]|=9;pw[1]|=6;}
        if (at==299) pw[2]|=1;
    };
    scan();
    check(!ok && r.totalSampled==500 && r.readFailures==399 && r.validatedPW==100 &&
        r.pChannelCorrect==100 && r.rwDataPresent==1 && r.cdgPacketsFound==1 && !r.verified &&
        logged("200 consecutive failed or empty raw P-W reads") && logged("Partial content assessment: 100 / 1000") &&
        logged("INCOMPLETE - MISMATCH"),"a readable CRC fault resets the I/O streak and partial content excludes it");
    check(has("Initial P-W read stopped") && !has("Q recovery in progress") &&
        logged("Original SUB comparison: 2 / 101 sectors differ") && logged("P 0 | Q 1 | R-W 2"),
        "count a sector with overlapping Q and R-W differences only once among readable first reads");
    check(r.execution==Execution::Aborted && outcome()==1 && has("ABORTED after consecutive") &&
        field("Sector coverage (full)","101 / 1000 (10.10%)") && field("Original SUB match","98.0198% (99 / 101)") &&
        field("Exact copy verified","NO") && !has("CANCELLED") && logSummaryMatches([](const auto& s) {
        return s.find("Scan execution: ABORTED")!=s.npos && s.find("CANCELLED")==s.npos &&
            s.find("Recovery passes: not started")!=s.npos && s.find("101 / 1000 planned sectors readable (10.10%)")!=s.npos &&
            s.find("Exact P-W sector matches: 99 / 101 (98.0198%")!=s.npos;
    }),"a read failure abort reports comparison and planned coverage with separate denominators");
    begin();
    mutatePW=[](DWORD,unsigned,PW& pw){pw.fill(0);};
    scan();
    check(!ok && r.emptySubchannel==200 && !r.readFailures && !r.validatedPW && !r.compared &&
        logged("not assessed") && !logged("0 / 0 Q-validated"),"empty P-W responses cannot establish content or coverage");
    check(field("Original SUB match","NO READABLE FIRST READS") && field("Subchannels present","UNCONFIRMED") &&
        field("Validated Q fidelity","NO VALIDATED Q") && field("Validated Q coverage","0.00% (0 / 1000)") &&
        field("Confirmed differences","NOT ASSESSED") &&
        field("R-W content detected","UNCONFIRMED") && !has("0 / 0") && logSummaryMatches([](const auto& s) {
        return s.find("Exact P-W sector matches: no readable first reads")!=s.npos &&
            s.find("FINAL VERDICT: SUBCHANNEL CONTENT UNCONFIRMED")!=s.npos && s.find("0 / 0")==s.npos;
    }),"empty coverage does not produce a percentage for an empty SUB comparison");
    begin();
    mutatePW=[](DWORD at,unsigned,PW& pw) {
        if (at==15 || at==111) pw[0]|=1;
        if (at==111) g_interrupt.SetInterrupted(true);
    };
    scan();
    check(!ok && r.totalSampled==112 && r.validatedPW==112 && r.rwDataPresent==1 && r.unstableRW==1 &&
        r.unstableP==1 && logged("Partial content assessment") && !r.verified,
        "cancellation keeps earlier repeated R-W but cannot confirm an interrupted repeat");
    check(r.execution==Execution::Cancelled && outcome()==2 && !r.recoveryPasses &&
        logged("Scan execution: CANCELLED") && logged("Recovery passes: not started") && !logged("Scan execution: COMPLETED"),
        "Stop during the first pass preserves cancellation before recovery begins");

    // A matched pair can be CRC-valid and at the right LBA but still
    // identify the wrong track, elapsed clock or index. Later speeds win.
    for (int scenario=0;scenario<3;++scenario) {
        begin();
        scripted=[=](DWORD at,unsigned n) {
            auto q=Position(at);
            if (at==100 && n<=3) {
                if (scenario==0) q[1]=2;
                if (scenario==1) q[5]=0x26;
                if (scenario==2) q[2]=0x99;
                SubchannelFillCRC(q.data());
            }
            return q;
        };
        scan();
        check(ok && r.totalSampled==1000 && r.affected==1 && r.recovered==1 &&
            !r.unresolved && attempts[100]==5 && r.qMatches==999 && logged("MISMATCH"),
            scenario==0 ? "wrong-track pair cannot end the search for a valid later pair" :
            scenario==1 ? "wrong elapsed time cannot end the search for a valid later pair" :
            "an isolated higher index cannot advance the clock or win a retry pair");
    }
    begin();
    scripted=[](DWORD at,unsigned) {return Position(at,at==100 ? 99 : 1);};
    scan(true,false);
    check(!ok && r.totalSampled==1000 && r.affected==1 && r.unresolved==1 &&
        attempts[100]==5 && attempts[101]==1 && !logged("Aborted after") &&
        logged("Peak error burst: 1 sectors starting at LBA 100"),
        "one persistent INDEX 99 outlier never creates a 200-sector abort");
    begin();
    scripted=[](DWORD at,unsigned) {return Position(at,at>=100 ? 99 : 1);};
    scan(true,false);
    check(ok && r.validMsfTiming==1000 && !r.affected && logged("[OK] CLEAN"),
        "a sustained higher index is a legitimate transition");
    begin();
    scripted=[](DWORD at,unsigned n) {return Position(at==100 && n<3 ? 101 : at);};
    mutatePW=[](DWORD at,unsigned n,PW& pw) {
        if (at==100 && n<3) {
            for (auto& symbol:pw) symbol|=0x80;
            pw[0]|=9; pw[1]|=6;
        }
    };
    scan();
    check(ok && r.recovered==1 && r.pChannelCorrect==1000 && !r.rwDataPresent &&
        !r.cdgPacketsFound && r.pMatches==999 && r.rwMatches==999 && r.qMatches==999 &&
        !r.verified && logged("MISMATCH"),
        "displaced repeat cannot confirm P or CD+G and its original mismatch remains visible");
    begin();
    scripted=[](DWORD at,unsigned n) {
        auto q=Position(at);
        if (at==100 && n==1) q[11]^=1;
        return q;
    };
    mutatePW=[](DWORD at,unsigned n,PW& pw) {
        if (at==100 && n>=2) {
            for (auto& symbol:pw) symbol|=0x80;
            pw[0]|=9; pw[1]|=6;
        }
    };
    scan();
    check(ok && r.recovered==1 && r.rwDataPresent==1 && r.cdgPacketsFound==1 &&
        r.pChannelCorrect==999 && r.pMatches==1000 && r.rwMatches==1000 &&
        r.qMatches==999 && !r.verified && logged("R-W content: DETECTED") &&
        logged("CD+G graphics: STRUCTURE DETECTED (parity not tested)"),
        "corrected Q pair contributes P and R-W while fidelity uses the first raw read");
    begin();
    scripted=[](DWORD at,unsigned n) {
        auto q=Position(at);
        if (at==100 && n==1) q[11]^=1;
        return q;
    };
    mutatePW=[](DWORD at,unsigned n,PW& pw) {
        if (at==100 && n==3) pw[33]|=0x81;
    };
    scan(true,false);
    check(!ok && r.recovered==1 && r.unstableP==1 && r.unstableRW==1 && !r.rwDataPresent &&
        !logged("No R-W activity"),"conflicting P and R-W on matching Q retries remain unconfirmed");
    begin();
    scripted=[](DWORD at,unsigned) {
        auto q=Position(at);
        if (at==100) q[11]^=3;
        return q;
    };
    mutatePW=[](DWORD at,unsigned,PW& pw) {
        if (at==100) pw[8]|=1;
    };
    scan();
    check(ok && r.multiBit==1 && r.rwDataPresent==1 && r.qMatches==999 &&
        r.rwMatches==999 && !r.verified,"CRC-only inference uses repeated original payloads for R-W");
    auto metadata=[](DWORD at) {
        Packet q{};
        EncodeMCN(q.data(),"0075677229726",BYTE(at%75));
        return q;
    };
    for (bool onSource:{true,false}) {
        begin();
        auto code=[&](DWORD at,bool bad) {
            if (at!=100 && at!=101) return Position(at);
            auto q=metadata(at);
            if (at==101) EncodeISRC(q.data(),"USABC1200001",BYTE(at%75));
            if (bad) {q[0]|=0x40;SubchannelFillCRC(q.data());}
            return q;
        };
        source(1000,[&](DWORD at,PW& pw) {BurnFidelity::Overlay(pw,code(at,onSource));});
        scripted=[&](DWORD at,unsigned){return code(at,!onSource);};
        scan();
        check(!r.confirmedQDifferences && r.validatedQMatches==998 && !r.sourceCrcErrors &&
            (onSource ? ok && r.metadata==2 && r.sourceLayoutErrors==2 && r.invalidSourceQDifferences==2 :
            !ok && !r.metadata && !r.sourceLayoutErrors && r.unresolved==2 && r.ValidatedQ()==998 &&
            logged("Invalid Q format or control: 2 / 2")),
            onSource ? "MCN and ISRC packets with data control cannot serve as valid audio references" :
                "repeated MCN and ISRC reads flagged as data fail audio validation");
    }
    for (bool onSource:{true,false}) {
        begin();
        source(1000,[&](DWORD at,PW& pw) {if (onSource) BurnFidelity::Overlay(pw,metadata(at));});
        scripted=[&](DWORD at,unsigned){return onSource ? Position(at) : metadata(at);};
        scan();
        check(!r.ValidatedQ() && r.timingExcludedQ==1000 && r.compared==1000 &&
            !r.confirmedQDifferences && field("Validated Q coverage","0.00% (0 / 1000)") &&
            field("Confirmed differences","NOT ASSESSED") && logged("Excluded for timing") &&
            (onSource ? r.sourceTracksMissingPositions==1 && field("Source SUB integrity","INSUFFICIENT TIMING") :
                r.tracksMissingPositions==1 && !r.sourceTracksMissingPositions),
            onSource ? "an MCN-only SUB cannot establish a comparison clock" :
                "MCN-only drive reads cannot establish full validated coverage");
    }
    begin();
    scripted=[&](DWORD at,unsigned){return metadata(at);};
    source(1000,[&](DWORD at,PW& pw){BurnFidelity::Overlay(pw,metadata(at));});
    scan();
    check(!ok && !r.verified && !r.validMsfTiming && r.metadata==1000 &&
        r.tracksMissingPositions==1 && r.qMatches==1000 && logged("INCOMPLETE") &&
        !logged("[OK] CLEAN") && logged("UNCONFIRMED"),
        "an exact source match with only MCN metadata cannot verify Q timing");
    check(!r.readFailures && !r.affected && r.exactMatches==1000 &&
        field("  Tracks missing timing","1") && field("Exact copy verified","NO") &&
        has("Too few Q positions to confirm track timing.") && !has("read errors"),
        "matching metadata alone fails verification for insufficient timing evidence");
    scan(false);
    check(!ok && r.tracksMissingPositions==1 && !logged("SAMPLED MATCH") && !logged("CLEAN"),
        "quick scans also require program clocks");
    begin();
    auto extra=sample.tracks.front();
    extra.trackNumber=2;
    extra.startLBA=extra.pregapLBA=500;
    sample.tracks.front().endLBA=499;
    sample.tracks.push_back(extra);
    scripted=[&](DWORD at,unsigned) {
        if (at<500) return Position(at);
        if (at!=500) return metadata(at);
        Packet q{};
        BuildPositionQ(q.data(),0,2,1,0,0,0,0,8,50);
        return q;
    };
    scan(true,false);
    check(!ok && r.validMsfTiming==501 && r.tracksMissingPositions==1 &&
        logged("Track 2 has insufficient") && !logged("[OK] CLEAN"),
        "a well-covered track cannot supply a different track's missing second clock");
    source(1000,[&](DWORD at,PW& pw){BurnFidelity::Overlay(pw,*scripted(at,1));});
    begin();
    scripted=[&](DWORD at,unsigned){
        if (at<500) return at==100 ? controlChange(at) : Position(at);
        Packet q{};
        BuildPositionQ(q.data(),0,2,1,0,BYTE((at-500)/75),BYTE((at-500)%75),
            0,BYTE((at+150)/75),BYTE(at%75));
        return q;
    };
    scan();
    check(r.ValidatedQ()==500 && r.sourceTracksMissingPositions==1 && r.confirmedQDifferences==1 &&
        r.validatedQMatches==499 && field("Validated Q coverage","50.00% (500 / 1000)") &&
        logged("Source track 2 has insufficient"),"one missing source track clock leaves other tracks comparable");
    sample.tracks.pop_back();
    sample.tracks.front().endLBA=999;
    source(1000);
    sample.tracks.front().endLBA=69;
    sample.leadOutLBA=70;
    source(70);
    const auto original=bytes();
    begin();
    mutatePW=[](DWORD,unsigned,PW& pw) { for (auto& symbol:pw) symbol|=0x80; };
    scan(true,false);
    check(ok && !r.affected && !r.unstableP && r.validatedPW==70 && !r.pChannelCorrect &&
        has("Further testing recommended") && logged("Further testing recommended") &&
        has("P-channel pause state") && !has("Replacement disc recommended") &&
        field("Incorrect P states","70") && !has("Unconfirmed P repeats") &&
        logged("Incorrect P states: 70") && outcome()==MenuOutcome::CompletedWithWarnings,
        "incorrect pause states are visible even without a reference SUB");
    begin();
    mutatePW=[](DWORD at,unsigned n,PW& pw) {
        if (at==17 || (at==18 && n==2)) pw[0]|=0x80;
    };
    scan(true,false);
    check(!ok && r.pChannelCorrect==68 && field("Incorrect P states","1") &&
        field("Unconfirmed P repeats","1"),"unstable P repeats never count as incorrect P states");

    begin();
    scripted=[](DWORD at,unsigned n)->std::optional<Packet> {
        if (n==1) return {};
        return Position(at);
    };
    mutatePW=[](DWORD,unsigned,PW& pw){pw[0]|=1;};
    scan();
    check(!ok && r.execution==Execution::Completed && r.readFailures==70 && r.recovered==70 &&
        field("Validated Q fidelity","100.0000% (70 / 70)") && field("Validated Q coverage","100.00% (70 / 70)") &&
        !r.restoredQMatches && !r.confirmedQDifferences &&
        r.formattedQVerified && !r.compared && !r.verified && outcome()==MenuOutcome::CompletedWithWarnings &&
        field("Scan status","COMPLETED WITH UNRESOLVED CHECKS") && field("Sector coverage (full)","0 / 70 (0.00%)") &&
        field("Raw P-W source","REREADS ONLY") && field("R-W content detected","YES") &&
        field("  Recovered by rereads","70") && field("Original SUB match","NO READABLE FIRST READS") &&
        field("Exact copy verified","NO") && !has("raw P-W unavailable") && !has("FAILED - no readable") &&
        logged("Scan execution: COMPLETED WITH UNRESOLVED CHECKS"),
        "raw rereads can establish content without providing any original SUB comparison coverage");
    begin();
    scripted=[](DWORD,unsigned)->std::optional<Packet>{return {};};
    scan();
    check(!ok && !r.validatedPW && r.formattedQVerified && outcome()==1 &&
        field("Scan status","FAILED - no readable raw P-W sectors") &&
        field("Subchannels present","UNCONFIRMED") && !has("REREADS ONLY"),
        "formatted timing alone never counts as recovered raw subchannel content");

    begin();
    scripted=[](DWORD at,unsigned) {
        if (at==39) g_interrupt.SetInterrupted(true);
        return Position(at);
    };
    scan();
    check(!ok && outcome()==2 && !r.readFailures && r.compared==40 && r.exactMatches==40 &&
        field("Scan status","CANCELLED by user") && field("Sectors not attempted","30") &&
        field("Original SUB match","100.0000% (40 / 40)") && field("Exact copy verified","NO") &&
        has("Verification was cancelled. All compared sectors matched.") &&
        !has("Only the readable sectors") && logged("Sectors not attempted: 30"),
        "cancellation after 40 matches leaves 30 unattempted sectors without suggesting failed reads");

    begin();
    scripted=[](DWORD at,unsigned n){
        auto q=Position(at);
        if (at==12 || (at==27 && n==1)) q[11]^=1;
        if (at==40 || at==69) q[11]^=3;
        return q;
    };
    scan();
    check(ok && r.invalidQCrc==4 && r.recovered==1 && r.singleBit==1 && r.multiBit==2 &&
        r.unresolved==0 && !r.verified && r.qMatches==66 && r.pMatches==70 && r.rwMatches==70 &&
        logged("RECOVERABLE") && logged("MISMATCH") && tocReads==1,
        "rereads and inferred CRCs never overwrite original Q differences, including the last sector");
    check(logSummaryMatches([](const auto& s) {
        return s.find("67 / 70 attempted sectors had valid Q without CRC inference")!=s.npos &&
            s.find("Valid on first read: 66")!=s.npos && s.find("Recovered by matching rereads: 1")!=s.npos &&
            s.find("Inferred CRC repairs: 3 (1 single-bit, 2 multi-bit)")!=s.npos && s.find("Unresolved: 0")!=s.npos;
    }),"summary separates matching rereads from both kinds of inferred CRC repair");
    check(bytes()==original && sample.rawSectors==saved,"burn check leaves the supplied SUB and captured image unchanged");
    const auto& detail=logText;
    check(detail.find("LBA 40 | original SUB mismatch: Q")!=std::string::npos &&
        detail.find("LBA 40 original Q=")!=std::string::npos &&
        detail.find("LBA 40 result: multi-bit CRC reconstructable")!=std::string::npos &&
        detail.find("Q match: 66 / 70")!=std::string::npos,
        "per-LBA burn log separates original mismatches from analysis");
    begin();
    mutatePW=[](DWORD at,unsigned,PW& pw){
        if (at==7) pw[55]^=0x80;
        if (at==9) pw[3]^=1;
    };
    scan();
    check(ok && !r.verified && r.pMatches==69 && r.qMatches==70 && r.rwMatches==69 &&
        r.repeatedPDifferences==1 && r.repeatedRWDifferences==1 && !r.confirmedQDifferences &&
        field("  Other channels","P 1 | R-W 1") && has("Repeated differences were confined to P and R-W.") &&
        field("Validated Q fidelity","100.0000% (70 / 70)") &&
        r.pChannelCorrect==69 && r.rwDataPresent==1 && r.subchannelBurned && logged("MISMATCH"),
        "independent masks expose even a single repeated R-W bit and a P difference");
    check(playerPanel().find("Track seeking risk    MODERATE")!=std::string::npos,
        "a real P problem remains a timing warning alongside different R-W content");
    begin();
    mutatePW=[](DWORD at,unsigned,PW& pw){ if (at==9) pw[3]^=1; };
    scan();
    {
        const auto panel=playerPanel();
        check(ok && r.pMatches==70 && r.qMatches==70 && r.repeatedRWDifferences==1 &&
            has("Further testing recommended") && panel.find("Track seeking risk    LOW")!=panel.npos &&
            panel.find("CD+G")!=panel.npos && panel.find("Pre-gap Extraction 1")!=panel.npos &&
            panel.find("Pre-gap Extraction 4")==panel.npos && panel.find("Write disc (3)")==panel.npos,
            "R-W differences alone preserve graphics and do not suggest timing repairs");
    }
    begin();
    mutatePW=[](DWORD at,unsigned n,PW& pw){
        if (at==14 && n==2) pw[8]^=0x80;
        if (at==15 && n==2) pw[3]^=1;
    };
    scan();
    check(!ok && r.unstableP==1 && r.unstableRW==1 && !r.rwDataPresent &&
        !r.repeatedPDifferences && !r.repeatedRWDifferences &&
        !r.verified && r.compared==70 && logged("UNCONFIRMED") &&
        has("P and R-W repeats were not confirmed.") && !has("read errors prevent verification"),
        "contradictory P or R-W reads block a verified grade even with a matching first read");
    begin();
    mutatePW=[](DWORD at,unsigned n,PW& pw){
        if (at<10 || at>14) return;
        pw[24]|=9;
        if (at==10) return; // command alone
        pw[25]|=at==11 ? 63 : 6;
        pw[30]|=at==12 ? 18 : 3;
        pw[31]|=at==13 ? 50 : 4;
        if (at==14 && n==2) pw[32]^=1;
    };
    scan(true,false);
    check(!ok && r.rwDataPresent==4 && r.unstableRW==1 && !r.cdgPacketsFound && !r.referenceLoaded,
        "CD+G requires repeated symbols, a known instruction and in-range tile coordinates");
    begin();
    mutatePW=[](DWORD at,unsigned,PW& pw){
        if (at!=15) return;
        pw[72]|=9; pw[73]|=38; pw[78]|=17; pw[79]|=49;
        pw[0]|=9; pw[1]|=20; pw[5]|=6; // invalid scroll offset
    };
    scan(true,false);
    check(ok && r.rwDataPresent==1 && r.cdgPacketsFound==1 && !r.verified &&
        field("CD+G graphics","STRUCTURE ONLY (parity untested)") &&
        logged("structure detected") && logged("NOT COMPARED"),"aligned repeated CD+G tiles are identified without claiming parity verification");
    begin();
    scripted=[](DWORD at,unsigned){
        auto q=Position(at);
        if (at==8) EncodeMCN(q.data(),"0075677229726",BYTE(at));
        if (at==14) q[9]=0x15;
        if (at==19) q[5]=0x20;
        SubchannelFillCRC(q.data());
        return q;
    };
    scan();
    check(!ok && r.validQCrc==70 && r.metadata==1 && r.timingErrors==2 &&
        r.remainingTimingErrors==2 && r.unresolved==2 && !r.verified,
        "forward-moving but displaced absolute or elapsed clocks fail even with perfect CRCs");
    begin();
    scripted=[](DWORD at,unsigned)->std::optional<Packet>{
        if (at==30 && attempts.at(at)==1) return {};
        return Position(at);
    };
    scan();
    check(!ok && r.readFailures==1 && r.recovered==1 && r.compared==69 && !r.verified && logged("INCOMPLETE"),
        "Q recovery cannot fill a hole in P-W comparison coverage");
    check(r.execution==Execution::Completed && outcome()==MenuOutcome::CompletedWithWarnings &&
        field("Sector coverage (full)","69 / 70 (98.57%)") && field("Original SUB match","100.0000% (69 / 69)") &&
        field("Exact copy verified","NO") && has("Only the readable sectors could be compared. Those matched.") &&
        logged("69 / 70 planned sectors readable (98.57%)") && logged("Exact P-W sector matches: 69 / 69 (100.0000%") &&
        logged("EXACT COPY NOT VERIFIED"),"perfect matches among readable sectors cannot hide a missing first read");
    begin();
    scripted=[](DWORD at,unsigned)->std::optional<Packet> {
        if (at==30) return {};
        return Position(at);
    };
    scan();
    check(r.unresolved==1 && !r.remainingCrcErrors && !r.remainingTimingErrors &&
        logged("Other unresolved Q sectors (missing or disputed reads): 1") && !logged("CANCELLED"),
        "an unreadable sector contributes to neither CRC nor timing faults");
    begin();
    scripted=[](DWORD at,unsigned n)->std::optional<Packet> {
        if (at==5 && n==1) return {};
        auto q=Position(at);
        if (at==40) { q[0]^=0x20; SubchannelFillCRC(q.data()); }
        return q;
    };
    scan();
    check(!ok && !r.verified && r.qMatches==68 && r.invalidQCrc==0 && logged("INCOMPLETE - MISMATCH"),
        "partial coverage preserves known differences even for CRC-valid Q control changes");
    begin();
    scripted=[](DWORD at,unsigned n) {
        auto q=Position(at);
        if (at==34 && n!=2) q[11]^=1;
        return q;
    };
    scan();
    check(!ok && r.qCrcValidPercent>98 && r.unresolved==1 && !r.verified && logged("UNRESOLVED"),
        "a lone valid reread and over 98 percent valid CRCs cannot conceal an unresolved packet");
    begin();
    scripted=[](DWORD at,unsigned n){
        auto q=Position(at);
        if (at==15) {
            q[11]^=1;
            if (n==2) g_interrupt.SetInterrupted(true);
        }
        return q;
    };
    scan();
    check(!ok && !r.verified && !r.complete && r.validatedPW==69 && r.pChannelCorrect==69 &&
        logged("Partial content assessment: 69 / 70") && logged("INCOMPLETE") && !logged("RECOVERABLE"),
        "cancellation during Q rereads keeps clean initial content without a final match");
    begin();
    source(70,[](DWORD at,PW& pw){if (at==30) pw[0]|=0x80;});
    mutatePW=[](DWORD at,unsigned,PW& pw){if (at==30) pw[0]|=0x80;};
    scan();
    check(ok && r.verified && field("Exact copy verified","YES") && field("Incorrect P states","1") &&
        has("Further testing recommended") && logged("Further testing recommended") &&
        !has("Replacement disc recommended") &&
        outcome()==MenuOutcome::CompletedWithWarnings,
        "a pause state copied exactly from the SUB can still disagree with the expected layout");
    begin();
    source(70,[](DWORD at,PW& pw){if (at==30) pw[95]^=0x40;});
    scripted=[](DWORD at,unsigned) {
        auto q=Position(at);
        if (at==30) q[11]^=1;
        return q;
    };
    scan();
    check(ok && r.exactMatches==70 && r.identicalBadCrc==1 && !r.verified &&
        field("Validated Q coverage","98.57% (69 / 70)") && !r.confirmedQDifferences &&
        has("The SUB and readback share invalid Q checksums.") && !has("read errors prevent verification"),
        "an invalid checksum shared with the source is identified even when the original bytes match");
    begin();
    source(69);
    scan();
    check(!ok && !r.referenceLoaded && !r.verified && !rawReads && has("6720 bytes"),
        "short SUB rejected before drive reads");
    check(r.execution==Execution::NotStarted && outcome()==1 && !has("CANCELLED") && !has("Scan execution: COMPLETED"),
        "invalid SUB input fails before scanning without claiming cancellation");
    begin();
    source(71);
    scan();
    check(!ok && !r.referenceLoaded && !rawReads,"oversized SUB rejected before drive reads");
    begin();
    source(70);
    sample.leadOutLBA=71;
    scan();
    check(!ok && !r.referenceLoaded && !rawReads,"unmapped lead-out cannot be compared by guessing source offsets");
    sample.leadOutLBA=70;
    TrackInfo second=sample.tracks.front();
    sample.tracks.front().endLBA=9;
    second.trackNumber=2;
    second.startLBA=25;
    second.pregapLBA=10;
    second.qIndexes=QTrackIndexes{10,25};
    sample.tracks.push_back(second);
    begin();
    scripted=[](DWORD at,unsigned) {
        auto q=Position(at);
        if (at>=10) BuildPositionQ(q.data(),0,2,at<25 ? 0 : at<40 ? 1 : 99,0,0,
            BYTE(at<25 ? 25-at : at-25),0,2,BYTE(at));
        if (at==10 || at==24 || at==55) q[11]^=3;
        return q;
    };
    mutatePW=[](DWORD at,unsigned,PW& pw){
        if (at>=10 && at<25) for (auto& b:pw) b|=0x80;
    };
    scan(true,false);
    check(ok && r.pChannelCorrect==70 && r.multiBit==3 && !r.unresolved && !r.verified,
        "full burn scan shares pregap edge and INDEX 99 inference with the integrity scan");
    begin();
    scripted=[](DWORD at,unsigned n) {
        auto q=Position(at);
        if (at>=10) BuildPositionQ(q.data(),0,2,at<25 ? 0 : 1,0,0,
            BYTE(at==16 && n<=4 ? 8 : at<25 ? 25-at : at-25),0,2,BYTE(at));
        return q;
    };
    scan(true,false);
    check(ok && r.recovered==1 && !r.unresolved && attempts[16]==6 && !r.remainingTimingErrors,
        "a matching pair with the wrong countdown convention does not end pregap recovery");
    begin();
    sample.tracks[1].isAudio=false;
    scan();
    check(!ok && !r.referenceLoaded && !rawReads,"mixed data and audio cannot produce false whole-SUB verification");
    sample.tracks.resize(1);
    sample.tracks.front().endLBA=24999;
    sample.leadOutLBA=25000;
    begin();
    scripted=[](DWORD at,unsigned)->std::optional<Packet>{
        if (at==100) return {};
        return Position(at);
    };
    scan(true,false);
    check(!ok && r.unresolved==1 && field("Sector coverage (full)","24999 / 25000 (99.9960%)") &&
        field("Validated Q coverage","99.9960% (24999 / 25000)") && logged("99.9960%"),
        "a single missing sector on a long disc cannot round either coverage result up to 100 percent");
    Reset(Mode::Good);
    return failures;
}
}

int RunMenuBatchTests(const DiscInfo& disc, bool c2Only);

int RunMenuDiagnosticTests(const std::filesystem::path& folder) {
    logRoot=folder/L"menu17";
    int failures=0;
    auto check=[&](bool ok,const char* label) { std::cout << (ok ? "[PASS] " : "[FAIL] ") << label << '\n'; if(!ok) ++failures; };
    OpticalDrive drive;
    DiscInfo disc;
    TrackInfo track; track.trackNumber=1; track.startLBA=0; track.pregapLBA=0; track.endLBA=999; track.isAudio=true;
    disc.tracks.push_back(track); disc.leadOutLBA=1000;
    bool ok=false; std::string text;
    {
        const auto csv=folder/L"map test.csv", html=folder/L"map test.html";
        auto contents=[](const std::filesystem::path& path) {
            std::ifstream in(path);
            return std::string(std::istreambuf_iterator<char>(in),{});
        };
        auto sample=disc;
        auto run=[&] {text=Capture([&]{ok=drive.GenerateSurfaceMap(sample,csv.wstring(),8);});};
        auto released=[] {return trayDepth==0 && lockCalls==1 && unlockCalls==1;};
        Reset(Mode::Good);
        bool locked=true;
        surfaceRead=[&](DWORD,int&){locked &= trayDepth==1;return true;};
        run();
        check(ok && boundaryReads.size()==1000 && !geometryAddress &&
            contents(csv).starts_with(BuildInfo::Current().csv) &&
            contents(csv).find("All 1000 sectors")!=std::string::npos &&
            contents(html).find("\"velocity\":0,\"pitch\":0,\"tracks\":[[1,0,0,999]],\"runs\":[[1000,0]]")!=std::string::npos,
            "11: a clean disc produces a compact all-good radial map and the clean CSV summary");
        check(locked && released() && identityQueries==2,
            "11: the tray stays locked for every read and identity checks are bounded");
        using Cell=SurfaceMapPlot::Cell;
        auto hasCell=[](Cell state) {
            if (!consolePlot) return false;
            for (const auto& ring : consolePlot->cells)
                if (std::find(ring.begin(),ring.end(),state)!=ring.end()) return true;
            return false;
        };
        check(consolePlot && consolePlot->good==1000 && !hasCell(Cell::Weak) &&
            !hasCell(Cell::Bad) && consolePlot->gaps.empty() &&
            std::ranges::all_of(consolePlot->cells.front(),[](Cell c){return c==Cell::Good;}) &&
            consolePlot->cells.back()[0]==Cell::Empty,
            "11: the console fills the clean recorded band and leaves the unwritten area empty");
        Reset(Mode::Good);
        surfaceRead=[](DWORD at,int& n){n=at==400?2:at%200==0?1:0;return true;};
        surfaceTrace=[](DWORD at,C2ReadTrace& trace) {
            if (at%200) return;
            trace.Record({0x14,true,0,0,0,at==400?2:1});
            if (at==200) return; // genuine last bit
            trace.conflictingCounters=true;
            trace.counted=at==400;
            trace.unconfirmed=1;
            trace.recheck=at==600 ? C2ReadTrace::Recheck::DifferentAudio :
                at==800 ? C2ReadTrace::Recheck::Unavailable : C2ReadTrace::Recheck::SameAudio;
            trace.Record({0x12,at!=800,0,0,0,trace.counted});
        };
        run();
        const auto flagged=contents(csv);
        check(ok && consolePlot && consolePlot->good==995 && consolePlot->reviewOnly==3 &&
            consolePlot->weak==2 && hasCell(Cell::Review) && hasCell(Cell::Weak) &&
            text.find("Total C2 errors:  2")!=std::string::npos && text.find("Unconfirmed C2:    4")!=std::string::npos &&
            flagged.find("0,OK,REVIEW,1,MMC conflict - compact recheck,1,0")!=std::string::npos &&
            flagged.find("1,OK,LOW,1,MMC conflict - compact recheck,2,1")!=std::string::npos &&
            flagged.find("audio changed")!=std::string::npos && flagged.find("recheck unavailable")!=std::string::npos &&
            contents(html).find("[1,-3,1],[199,0],[1,1],[199,0],[1,1,1]")!=std::string::npos,
            "11: disputed-only sectors require review, mixed sectors keep confirmed bits in the map, CSV and total");
        sample.tracks.front().endLBA=2;
        TrackInfo data;data.trackNumber=2;data.isAudio=false;data.pregapLBA=data.startLBA=3;data.endLBA=5;
        TrackInfo final;final.trackNumber=3;final.pregapLBA=6;final.startLBA=7;final.endLBA=8;
        sample.tracks.push_back(data);sample.tracks.push_back(final);sample.leadOutLBA=10;
        Reset(Mode::Good);surfacePioneer=true;
        surfaceRead=[](DWORD at,int& c2){c2=at==6?13:at==1?1:at==7?999:0;return at!=7;};
        run();
        const auto view=contents(html), rows=contents(csv);
        check(consolePlot && consolePlot->good==3 && consolePlot->weak==2 &&
            consolePlot->bad==1 && consolePlot->skipped==4 && hasCell(Cell::Good) &&
            hasCell(Cell::Weak) && hasCell(Cell::Bad) && consolePlot->gaps.size()==2 &&
            std::abs(consolePlot->recordedMm-std::sqrt(625+1.25*1.55*10/(75*std::numbers::pi)))<1e-9,
            "11: console legend counts and colours distinguish C2, failed reads and data gaps");
        check(ok && boundaryReads==std::vector<DWORD>{0,1,2,6,7,8} && geometryAddress==8+150+0x6000 &&
            view.find("\"velocity\":1.25,\"pitch\":1.55,\"tracks\":[[1,0,0,2],[3,6,7,8]]")!=std::string::npos &&
            view.find("\"runs\":[[1,0],[1,1],[1,0],[3,-2],[1,13],[1,-1],[1,0],[1,-2]]")!=std::string::npos &&
            view.find("/*OPTISCAN_DATA*/")==std::string::npos && view.find("<canvas")!=std::string::npos,
            "11: the map keeps weak, failed, pregap and skipped sectors at their absolute addresses");
        check(rows.find("6,3,PREGAP,00:02:06,13,OK,MEDIUM")!=std::string::npos &&
            rows.find("7,3,AUDIO,00:02:07,0,FAIL,CRITICAL")!=std::string::npos &&
            text.find("Total C2 errors:  14")!=std::string::npos,
            "11: a failed read cannot contribute stale C2 errors to the map, log or total");
        Reset(Mode::Good);
        surfaceRead=[](DWORD at,int&){if(at==8)g_interrupt.SetInterrupted(true);return true;};
        run();
        check(!ok && !consolePlot && released() && contents(html)==view && contents(csv)==rows,
            "11: cancellation during the final read keeps both previous reports intact");
        auto unchanged=[&] {return !ok && !consolePlot && released() && contents(html)==view && contents(csv)==rows;};
        Reset(Mode::Good);
        sample.mediaIdentity=MediaIdentity{1,6};
        run();
        check(unchanged() && boundaryReads.empty() && !sample.mediaIdentity,
            "11: the scan rejects a disc changed since the TOC was read");
        Reset(Mode::Good);
        sample.mediaIdentity=surfaceMedia;
        surfaceRead=[](DWORD at,int&){if(at==8) ++surfaceMedia->changeCount;return true;};
        run();
        check(unchanged() && boundaryReads.size()==6 && !sample.mediaIdentity,
            "11: a change during the last successful read blocks publication of both reports");
        Reset(Mode::Good);
        lockAccepted=false;
        surfaceRead=[](DWORD at,int&){if(at==1) surfaceMedia.reset();return at!=1;};
        run();
        check(unchanged() && boundaryReads.size()==2 && identityQueries==2,
            "11: losing the media counter on a failed read stops scanning even if tray locking was rejected");
        Reset(Mode::Good);
        surfaceMedia.reset();signalChange=true;
        run();
        check(unchanged() && boundaryReads.size()==1,
            "11: a medium-change response invalidates a successful retry even without a media counter");
        Reset(Mode::Good);
        surfaceMedia.reset();
        surfaceRead=[](DWORD at,int&){if(at==8) trayReady=false;return true;};
        run();
        check(unchanged() && boundaryReads.size()==6,
            "11: an empty tray at completion preserves prior reports on a counterless drive");
        Reset(Mode::Good);surfaceC2=false;
        run();
        check(!ok && !consolePlot && boundaryReads.empty() && contents(html)==view && contents(csv)==rows,
            "11: a drive without C2 cannot overwrite prior measurements with unmeasured green sectors");
        Reset(Mode::Good);
        const auto blocked=folder/L"blocked.html", original=folder/L"blocked.csv";
        std::filesystem::create_directory(blocked);
        std::ofstream(original)<<"Previous scan";
        Capture([&]{ok=drive.GenerateSurfaceMap(sample,original.wstring(),4);});
        check(!ok && !consolePlot && std::filesystem::is_directory(blocked) && contents(original)=="Previous scan",
            "11: a blocked HTML destination cannot leave a mismatched CSV from the new scan");
        Reset(Mode::Good);
        sample.tracks.back().pregapLBA=5;
        run();
        check(!ok && boundaryReads.empty() && contents(html)==view && contents(csv)==rows,
            "11: reject a pregap overlapping a data track before issuing any audio reads");
        Reset(Mode::Good);
        sample.tracks.back().pregapLBA=6;
        surfaceMedia.reset();
        surfaceRead=[](DWORD at,int&){return at!=7;};
        run();
        check(ok && released() && contents(html).find("[1,-1]")!=std::string::npos,
            "11: a ready counterless drive can still report a genuine bad sector");
        Reset(Mode::Good);
        // At nominal geometry the first revolution ends within sector 9.
        // Its tail overlaps the very first cells of the next revolution.
        surfaceRead=[](DWORD at,int& c2){c2=at==0?4:0;return at!=9;};
        Capture([&]{ok=drive.GenerateSurfaceMap(disc,L"",8);});
        check(ok && consolePlot && consolePlot->good==998 && consolePlot->weak==1 &&
            consolePlot->bad==1 && consolePlot->cells.front().front()==Cell::Bad &&
            consolePlot->cells.front().back()==Cell::Bad && consolePlot->cells.front()[8]==Cell::Weak &&
            consolePlot->cells.front()[40]==Cell::Good && boundaryReads.size()==1000,
            "11: the console map wraps at twelve and keeps failed then weak reads over later clean turns");

        // The same coarse display cell can contain hundreds of turns of
        // unscanned data and audio. Keep the gap and every measured result.
        std::vector<int> readings(300000, SurfaceMapPlot::unscanned);
        std::fill_n(readings.begin()+290000,10000,0);
        auto plot=[&] { consolePlot=std::make_shared<SurfaceMapPlot>(readings,0,0); };
        auto nearMm=[](double a,double b){return std::abs(a-b)<.001;};
        plot();
        check(consolePlot->good==10000 && consolePlot->skipped==290000 &&
            consolePlot->gaps.size()==1 && nearMm(consolePlot->gaps[0].startMm,25) &&
            nearMm(consolePlot->gaps[0].endMm,54.66381) && nearMm(consolePlot->recordedMm,55.40415) &&
            consolePlot->cells[129][0]==Cell::Good && consolePlot->cells[128][0]==Cell::Empty,
            "11: a short clean outer audio track remains visible after a large data track");
        std::fill(readings.begin(),readings.end(),SurfaceMapPlot::unscanned);
        std::fill_n(readings.begin()+142000,10000,0);
        plot();
        check(consolePlot->good==10000 && consolePlot->gaps.size()==2 &&
            nearMm(consolePlot->gaps[0].endMm,42.21516) && nearMm(consolePlot->gaps[1].startMm,43.16952) &&
            consolePlot->cells[75][0]==Cell::Good && consolePlot->cells[79][0]==Cell::Good,
            "11: clean audio between two data tracks retains both measured edges");
        std::fill(readings.begin(),readings.end(),0);
        std::fill_n(readings.begin()+150000,150,SurfaceMapPlot::unscanned);
        plot();
        check(consolePlot->good==299850 && consolePlot->skipped==150 && consolePlot->gaps.size()==1 &&
            nearMm(consolePlot->gaps[0].startMm,42.98034) && nearMm(consolePlot->gaps[0].endMm,42.99456) &&
            std::ranges::all_of(consolePlot->cells[78],[](Cell c){return c==Cell::Good;}),
            "11: a 150-sector gap keeps its own bounds without erasing a clean ring");
        readings[149999]=1;
        readings[150150]=SurfaceMapPlot::failed;
        plot();
        check(hasCell(Cell::Weak) && hasCell(Cell::Bad) && consolePlot->gaps.size()==1,
            "11: C2 and failed reads remain visible on either side of an unscanned gap");

        readings.assign(90000,0);
        readings[85000]=SurfaceMapPlot::failed;
        plot();
        check(nearMm(consolePlot->recordedMm,36.85629) &&
            std::ranges::find(consolePlot->cells[49],Cell::Bad)!=consolePlot->cells[49].end() &&
            consolePlot->cells[52][0]==Cell::Empty && consolePlot->cells.back()[0]==Cell::Empty,
            "11: LBA 85000 on a 20-minute disc falls in the HTML band at 36.3 mm with an unwritten rim");
        readings.assign(450000,0);
        readings.back()=SurfaceMapPlot::failed;
        plot();
        check(nearMm(consolePlot->recordedMm,58) &&
            std::ranges::find(consolePlot->cells.back(),Cell::Bad)!=consolePlot->cells.back().end(),
            "11: fitted pitch keeps the last sector of a long disc inside 58 mm");

        bool fits=true;
        for (UINT dpi : {96u,144u,192u})
            for (int height : {59,66,116,225,480,900})
                for (int width : {280,390,990}) {
                    const int mapRows=SurfaceMapView::Rows(width,height,21,dpi);
                    fits &= mapRows>=1 && mapRows*21<=height;
                }
        check(fits && SurfaceMapView::Rows(976,66,21,96)==3,
            "11: the whole disc fits in the 70-pixel console and resizes within the available rows");
        check(SurfaceMapView::Rows(1344,740,20,96)==37 &&
            SurfaceMapView::Rows(2400,1440,30,192)==48 &&
            SurfaceMapView::Rows(400,900,20,96)==24,
            "11: a large map fills the console vertically until the width limits the disc");
        Reset(Mode::Good);
    }
    verificationFixture=true;
    logRoot=folder/L"menu12";
    {
        using namespace MultiPass;
        Samples storage;
        auto vote=[&](std::initializer_list<int> values){
            Point p;
            p.r.totalPasses=int(values.size());
            int i=0;
            for (int v:values) {
                PCM data{}; data.back()=BYTE(v);
                p.Record(i++,data,v>=0,0,true,storage);
            }
            p.Evaluate();
            return p.r;
        };
        check(vote({1,2}).verdict==AudioVerdict::Unresolved &&
              vote({1,1,2,2}).verdict==AudioVerdict::Unresolved &&
              vote({1,1,2,3}).verdict==AudioVerdict::Unresolved &&
              vote({1,2,3}).verdict==AudioVerdict::Unresolved,
              "12: ties, pluralities and three different last bytes have no strict majority");
        check(vote({2,1,1}).verdict==AudioVerdict::Majority && vote({-1,1,1}).passesMatched==2 &&
              vote({1,1,-1,-1}).verdict==AudioVerdict::Unresolved &&
              vote({1,1,1,1,1,1,1,1,1,1}).allMatch,
              "12: one failed read keeps the original denominator and permits later agreement");
        Point collision;
        PCM a{},b{}; b.back()=1;
        collision.r.totalPasses=2;
        collision.Record(0,a,true,0,true,storage);
        collision.variants.front().hash=unsigned(HashBytes(b.data(),b.size()));
        collision.Record(1,b,true,0,true,storage);
        collision.Evaluate();
        check(collision.r.different && !collision.r.allMatch,"12: equal hash keys still require identical PCM");
        Point disputed;
        disputed.r.totalPasses=3;
        for (int i=0;i<3;++i) disputed.Record(i,a,true,1,true,storage);
        disputed.Evaluate();
        for (int i=3;i<6;++i) disputed.Record(i,b,true,0,true,storage);
        disputed.Confirm({8,12,16});
        check(disputed.r.allMatch && disputed.r.confirmationConflict && disputed.FollowUpAudioIssue(),
              "12: unanimous primary reads cannot hide a conflicting confirmation majority");
        Point failedConfirmation;
        failedConfirmation.r.totalPasses=3;
        for (int i=0;i<3;++i) failedConfirmation.Record(i,a,true,1,true,storage);
        failedConfirmation.Evaluate();
        for (int i=3;i<6;++i) failedConfirmation.Record(i,a,false,999,true,storage);
        failedConfirmation.Confirm({8,12,16});
        check(failedConfirmation.r.allMatch && failedConfirmation.r.confirmedFailure &&
            failedConfirmation.FollowUpAudioIssue() && failedConfirmation.reads[3].c2<0,
            "12: confirmation read failures survive primary agreement and discard invalid C2 buffers");
        auto splitFailure=[&](bool primaryFresh,bool confirmationFresh) {
            Point p;
            p.r.totalPasses=3;
            p.Record(0,a,true,0,true,storage);
            p.Record(1,a,false,0,primaryFresh,storage);
            p.Record(2,a,true,0,true,storage);
            p.Evaluate();
            p.Record(3,a,false,0,confirmationFresh,storage);
            for (int i=4;i<6;++i) p.Record(i,a,true,0,true,storage);
            p.extra=3;
            p.Confirm({8,12,16});
            return p;
        };
        auto weak=splitFailure(false,true);
        check(weak.r.failures==1 && !weak.r.confirmedFailure && !weak.r.recurring &&
              !splitFailure(true,false).r.confirmedFailure && splitFailure(true,true).r.confirmedFailure,
              "12: both failures must be independent across the primary and confirmation passes");
        Scan limitedScan(MultiPassMode::Quick,3,Extents(disc));
        limitedScan.data[0]=weak;
        limitedScan.unprepared=limitedScan.initial=limitedScan.q.planned=1;
        limitedScan.history.coverage=1000;
        ComprehensiveScanResult limitedGrade;
        std::ostringstream limitedText;
        Publish(limitedScan,disc,limitedGrade.verification,limitedGrade.multiPass,limitedText);
        limitedGrade.verification.started=true;
        ComprehensiveQuality::Finalize(limitedGrade);
        check(limitedGrade.verification.advice.action==DiscAdvice::Action::Test,
              "12: a single independent read failure recommends further testing");
        check(limitedGrade.overallRating=="INCOMPLETE" && limitedGrade.verification.warnings==1,
              "12: a failed cache eviction and one independent failure cannot force an F");

        PCM c{}; c.back()=2;
        auto noWinner=[&](const PCM& last) {
            Point p;
            p.r.totalPasses=3;
            p.Record(0,a,true,0,true,storage);
            p.Record(1,b,true,0,true,storage);
            p.Record(2,c,true,0,true,storage);
            p.Evaluate();
            p.Record(3,a,true,0,true,storage);
            p.Record(4,b,true,0,true,storage);
            p.Record(5,last,true,0,true,storage);
            p.extra=3;
            p.Confirm({8,12,16});
            return p;
        };
        auto split=noWinner(c);
        check(split.r.confirmationConflict && split.FollowUpAudioIssue() &&
              std::string(split.ConfirmationLabel())=="conflicting" &&
              std::string(noWinner(a).ConfirmationLabel())=="warning",
              "12: split confirmations cannot report consistent even without a primary winner");
        auto adviceFor = [&](const Point& p, bool c2) {
            Scan scan(MultiPassMode::Quick,3,Extents(disc));
            scan.c2=c2;
            scan.data[0]=p;
            scan.initial=scan.q.planned=scan.history.coverage=1;
            MultiPassSummary summary;
            std::vector<MultiPassResult> rows;
            std::ostringstream text;
            Publish(scan,disc,summary,rows,text);
            return summary.advice.action;
        };
        check(adviceFor(noWinner(a),false)==DiscAdvice::Action::Replace,
              "12: recurring disagreement survives a follow-up majority");
        auto c2Point=[&](bool fresh) {
            Point p;
            p.r.totalPasses=3;
            p.Record(0,a,true,1,true,storage);
            p.Record(1,a,true,1,fresh,storage);
            p.Record(2,a,true,0,true,storage);
            p.Evaluate();
            return p;
        };
        check(adviceFor(c2Point(false),true)==DiscAdvice::Action::Test &&
              adviceFor(c2Point(true),true)==DiscAdvice::Action::Replace,
              "12: C2 must recur on independent reads of the same sector");
        auto speedTest=[&](int middle) {
            Point p;
            p.r.totalPasses=3;
            for (int i=0;i<3;++i) p.Record(i,a,true,4,true,storage);
            p.Evaluate();
            for (int i=3;i<6;++i) p.Record(i,a,true,i==4 ? middle : 4,true,storage);
            p.Confirm({8,12,16});
            return p.r;
        };
        check(!speedTest(-1).speedDependent && speedTest(-1).recurring && speedTest(0).speedDependent,
              "12: missing C2 at one speed is distinct from a measured clean result");

        Scan audit(MultiPassMode::Quick,3,Extents(disc));
        audit.c2=true;
        audit.data[0]=disputed;
        audit.data[1]=failedConfirmation;
        audit.data[2]=split;
        for (auto& [at,p]:audit.data) { p.extra=3; p.r.lba=at; }
        audit.initial=audit.q.planned=3;
        audit.q.sites[0]=MultiPassQ::Missing;
        audit.q.sites[1]=MultiPassQ::Checked|MultiPassQ::Original;
        audit.q.sites[2]=MultiPassQ::Checked;
        audit.q.scanned=3; audit.q.missing=audit.q.affected=1;
        auto& h=audit.history;
        h.method="MultiPass Quick / 3 passes / READ-CD-C2";
        h.drive="fixture"; h.layout="test"; h.fingerprint="audio"; h.speeds="8/8"; h.coverage=1000;
        h.confirmation="8/8 12/12 16/16";
        MultiPassSummary result;
        std::ostringstream report;
        std::vector<MultiPassResult> published;
        Publish(audit,disc,result,published,report);
        check(result.advice.action==DiscAdvice::Action::Replace,
              "12: confirmed audio failure outranks uncertain Q evidence");
        const auto mixedEvidence=PlayerCompatibility::Assess({},10,true,result.advice);
        check(mixedEvidence.testAudio && mixedEvidence.testTiming && mixedEvidence.replace,
              "12: the player assessment retains both failed audio and incomplete Q coverage");
        check(result.unresolved==3 && result.confirmedFailures==1 && published[0].allMatch &&
              published[0].FinalVerdict()==AudioVerdict::Unresolved && published[1].Unresolved() &&
              report.str().find("Requested passes: identical 2")!=std::string::npos &&
              report.str().find("Track 1: 3 tested, 0 identical, 0 majority, 3 unresolved")!=std::string::npos &&
              report.str().find("inner: 3 tested, 0 identical, 0 majority, 3 unresolved")!=std::string::npos,
              "12: final track and region results include confirmation conflicts and confirmed failures");
        check((h.sites.at(0)&SampleFailure) && !(h.sites.at(0)&PrimaryUnresolved) &&
              (h.sites.at(1)&SampleFailure) && (h.sites.at(2)&PrimaryUnresolved) &&
              !(h.sites.at(0)&(QChecked|QError)) && (h.sites.at(1)&QError),
              "12: history distinguishes primary votes, final failures and unavailable raw Q");
        auto save=[&](const auto& file){return SaveMap(file,audit,disc,report.str());};
        std::filesystem::path path;
        std::string comparison;
        const auto historyDir=(folder/L"confirmation-history").wstring();
        const bool saved=SaveDiagnostic(historyDir,false,h,save,path,comparison);
        std::ifstream mapFile(path);
        const std::string mapText(std::istreambuf_iterator<char>(mapFile),{});
        mapFile.close();
        check(saved && mapText.find(",conflicting,unavailable,unresolved,0")!=std::string::npos &&
              mapText.find(",read failure,affected,unresolved,0")!=std::string::npos &&
              mapText.find(",conflicting,passed initial checks,unresolved,0")!=std::string::npos,
              "12: sector map saves the confirmation result and final audio status separately");
        History repeat=h;
        repeat.sites[0]|=QChecked;
        repeat.sites[1]&=~(QChecked|QError);
        check(SaveDiagnostic(historyDir,false,repeat,save,path,comparison) &&
              comparison.find("Unresolved audio: 3 -> 3")!=std::string::npos &&
              comparison.find("Confirmation failed reads: 1 -> 1")!=std::string::npos &&
              comparison.find("Confirmation audio differences: 2 -> 2")!=std::string::npos &&
              comparison.find("Raw Q anomalies: 0 -> 0 (1 shared LBAs)")!=std::string::npos,
              "12: reloaded history preserves confirmation evidence and compares only available Q packets");
        repeat.confirmation="other";
        check(CompareHistory(h,repeat).find("Confirmation audio differences:")==std::string::npos,
              "12: differing confirmation speeds cannot produce a confirmation trend");
        DiscInfo mixed=disc;
        auto second=track;
        second.trackNumber=3;second.pregapLBA=7000;second.startLBA=7150;second.endLBA=16000;
        mixed.tracks.push_back(second);mixed.leadOutLBA=16001;
        const auto ranges=Extents(mixed);
        const auto quick=Plan(mixed,ranges,MultiPassMode::Quick);
        auto hit=[&](DWORD at){return std::binary_search(quick.begin(),quick.end(),at);};
        check(quick.size()<1100 && hit(0) && hit(999) && hit(7000) && hit(7150) && hit(16000) &&
            !hit(1000) && !hit(6999) && Plan(mixed,ranges,MultiPassMode::Full).size()==10001,
            "12: sample both sides of track boundaries, cover known pregaps and skip non-audio gaps");
        mixed.tracks.back().pregapLBA=999;
        check(Extents(mixed).empty(),"12: reject overlapping tracks before any drive access");

        struct Transport {
            int speed=0;
            bool clamp=false,eviction=true,missingC2=false;
            unsigned blocks=0;
            std::map<DWORD,int> times;
            std::vector<DWORD> order;
            void SetSpeed(int x){speed=x;}
            bool GetActualSpeed(WORD& x,WORD&){x=WORD((clamp?8:speed)*CD_SPEED_1X);return true;}
            bool ReadSectorsAudioOnly(DWORD,DWORD,BYTE*){++blocks;return eviction;}
            bool ReadSectorAudioOnly(DWORD at,BYTE* buf) {
                order.push_back(at);
                ++times[at];
                buf[0]=BYTE(at);
                return true;
            }
            bool ReadSectorWithC2(DWORD at,BYTE* buf,BYTE*,int& c2) {
                if (missingC2 && at==2 && times[at]==0) { c2=999; return false; }
                ReadSectorAudioOnly(at,buf);
                if (missingC2) { c2=0; return true; }
                c2=at==2 || at==4 ? 3 : 0;
                if (at==6 && (times[at]==1 || speed==12)) buf[2351]^=1;
                return true;
            }
        };
        DiscInfo large=disc;
        large.tracks[0].endLBA=3999;large.leadOutLBA=4000;
        auto run=[&](Scan& scan,Transport& d) {
            return Measure(scan,d,large,8,{8*CD_SPEED_1X,12*CD_SPEED_1X,16*CD_SPEED_1X},
                []{return false;},[](int,int){});
        };
        Transport fullDrive;
        Scan full(MultiPassMode::Full,3,Extents(large));full.bufferKB=1;
        bool complete=run(full,fullDrive);
        bool sequential=fullDrive.order.size()==12000;
        for (size_t i=0;i<fullDrive.order.size();++i) sequential&=fullDrive.order[i]==i%4000;
        check(complete && sequential && !fullDrive.blocks && full.data.at(3999).r.allMatch &&
              !full.unprepared,"12: Full performs whole sequential passes, exact scratch comparisons and cache turnover");
        Transport adaptiveDrive;
        Scan adaptive(MultiPassMode::Adaptive,3,Extents(large));adaptive.bufferKB=1;adaptive.c2=true;
        check(run(adaptive,adaptiveDrive) && adaptive.data.at(4).r.expanded && adaptive.data.at(6).r.expanded &&
            adaptive.data.at(10).r.expanded && !adaptive.data.contains(11) &&
            adaptiveDrive.times[6]==6 && adaptive.data.at(2).r.allMatch && adaptive.data.at(2).r.recurring &&
            adaptive.data.at(6).r.speedDependent && adaptive.data.at(6).r.verdict==AudioVerdict::Majority,
            "12: adaptive expansion follows new faults, distinguishes C2 from PCM and checks different speeds");
        Transport fallback;
        fallback.missingC2=true;
        Scan gap(MultiPassMode::Adaptive,3,Extents(large));
        gap.bufferKB=1; gap.c2=true; gap.history.coverage=4000;
        check(run(gap,fallback) && gap.missingC2==1 && gap.data.at(2).r.missingC2==1 &&
              gap.data.at(2).reads[0].c2<0 && gap.data.at(2).r.allMatch && !gap.data.at(2).r.c2Reads &&
              gap.data.at(2).extra==3 && fallback.times[2]==6 && gap.data.at(4).r.expanded &&
              !gap.data.contains(5) && !gap.data.at(2).r.speedDependent,
              "12: failed C2 triggers local expansion and confirmation despite matching fallback audio");
        MultiPassSummary fallbackSummary;
        std::vector<MultiPassResult> fallbackRows;
        std::ostringstream fallbackText;
        Publish(gap,large,fallbackSummary,fallbackRows,fallbackText);
        check(!fallbackSummary.unresolved && fallbackSummary.warnings==1 &&
              fallbackText.str().find("C2 incomplete 1")!=std::string::npos &&
              !gap.history.comparable && full.data.at(2).extra==0 && full.missingC2==0,
              "12: unavailable C2 is reported locally without penalizing drives lacking C2 support");
        Transport sparse;
        sparse.clamp=true;
        Scan sampled(MultiPassMode::Quick,2,Extents(large));sampled.bufferKB=1;sampled.c2=true;
        check(run(sampled,sparse) && !sampled.data.contains(4) && sampled.data.at(2).r.confirmationLimited &&
            !sampled.data.at(2).r.recurring,
            "12: Quick keeps its grid and clamped readbacks cannot prove cross-speed recurrence");
        Transport cached;
        cached.eviction=false;
        Scan unavailable(MultiPassMode::Full,3,{{0,99}});unavailable.bufferKB=1;
        check(run(unavailable,cached) && unavailable.unprepared==200 &&
              unavailable.data.at(0).r.verdict==AudioVerdict::Unconfirmed && !unavailable.data.at(0).r.allMatch,
              "12: insufficient unrelated audio cannot turn cached agreement into perfect matches");
        Transport blocked;blocked.eviction=false;
        Scan failedEviction(MultiPassMode::Quick,2,{{0,499}});
        failedEviction.bufferKB=900;
        check(run(failedEviction,blocked) && blocked.blocks>0 && failedEviction.unprepared==500 &&
            !failedEviction.data.at(0).r.allMatch,
            "12: actual failed eviction commands cannot certify matching cached reads");
        Transport unknown;
        Scan unknownBuffer(MultiPassMode::Quick,2,Extents(large));
        check(run(unknownBuffer,unknown) && unknownBuffer.unprepared==unknownBuffer.initial &&
            !unknownBuffer.data.at(0).r.allMatch,"12: unknown capacity withholds independent votes");
        Scan aborted(MultiPassMode::Quick,3,Extents(large));
        Transport interrupted;
        check(!Measure(aborted,interrupted,large,8,{},[&]{return interrupted.order.size()==3;},[](int,int){}) &&
            interrupted.order.size()==3,"12: cancellation interrupts a pass immediately");
        MultiPassSummary summary;
        std::vector<MultiPassResult> rows;
        {
            // A regular file cannot be used as a directory, even by an administrator.
            const auto blockedOutput=folder/L"blocked-batch-output";
            { std::ofstream file(blockedOutput); file<<"test"; }
            const auto originalRoot=logRoot;
            const auto writable=folder/L"batch-output";
            std::filesystem::create_directories(writable);
            auto verify=[&](const std::filesystem::path& output) {
                Reset(Mode::Good);
                text=Capture([&]{ok=drive.RunMultiPassVerification(disc,rows,3,8,
                    MultiPassMode::Full,&summary,output.wstring());});
                return MenuOutcome::Diagnostic(ok,summary.saveFailed);
            };
            logRoot=writable;
            check(verify(blockedOutput)==MenuOutcome::CompletedWithWarnings && summary.complete &&
                  text.find("Could not save the multi-pass report")!=text.npos &&
                  text.find("Subchannel log:")!=text.npos,
                  "12: a failed multi-pass report warns even when the raw Q log saved");
            logRoot=blockedOutput;
            check(verify(writable)==MenuOutcome::CompletedWithWarnings && summary.complete &&
                  text.find("Could not save the complete subchannel")!=text.npos &&
                  text.find("Could not save the multi-pass report")==text.npos,
                  "12: a saved report cannot hide failure to save the raw Q log");
            bool logFailed=false;
            int errors=0;
            Reset(Mode::Good);
            text=Capture([&]{ok=drive.VerifySubchannelIntegrity(disc,errors,4,&logFailed);});
            check(MenuOutcome::Diagnostic(ok,logFailed)==MenuOutcome::CompletedWithWarnings && !errors &&
                  text.find("Could not save the complete subchannel")!=text.npos,
                  "17: a lost integrity log warns without inventing disc errors");
            SubchannelBurnResult burn;
            Reset(Mode::Good);
            logFailed=false;
            text=Capture([&]{ok=drive.VerifySubchannelBurnStatus(disc,burn,4,false,{},&logFailed);});
            check(ok && MenuOutcome::SubchannelBurn(burn,logFailed)==MenuOutcome::CompletedWithWarnings && burn.complete &&
                  text.find("=== Raw Q measurements")==text.npos &&
                  text.find("Could not save the complete subchannel")<text.find("SUBCHANNEL VERIFICATION RESULT") &&
                  text.find("SUBCHANNEL VERIFICATION RESULT")<text.find("FINAL ASSESSMENT") && text.find("FINAL ASSESSMENT")!=text.npos,
                  "18: a lost burn check log warns without changing coverage");
            Reset(Mode::BadQ);
            text=Capture([&]{ok=drive.VerifySubchannelIntegrity(disc,errors,4,&logFailed);});
            check(MenuOutcome::Diagnostic(ok,logFailed)==1 && logFailed,
                  "17: an incomplete scan takes precedence over a log failure");
            logRoot=originalRoot;
            Reset(Mode::Good);
            text=Capture([&]{ok=drive.VerifySubchannelIntegrity(disc,errors,4,&logFailed);});
            check(ok && !logFailed && verify(writable)==0,
                  "12/17: a later successful save clears previous output warnings");
        }
        Reset(Mode::Good);
        drive.GetDriveRef().SetSpeed(16);
        auto call=[&](int passes=3) {
            text=Capture([&]{ok=drive.RunMultiPassVerification(disc,rows,passes,8,MultiPassMode::Full,&summary,folder.wstring());});
        };
        call(1);
        check(!ok && rows.empty() && !summary.complete && !audioReads,"12: invalid pass count fails before reading");
        for(int operation: {10,15}) {
            Reset(Mode::Good);
            scripted=[](DWORD at,unsigned n) {
                auto q=Position(at);
                if (at<4 && n==1) q[11]^=3;
                return q;
            };
            auto testDisc=disc;
            testDisc.tracks[0].pregapStatus=PregapStatus::Verified;
            testDisc.pregapAdvice=DiscAdvice::Clean;
            int errors=0;
            bool clean=false, timing=false;
            auto diag=folder/L"playbackcheck";
            std::filesystem::create_directories(diag);
            text=Capture([&]{
                DiscAdvice::ConsoleSummary console;
                if (operation==10) ok=drive.RunMultiPassVerification(testDisc,rows,3,8,MultiPassMode::Full,&summary,diag.wstring());
                else ok=drive.VerifySubchannelIntegrity(testDisc,errors,4);
                if (console.Scan()) {clean=console.Scan()->clean; timing=console.Scan()->timingWarning;}
                if(console.Finish(ok,false,testDisc.pregapAdvice))
                    PlayerCompatibility::Print(PlayerCompatibility::Inspect(testDisc),operation,ok,console.Scan());
            });
            check(ok && clean && timing && text.find("Tracks to test        1")!=text.npos &&
                text.find("Q recovered by matching rereads at LBA 0-3")!=text.npos,
                "12/17: fully recovered Track 1 Q faults survive a verified prescan");
        }
        Reset(Mode::Good);
        scripted=[](DWORD at,unsigned n) {auto q=Position(at); if(at==27 && n==1) q[11]^=3; return q;};
        {
            DiscAdvice::ConsoleSummary console;
            int errors=0;
            text=Capture([&]{ok=drive.VerifySubchannelIntegrity(disc,errors,4);});
            check(ok && console.Scan() && console.Scan()->starts.items.empty(),
                "17: isolated body reread does not implicate a track start");
        }
        Reset(Mode::Good);
        scripted=[](DWORD at,unsigned n) {
            auto q=Position(at);
            if (at==40 || (at==27 && n==1)) q[11]^=3;
            return q;
        };
        const auto before=disc.rawSectors;
        text=Capture([&]{
            DiscAdvice::ConsoleSummary console;
            ok=drive.RunMultiPassVerification(disc,rows,3,8,MultiPassMode::Full,&summary,folder.wstring());
            std::cout<<"Finished verification\n";
            console.Finish(ok,false);
            PlayerCompatibility::Print(PlayerCompatibility::Inspect(disc),10,ok,console.Scan());
        });
        check(text.find("Finished verification\n\n=== Disc recommendation ===\nFurther testing recommended\n")!=text.npos &&
            text.find("Further testing recommended")==text.rfind("Further testing recommended") &&
            summary.report.find("=== Disc recommendation ===")==std::string::npos,
            "12: console recommendation follows verification output and stays separate from the saved report");
        check(ok && summary.complete && !summary.unresolved && rows.size()==1000 && rows[27].allMatch &&
            (rows[27].q&MultiPassQ::Reread) && (rows[40].q&MultiPassQ::Inferred) &&
            text.find("Q integrity: RECOVERABLE")!=std::string::npos && text.find("C2 activity: NOT MEASURED")!=std::string::npos &&
            summary.report.find("Further testing recommended")!=std::string::npos &&
            text.find("Replacement disc recommended")==std::string::npos &&
            summary.report.find("Track 1:")!=std::string::npos && summary.report.find("outer:")!=std::string::npos &&
            disc.rawSectors==before && drive.GetDriveRef().GetCurrentSpeed()==16*CD_SPEED_1X,
            "12: production Q recovery, inference, coverage and region reports leave audio and settings intact");
        check(text.find("CONSISTENT IN TESTED READS")!=text.npos &&
            text.find("Track seeking risk    MODERATE")!=text.npos && text.find("NOT TESTED BY THIS CHECK")==text.npos,
            "12: consistent audio remains visible when the multi-pass check recovers Q");
        Reset(Mode::NoRaw);
        call();
        check(ok && !summary.unresolved && rows[0].allMatch && text.find("Q integrity: INCOMPLETE")!=std::string::npos &&
            (rows[0].q&MultiPassQ::Missing) && !(rows[0].q&(MultiPassQ::Checked|MultiPassQ::Original)) &&
            text.find("Initially affected 0")!=std::string::npos &&
            text.find("Raw Q anomalies: no shared samples")!=std::string::npos,
            "12: unavailable raw Q cannot fail the audio vote or claim clean subchannels");
        const auto withoutQ=PlayerCompatibility::Assess({},10,ok,summary.advice);
        check(withoutQ.testTiming && !withoutQ.testAudio &&
            std::string_view(withoutQ.audio)=="CONSISTENT IN TESTED READS",
            "12: missing Q leaves verified read agreement visible");
        Reset(Mode::Good);
        call();
        check(ok && text.find("Baseline: MultiPass_")!=std::string::npos &&
              text.find("Raw Q anomalies: no shared samples")!=std::string::npos,
            "12: timestamped history reloads only a compatible multi-pass report");
        Reset(Mode::Good);
        scripted=[](DWORD at,unsigned n)->std::optional<Packet> {
            if (at==50 && n==1) return {};
            return Position(at);
        };
        call();
        check(ok && (rows[50].q&MultiPassQ::Missing) && (rows[50].q&MultiPassQ::Reread) &&
              !(rows[50].q&(MultiPassQ::Checked|MultiPassQ::Original)) &&
              text.find("Raw Q anomalies: 0 -> 0 (999 shared LBAs)")!=std::string::npos &&
              text.find("missing then recovered")!=std::string::npos,
              "12: a packet recovered after an absent initial read stays separate from measured Q anomalies");
        Reset(Mode::Good);
        unsigned calls=0;
        verifyRead=[&](DWORD at,BYTE* bytes) {
            std::memset(bytes,0x33,AUDIO_SECTOR_SIZE);
            if (at==333) return ++calls!=1;
            return at!=666;
        };
        call();
        check(ok && rows[333].passesMatched==2 && rows[333].failures==1 &&
            rows[333].verdict==AudioVerdict::Majority && rows[666].confirmedFailure &&
            summary.confirmedFailures==1 && summary.unresolved==1,
            "12: keep reading after an isolated failure and escalate a reproducible failure");
        verifyRead={};
        Reset(Mode::Good);
        call();
        History old=adaptive.history;
        old.method="MultiPass Adaptive / 3 passes / audio-only";
        old.drive="fake";old.layout="layout";old.fingerprint="id";old.speeds="8/8";old.comparable=true;old.coverage=4000;
        old.sites[4]=Sampled|Failure;old.sites[2]=Sampled|Different;
        History current=old;
        current.sites.erase(4);current.sites[2]=Sampled;current.sites[7]=Sampled|Failure;
        check(CompareHistory(old,current).find("0 new, 0 repeated, 1 no longer seen")!=std::string::npos,
            "12: differing adaptive coverage cannot invent a new or cleared defect");
        ComprehensiveScanResult composite;
        composite.rot.totalRereadTests=1000;
        composite.bler.hasC1Data=true;
        composite.bler.c2PointerDataRecorded=true;
        composite.bler.c1Samples={{0,75,1},{75,75,1},{150,75,1}};
        composite.bler.c1=ScanQuality::SummarizeC1(composite.bler.c1Samples,true);
        composite.verification=summary;
        composite.verification.unresolved=1;
        ComprehensiveQuality::Finalize(composite);
        check(composite.overallRating=="D","12: one unresolved multi-pass sector limits a comprehensive grade");
        composite.verification.limited=true;
        ComprehensiveQuality::Finalize(composite);
        check(composite.overallRating=="INCOMPLETE","12: limited repeat evidence prevents a complete grade");
        composite.verification.confirmedFailures=1;
        ComprehensiveQuality::Finalize(composite);
        check(composite.overallRating=="F","12: confirmed multi-pass failures override incomplete composite coverage");
        Reset(Mode::Good);
    }

    verificationFixture=false;
    logRoot=folder/L"menu17";
    AudioAnalysisResult audio;
    Reset(Mode::NoAudio);
    text=Capture([&]{ok=drive.AnalyzeAudioContent(disc,audio,4);});
    check(!ok && !audio.complete && audio.analyzedSectors==0 && audio.readFailures==audio.sampledSectors &&
        text.find("NOT MEASURED")!=std::string::npos && text.find("No digital clipping detected")==std::string::npos,
        "14: all failed reads remain unmeasured instead of clean audio");
    Reset(Mode::HalfAudio);
    text=Capture([&]{ok=drive.AnalyzeAudioContent(disc,audio,4);});
    check(!ok && audio.analyzedSectors==50 && audio.readFailures==50 && audio.silentSectors==50 &&
        text.find("50 (100.0%)")!=std::string::npos,
        "14: audio percentages use 50 readable samples, excluding 50 failed reads");
    Reset(Mode::Good);
    Capture([&]{ok=drive.AnalyzeAudioContent(disc,audio,4);});
    check(ok && audio.complete && audio.analyzedSectors==100 && audio.readFailures==0,
        "14: a reused result becomes complete only after fully readable sampling");
    failures+=RunAudioChecks(drive,disc);
    failures+=RunC2ValidationChecks(drive,folder);
    failures+=RunCopyChecks(drive,folder);
    failures+=RunRecoveryChecks(drive,folder);
    failures+=RunSpeedChecks(drive);
    {
        auto sample=disc;
        int status=1;
        auto run=[&] {
            text=Capture([&]{
                const auto result=drive.CheckLeadAreas(sample,4);
                status=MenuOutcome::Finish(MenuOutcome::LeadArea(result),true,g_interrupt.IsInterrupted());
            });
            ok=MenuOutcome::Completed(status);
        };
        auto warned=[&] {
            return ok && status==MenuOutcome::CompletedWithWarnings &&
                text.find("COMPLETED WITH WARNINGS")!=std::string::npos &&
                text.find("INCOMPLETE")==std::string::npos && text.find("[FAIL]")==std::string::npos;
        };
        auto clean=[&] {return text.find("No C2 activity")!=std::string::npos;};
        // Match the cells independently of padding in other columns.
        auto row=[&](const std::string& expected) {
            std::istringstream lines(text);
            for(std::string line;std::getline(lines,line);) {
                std::istringstream cells(line);
                std::string joined;
                for(std::string word;cells>>word;) {
                    if(!joined.empty()) joined+=' ';
                    joined+=word;
                }
                if(joined==expected) return true;
            }
            return false;
        };
        auto noReport=[&] {return !ok && text.find("Lead Area Results")==std::string::npos;};
        auto released=[] {return trayDepth==0 && lockCalls==1 && unlockCalls==1;};
        Reset(Mode::Good);
        run();
        check(status==0 && clean() && released() && leadProbe==0 && leadReads.size()==301 &&
            leadReads[0]==-1 && leadReads[1]==0 && leadReads[150]==149 && leadReads[151]==850 &&
            leadReads.back()==999 && text.find("Lead-in TOC unverified")!=std::string::npos,
            "16: an unsupported C2 overread falls back to bounded proxies without certifying lead areas");
        Reset(Mode::Good);
        sample.tracks.clear();
        sample.leadOutLBA=299110;
        fullToc={0,0,1,1};
        AppendLeadRecord(1,0xa0,1);
        AppendLeadRecord(1,0xa1,19);
        AppendLeadRecord(1,0xa2,sample.leadOutLBA);
        for(int n=1;n<=19;++n) {
            auto audioTrack=track;
            audioTrack.trackNumber=n;
            audioTrack.pregapLBA=audioTrack.startLBA=(n-1)*15000;
            audioTrack.endLBA=n==19 ? sample.leadOutLBA-1 : audioTrack.startLBA+14999;
            sample.tracks.push_back(audioTrack);
            AppendLeadRecord(1,n,audioTrack.startLBA);
        }
        allowNegative=true;
        onLeadRead=[](int at,auto& cmd,auto&){
            if(at==-1)cmd={0x02,false,3,0x11,0};
            if(at>=299110)cmd={0x02,false,5,0x21,0};
        };
        onPlainOverread=[](DWORD,auto& cmd){cmd={0x10,false,5,0x21,0};};
        run();
        check(warned() && !clean() && released() && text.find("Pre-program read failed at LBA -1.")!=std::string::npos &&
            text.find("Lead-in TOC matches the scanned layout (19 tracks in 1 session).")!=std::string::npos &&
            text.find("Lead-out unverified. Drive rejected overread at LBA 299110.")!=std::string::npos &&
            row("[WARN] Pre-program -150 to -1 0/150 Not measured") &&
            row("[OK] Inner audio 0 to 149 150/150 0 of 150") &&
            row("[OK] Outer audio 298960 to 299109 150/150 0 of 150") &&
            text.find("fallback")!=std::string::npos,
            "16: warn and continue after LBA -1 fails with a matching 19-track TOC, readable audio and rejected lead-out");
        const auto heading=text.find("Target LBAs");
        bool aligned=heading!=std::string::npos;
        for(const auto& address : {"-150 to -1","0 to 149","298960 to 299109"}) {
            const auto at=text.find(address,heading);
            aligned=aligned && at!=std::string::npos &&
                at-text.rfind('\n',at)==heading-text.rfind('\n',heading);
        }
        check(aligned && text.find("With C2 pointers")!=std::string::npos,
            "16: six-digit and negative target LBAs align under the same heading");
        failures+=RunMenuBatchTests(sample,false);
        sample=disc;
        Reset(Mode::Good);
        allowNegative=true;
        run();
        check(status==0 && clean() && leadReads.size()==300 && leadReads.front()==-1 &&
            leadReads[149]==-150 && leadReads[150]==850 && leadReads.back()==999,
            "16: a full C2 overread samples each negative address once and uses the final audio sectors");
        Reset(Mode::Good);
        SingleSessionToc();
        allowNegative=true;
        onLeadRead=[](int at,auto& cmd,auto&){if(at==999)cmd.pointers=1;};
        run();
        check(warned() && !clean() && row("[WARN] Outer audio 850 to 999 150/150 1 of 150") &&
            text.find("Optional overread failed")==std::string::npos,
            "16: C2 activity by itself is a completion warning");
        failures+=RunMenuBatchTests(sample,true);
        Reset(Mode::Good);
        onLeadProbe=[](auto& e){e.pointers=1;};
        run();
        check(warned() && !clean() && text.find("1 pointer,")!=std::string::npos,
            "16: a C2 pointer in the capability probe alone carries a warning");
        Reset(Mode::Good);
        allowNegative=true;
        onLeadRead=[](int at,auto& cmd,auto&){
            if(at==-1)cmd={0x02,false,3,0x11,0};
            if(at==999)cmd.pointers=1;
        };
        run();
        check(warned() && text.find("Pre-program read failed at LBA -1")!=std::string::npos &&
            text.find("C2 activity detected")!=std::string::npos,
            "16: an optional overread failure does not mask C2 activity");
        for (auto phase : {BalanceProbeEvidence::Phase::AudioForm, BalanceProbeEvidence::Phase::C2}) {
            Reset(Mode::Good);
            SingleSessionToc();
            onLeadProbe=[phase](auto& e){e.Failure(phase,leadProbe,5,0x64,0);};
            run();
            check(status==0 && clean() && released() &&
                text.find("accepted an alternate read format at audio LBA 0")!=std::string::npos &&
                text.find("INCOMPLETE")==std::string::npos,
                "16: a rejected sector type followed by successful negotiation at the same LBA is informational");
        }
        for (int fault : {0,1,2,3,4}) {
            Reset(Mode::Good);
            onLeadProbe=[fault](auto& e){
                using Phase=BalanceProbeEvidence::Phase;
                if (fault==0) e.Failure(Phase::C2,leadProbe,5,0x64,0,true);
                if (fault==1) e.Failure(Phase::AudioForm,leadProbe,5,0x64,1);
                if (fault==2) e.Failure(Phase::C2,leadProbe,4,0x44,0);
                if (fault==3) e.Failure(Phase::AudioForm,leadProbe,3,0x11,0);
                if (fault==4 && !leadProbe) {
                    e.Failure(Phase::C2,leadProbe,5,0x64,0);
                    surfaceC2=false;
                } else surfaceC2=true;
            };
            run();
            check(status==1 && !clean() && released() &&
                text.find("C2 probing encountered an audio read failure")!=std::string::npos,
                "16: probe transfer, media, device and unresolved address faults remain blocking");
        }
        for (int recovered : {-1,1000}) {
            Reset(Mode::Good);
            SingleSessionToc();
            allowNegative=true;
            onLeadRead=[recovered](int at,auto& cmd,auto& trace){
                if (at==recovered) {
                    trace.Record({0xfa,false,3,0x11,0});
                    cmd.flags=0x12;
                }
            };
            run();
            check(warned() && !clean() && released() && text.find("read failed at LBA")==std::string::npos &&
                text.find("read recovered at LBA "+std::to_string(recovered))!=std::string::npos &&
                row(recovered<0 ? "[WARN] Pre-program -150 to -1 150/150 0 of 150" :
                    "[WARN] Lead-out 1000 to 1149 150/150 0 of 150"),
                "16: successful optional retries retain full coverage without reporting an unread sector");
        }
        Reset(Mode::Good);
        allowNegative=true;
        onLeadRead=[](int at,auto& cmd,auto&){
            if(at==-1) cmd.pointers=1;
            if(at < -2) cmd={0x02,false,5,0x21,0};
        };
        run();
        check(warned() && !clean() && leadReads.size()==303 && leadReads[0]==-1 &&
            leadReads[1]==-2 && leadReads[2]==-3 && leadReads[3]==0 &&
            row("[WARN] Pre-program -150 to -1 2/150 1 of 2") &&
            text.find("overread stopped at LBA -3")!=std::string::npos &&
            row("[OK] Inner audio 0 to 149 150/150 0 of 150"),
            "16: partial negative support keeps positive readings and samples the inner proxy");
        Reset(Mode::Good);
        allowNegative=true;
        onLeadRead=[](int at,auto& cmd,auto&){if(at==-1)cmd={0x02,false,3,0x11,0};};
        run();
        check(warned() && !clean() && leadReads.size()==301 && text.find("Pre-program read failed at LBA -1")!=std::string::npos,
            "16: a medium error on a negative read is not excused as unsupported overread");
        Reset(Mode::Good);
        allowNegative=true;
        onLeadRead=[](int at,auto& cmd,auto& trace){
            if(at==-1) {
                trace.Record({0xfc,false,3,0x11,0});
                cmd={0x02,false,5,0x21,0};
            }
        };
        run();
        check(warned() && !clean() && text.find("Pre-program read failed at LBA -1")!=std::string::npos,
            "16: an unsupported alternate cannot disguise a failed pre-program read");
        Reset(Mode::Good);
        onLeadRead=[](int at,auto&,auto& trace){
            if(at==999) trace.Record({0xfc,false,3,0x11,0});
        };
        run();
        check(!ok && !clean() && text.find("Outer audio read recovered at LBA 999")!=std::string::npos &&
            text.find("Outer audio read failed")==std::string::npos,
            "16: an alternate command recovering the final sector retains the initial medium error");
        Reset(Mode::NoAudio);
        run();
        check(!ok && !clean() && text.find("INCOMPLETE")!=std::string::npos,
            "16: unreadable boundary proxies fail coverage");
        Reset(Mode::Good);
        surfaceC2=false;
        run();
        check(!ok && !clean() && released() && leadReads.empty() && text.find("C2 measurement unavailable")!=std::string::npos,
            "16: unavailable C2 produces an explanation before scanning");
        Reset(Mode::Good);
        SingleSessionToc();
        onLeadProbe=[](auto& evidence){
            surfaceC2=leadProbe!=0;
            if(!surfaceC2) evidence.Failure(BalanceProbeEvidence::Phase::C2,leadProbe,3,0x11,0);
        };
        onLeadRead=[](int at,auto& cmd,auto&){
            if(at==0)cmd={0x02,false,3,0x11,0};
            if(at==910 || at==1010)cmd.pointers=1;
        };
        run();
        check(!ok && !clean() && leadProbes==std::vector<DWORD>{0,149} && leadReads.back()==1149 &&
            text.find("probe failed at audio LBA 0 (medium error)")!=std::string::npos &&
            text.find("C2 probe totals (last LBA 149)")!=std::string::npos &&
            row("[FAIL] Inner audio 0 to 149 149/150 0 of 149") &&
            row("[WARN] Outer audio 850 to 999 150/150 1 of 150") &&
            row("[WARN] Lead-out 1000 to 1149 150/150 1 of 150"),
            "16: a bad first sector preserves its failure and leaves the outer and lead-out C2 scans active");
        Reset(Mode::Good);
        onLeadProbe=[](auto& evidence){
            surfaceC2=leadProbe==999;
            if(!surfaceC2) evidence.Failure(BalanceProbeEvidence::Phase::C2,leadProbe,3,0x11,0);
        };
        run();
        check(!ok && !clean() && leadProbes==std::vector<DWORD>{0,149,999} && leadReads.back()==999 &&
            text.find("2 medium errors")!=std::string::npos,
            "16: both failed inner probes remain visible after discovery at the outer audio sector");
        Reset(Mode::Good);
        surfaceC2=false;
        run();
        check(!ok && leadProbes==std::vector<DWORD>{0} && leadReads.empty(),
            "16: unsupported C2 without media faults never triggers extra capability probes");
        Reset(Mode::Good);
        sample.leadOutLBA=90;
        sample.tracks.front().endLBA=89;
        onLeadProbe=[](auto& evidence){
            surfaceC2=leadProbe==44;
            if(!surfaceC2) evidence.Failure(BalanceProbeEvidence::Phase::C2,leadProbe,3,0x11,0);
        };
        run();
        check(!ok && !clean() && leadProbes==std::vector<DWORD>{0,89,44} && leadReads.size()==91,
            "16: a short disc with two damaged endpoints can establish support inside its audio");
        sample=disc;
        Reset(Mode::Good);
        surfaceC2=false;
        onLeadProbe=[](auto& evidence){
            evidence.Failure(BalanceProbeEvidence::Phase::C2,leadProbe,3,0x11,0);
            g_interrupt.SetInterrupted(true);
        };
        run();
        check(noReport() && leadProbes.size()==1 && released(),
            "16: cancellation after a failed capability probe prevents retry and releases the drive");
        Reset(Mode::Good);
        allowNegative=true;
        onLeadRead=[](int at,auto& cmd,auto&){
            if(at<0 && cmd.flags!=0x12)cmd={cmd.flags,false,5,0x24,0};
            if(at>=0 && cmd.flags!=0xfa)cmd={cmd.flags,false,3,0x11,0};
        };
        run();
        check(ok && clean() && leadReads.size()==301 && leadReads[0]==-1 && leadReads[1]==-1 &&
            leadReads[150]==-150 && leadReads[151]==850 && leadReads.back()==999,
            "16: a negative-only command form never changes program-area reads");
        Reset(Mode::Good);
        allowNegative=true;
        onLeadRead=[](int at,auto& cmd,auto&){
            if(at==-1 && cmd.flags!=0x12) cmd={cmd.flags,false,5,0x24,0};
            if(at==-2)g_interrupt.SetInterrupted(true);
        };
        run();
        check(noReport() && released() && leadReads.size()==3,"16: cancellation during alternate negative reads stops immediately");
        Reset(Mode::Good);
        run();
        check(ok && probeStartedWithDefaultForm,"16: cancellation restores the original CD-DA settings before the next probe");
        Reset(Mode::Good);
        onLeadRead=[](int at,auto& cmd,auto& trace){
            if(at==1) {cmd.flags=0x04;cmd.pointers=1;cmd.mmc={1,1};}
            if(at==900) trace.Record({0xfc,true,0,0,0,1,-1,{1,1}});
        };
        run();
        check(warned() && !clean() && row("[WARN] Inner audio 0 to 149 150/150 1 of 150") &&
            row("[WARN] Outer audio 850 to 999 150/150 1 of 150"),
            "16: MMC pointer activity survives a successful silent alternate in the outer window");
        Reset(Mode::Good);
        onLeadRead=[](int at,auto& cmd,auto&){if(at==999)cmd.blocks=2;};
        run();
        check(!ok && !clean() && text.find("1 sector with D8 C2 block activity")!=std::string::npos &&
            text.find("counters disagree")!=std::string::npos,
            "16: D8 blocks without pointer bits are retained and cannot produce a clean result");
        Reset(Mode::Good);
        onLeadRead=[](int at,auto& cmd,auto&){if(at==10)cmd.mmc={1,0};};
        run();
        check(!ok && !clean() && text.find("conflicting C2 counters")!=std::string::npos,
            "16: a mismatched MMC summary leaves C2 reliability unverified");
        Reset(Mode::Good);
        onLeadProbe=[](auto& evidence){evidence.blocks=2;};
        run();
        check(!ok && !clean() && text.find("2 D8 blocks")!=std::string::npos,
            "16: an inconsistent capability-probe response cannot disappear during a clean sweep");

        TrackInfo data=track;
        data.isAudio=false;data.endLBA=199;
        TrackInfo middleTrack=track;
        middleTrack.trackNumber=2;middleTrack.pregapLBA=300;middleTrack.startLBA=310;middleTrack.endLBA=699;
        TrackInfo tail=data;
        tail.trackNumber=3;tail.pregapLBA=tail.startLBA=800;tail.endLBA=999;
        sample.tracks={data,middleTrack,tail};
        Reset(Mode::Good);
        run();
        check(ok && leadProbe==300 && leadReads.size()==300 && leadReads.front()==300 &&
            leadReads[149]==449 && leadReads[150]==550 && leadReads.back()==699,
            "16: probe and both windows stay on audio between data tracks and session gaps");
        Reset(Mode::Good);
        sample.tracks[1].pregapLBA=199;
        run();
        check(noReport() && leadProbe==MAXDWORD && leadReads.empty(),
            "16: a pregap overlapping data is rejected before the probe");
        Reset(Mode::Good);
        sample.tracks={data};
        run();
        check(noReport() && leadProbe==MAXDWORD && leadReads.empty(),
            "16: a data-only layout cannot yield audio measurements");
        sample=disc;
        for (DWORD length : {1UL,90UL,150UL,151UL,299UL,300UL}) {
            Reset(Mode::Good);
            sample.leadOutLBA=length;sample.tracks[0].endLBA=length-1;
            run();
            bool exact=leadReads.size()==length+1 && leadReads.front()==-1;
            for(DWORD i=0;exact && i<length;++i) exact=leadReads[i+1]==static_cast<int>(i);
            check(ok && exact && clean() && (text.find("samples share")!=std::string::npos)==(length<300),
                "16: short audio windows are clamped and overlapping sectors are read once");
        }
        Reset(Mode::Good);
        sample.leadOutLBA=299;
        run();
        check(noReport() && leadProbe==MAXDWORD && leadReads.empty(),
            "16: a track extending into lead-out fails before drive commands");
        sample=disc;
        Reset(Mode::Good);
        sample.mediaIdentity=MediaIdentity{1,6};
        run();
        check(noReport() && released() && !sample.mediaIdentity && leadProbe==MAXDWORD,
            "16: stale TOC identity invalidates the boundary check before probing");
        Reset(Mode::Good);
        sample.mediaIdentity=surfaceMedia;
        lockAccepted=false;
        onLeadRead=[](int at,auto&,auto&){if(at==999)++surfaceMedia->changeCount;};
        run();
        check(noReport() && released() && !sample.mediaIdentity,
            "16: changed media on a successful final read invalidates results even if tray locking failed");
        Reset(Mode::Good);
        surfaceMedia.reset();signalChange=true;allowNegative=true;
        run();
        check(noReport() && released() && leadReads.size()==1,
            "16: a medium-change response survives a successful retry on a counterless drive");
        Reset(Mode::Good);
        surfaceMedia.reset();
        onLeadRead=[](int at,auto&,auto&){if(at==999)trayReady=false;};
        run();
        check(noReport() && released(),"16: loss of drive readiness on the last read prevents publication");
        Reset(Mode::Good);
        onLeadProbe=[](auto& evidence){evidence.mediumChanged=true;};
        run();
        check(noReport() && leadReads.empty() && released(),"16: a disc change during probing stops all sampling");
        Reset(Mode::Good);
        drive.GetDriveRef().SetSpeed(8);
        onLeadRead=[](int at,auto&,auto&){if(at==999)g_interrupt.SetInterrupted(true);};
        run();
        check(noReport() && released() && drive.GetDriveRef().GetCurrentSpeed()==8*CD_SPEED_1X &&
            text.find("cancelled")!=std::string::npos,
            "16: cancellation during the final read suppresses the report and restores speed and lock state");
        Reset(Mode::Good);
        SingleSessionToc();
        run();
        check(ok && fullTocReads==1 && !aaReads && text.find("[OK]   Lead-in TOC matches")!=std::string::npos &&
            leadReads.size()==451 && leadReads[301]==1000 && leadReads.back()==1149 &&
            row("[OK] Lead-out 1000 to 1149 150/150 0 of 150"),
            "16: A0/A1/A2 and each track match before reading exactly 150 sectors starting at lead-out");
        Reset(Mode::Good);
        SingleSessionToc();
        onLeadRead=[](int at,auto& cmd,auto&){if(at==1149)cmd.pointers=1;};
        run();
        check(warned() && !clean() && row("[WARN] Lead-out 1000 to 1149 150/150 1 of 150"),
            "16: activity at the final lead-out address cannot be hidden by clean program sectors");
        Reset(Mode::Good);
        SingleSessionToc();
        onLeadRead=[](int at,auto& cmd,auto&){if(at==1001)cmd.blocks=1;};
        run();
        check(!ok && !clean() && text.find("conflicting C2 counters")!=std::string::npos,
            "16: the actual lead-out retains conflicting D8 evidence");
        for (const auto initial : {C2Mode::ErrorBlock, C2Mode::PlextorD8}) {
            Reset(Mode::Good);
            SingleSessionToc();
            leadMode=initial;
            onLeadRead=[](int at,auto& cmd,auto&){
                if(at>=1000 && cmd.flags!=0x12)cmd={cmd.flags,false,5,0x24,0};
                else if(at==1000)cmd.pointers=1;
            };
            run();
            check(warned() && !clean() && plainOverreads.empty() && leadReads.back()==1149 &&
                std::count(leadReads.begin(),leadReads.end(),1000)==2 &&
                std::count(leadReads.begin(),leadReads.end(),1001)==1 &&
                row("[WARN] Lead-out 1000 to 1149 150/150 1 of 150"),
                "16: rejected program command retries MMC user data plus C2 and keeps it for the remaining lead-out");
        }
        Reset(Mode::Good);
        SingleSessionToc();
        onLeadRead=[](int at,auto& cmd,auto&){
            if(at>=1000 && cmd.flags!=0x14)cmd={cmd.flags,false,5,0x24,0};
            else if(at==1001){cmd.pointers=1;cmd.mmc={1,1};}
        };
        run();
        check(warned() && !clean() && plainOverreads.empty() && leadReads.back()==1149 &&
            row("[WARN] Lead-out 1000 to 1149 150/150 1 of 150"),
            "16: extended MMC C2 is tried before audio-only lead-out reads");
        Reset(Mode::Good);
        SingleSessionToc();
        onLeadRead=[](int at,auto& cmd,auto&){
            if(at==1000)cmd=cmd.flags==0xfa ? C2ReadTrace::Command{0xfa,false,5,0x24,0} :
                C2ReadTrace::Command{cmd.flags,false,3,0x11,0};
        };
        run();
        check(warned() && !clean() && plainOverreads.empty() && std::count(leadReads.begin(),leadReads.end(),1000)==2 &&
            text.find("Lead-out read failed at LBA 1000")!=std::string::npos,
            "16: a medium error on an alternate C2 command stops negotiation without losing the failure");
        Reset(Mode::Good);
        aaAddress=1000;
        onLeadRead=[](int at,auto& cmd,auto&){if(at>=1000)cmd={0x02,false,5,0x21,0};};
        run();
        check(ok && aaReads==1 && text.find("Lead-in TOC unverified")!=std::string::npos &&
            row("[INFO] Lead-out 1000 to 1149 150/150 Not measured") &&
            text.find("150 lead-out sectors were checked for readability only")!=std::string::npos && leadReads.back()==1000 &&
            plainOverreads.size()==150 && plainOverreads.front()==1000 && plainOverreads.back()==1149,
            "16: a fresh AA descriptor enables plain overreading when format 2 and C2 overread are rejected");
        Reset(Mode::Good);
        SingleSessionToc();
        onLeadRead=[](int at,auto& cmd,auto&){
            if(at==1000)cmd.pointers=1;
            if(at==1002)cmd={0x02,false,5,0x21,0};
        };
        onPlainOverread=[](DWORD at,auto& cmd){if(at==1004)cmd={0x10,false,5,0x21,0};};
        run();
        check(warned() && !clean() && plainOverreads==std::vector<DWORD>{1002,1003,1004} &&
            row("[WARN] Lead-out 1000 to 1149 4/150 1 of 2") &&
            text.find("2 lead-out sectors were checked for readability only")!=std::string::npos &&
            text.find("sampling stopped at LBA 1004")!=std::string::npos,
            "16: partial overread counts only returned sectors and preserves earlier C2 observations");
        Reset(Mode::Good);
        SingleSessionToc();
        onLeadRead=[](int at,auto& cmd,auto&){if(at==1000)cmd={0x02,false,5,0x21,0};};
        onPlainOverread=[](DWORD,auto& cmd){cmd={0x10,false,5,0x21,0};};
        run();
        check(ok && plainOverreads==std::vector<DWORD>{1000} &&
            text.find("Lead-out unverified. Drive rejected overread at LBA 1000")!=std::string::npos,
            "16: an inaccessible lead-out remains unverified independently of the audio proxy");
        Reset(Mode::Good);
        SingleSessionToc();
        onLeadRead=[](int at,auto& cmd,auto&){if(at==1005)cmd={0x02,false,3,0x11,0};};
        run();
        check(warned() && !clean() && leadReads.back()==1005 && plainOverreads.empty() &&
            row("[WARN] Lead-out 1000 to 1149 5/150 0 of 5") &&
            text.find("Lead-out read failed at LBA 1005")!=std::string::npos,
            "16: an actual lead-out medium error cannot turn into an unsupported or plain read");
        Reset(Mode::Good);
        SingleSessionToc();
        shortPlain=true;
        onLeadRead=[](int at,auto& cmd,auto&){if(at>=1000)cmd={0x02,false,5,0x21,0};};
        run();
        check(warned() && !clean() && plainOverreads.size()==1 &&
            row("[WARN] Lead-out 1000 to 1149 0/150 Not measured"),
            "16: a short plain lead-out read warns when the required C2 checks succeeded");
        Reset(Mode::Good);
        SingleSessionToc();
        shortPlain=true;
        onLeadRead=[](int at,auto& cmd,auto&){if(at>=1000)cmd={0x02,false,5,0x21,0};};
        onPlainOverread=[](DWORD,auto& cmd){if(plainOverreads.size()==1)cmd={0x10,false,5,0x24,0};};
        run();
        check(warned() && !clean() && plainOverreads==std::vector<DWORD>{1000,1000} &&
            row("[WARN] Lead-out 1000 to 1149 0/150 Not measured") &&
            text.find("Lead-out read failed at LBA 1000")!=std::string::npos &&
            text.find("Drive rejected overread")==std::string::npos,
            "16: a short lead-out transfer after command rejection is still a warning");
        Reset(Mode::Good);
        SingleSessionToc();
        allowNegative=true;
        onLeadRead=[](int at,auto& cmd,auto&){if(at==-1 || at==1000)cmd={0x02,false,3,0x11,0};};
        run();
        check(warned() && !clean() && released() &&
            text.find("Pre-program read failed at LBA -1.")!=std::string::npos &&
            text.find("Lead-out read failed at LBA 1000.")!=std::string::npos,
            "16: both optional failures are reported without stopping the batch");
        for (int failedAudio : {0,999}) {
            Reset(Mode::Good);
            SingleSessionToc();
            allowNegative=true;
            onLeadRead=[failedAudio](int at,auto& cmd,auto&){
                if(at==-1 || at==failedAudio)cmd={0x02,false,3,0x11,0};
            };
            run();
            check(status==1 && !clean() && released() && text.find("INCOMPLETE")!=std::string::npos &&
                text.find("COMPLETED WITH WARNINGS")==std::string::npos &&
                row(failedAudio==0 ? "[FAIL] Inner audio 0 to 149 149/150 0 of 149" :
                    "[FAIL] Outer audio 850 to 999 149/150 0 of 149"),
                "16: an optional failure cannot hide a failed inner fallback or outer audio read");
        }
        Reset(Mode::Good);
        allowNegative=true;
        failFullToc=true;aaAddress=1000;
        onLeadRead=[](int at,auto& cmd,auto&){if(at==-1)cmd={0x02,false,3,0x11,0};};
        run();
        check(status==1 && !clean() && text.find("Full TOC read failed")!=std::string::npos &&
            text.find("COMPLETED WITH WARNINGS")==std::string::npos,
            "16: an optional failure cannot hide a failed Full TOC read");
        for (bool cancel : {false,true}) {
            Reset(Mode::Good);
            allowNegative=true;
            onLeadRead=[cancel](int at,auto& cmd,auto&){
                if(at==-1) {
                    cmd={0x02,false,3,0x11,0};
                    if(cancel) g_interrupt.SetInterrupted(true);
                    else ++surfaceMedia->changeCount;
                }
            };
            run();
            check(noReport() && released() && status==(cancel ? 2 : 1) && leadReads.size()==1,
                "16: a disc change or cancellation during an optional failure stops the batch");
        }
        Reset(Mode::Good);
        SingleSessionToc();
        surfaceC2=false;
        run();
        check(!ok && !clean() && leadReads.empty() && plainOverreads.size()==150 &&
            text.find("[OK]   Lead-in TOC matches")!=std::string::npos && row("[INFO] Lead-out 1000 to 1149 150/150 Not measured") &&
            text.find("150 lead-out sectors were checked for readability only")!=std::string::npos,
            "16: TOC and audio-only lead-out results remain available without C2 support");
        Reset(Mode::Good);
        SingleSessionToc();
        surfaceC2=false;
        shortPlain=true;
        run();
        check(!ok && !clean() && plainOverreads.size()==1 && text.find("Lead-out read failed at LBA 1000")!=std::string::npos,
            "16: a short plain overread is a read failure, never a clean or unsupported result");
        Reset(Mode::Good);
        SingleSessionToc();
        surfaceC2=false;
        onPlainOverread=[](DWORD,auto& cmd){
            if (plainOverreads.size()==1) cmd={0x10,false,5,0x24,0};
            else if (cmd.flags!=0x10) throw std::runtime_error("Lost user-data-only form");
        };
        run();
        check(!ok && plainOverreads.size()==151 && plainOverreads[0]==1000 && plainOverreads[1]==1000 &&
            plainOverreads.back()==1149 && row("[INFO] Lead-out 1000 to 1149 150/150 Not measured") &&
            text.find("150 lead-out sectors were checked for readability only")!=std::string::npos,
            "16: a rejected READ CD form is retried at the same LBA and never counted twice");
        Reset(Mode::Good);
        aaAddress=999;
        run();
        check(noReport() && released() && leadReads.empty() && plainOverreads.empty() &&
            text.find("INCOMPLETE - Could not confirm the lead-out")!=std::string::npos,
            "16: a stale AA lead-out cannot direct reads into the program area");
        for(int issue=0;issue<10;++issue) {
            Reset(Mode::Good);
            SingleSessionToc();
            switch(issue) {
                case 0: fullToc.resize(3);break;
                case 1: fullToc.pop_back();break;
                case 2: fullToc[1]--;break;
                case 3: fullToc[4+8]=2;break;
                case 4: fullToc[15+8]=2;break;
                case 5: fullToc[26+10]=75;break;
                case 6: fullToc[37+1]=0x14;break;
                case 7: fullToc[37+10]=1;break;
                case 8: AppendLeadRecord(1,0xa2,999);break;
                case 9: fullToc[26+1]=0x50;break;
            }
            run();
            check(noReport() && released() && leadProbe==MAXDWORD && !aaReads && leadReads.empty() &&
                text.find("INCOMPLETE - Lead-in TOC validation failed")!=std::string::npos,
                "16: malformed or inconsistent lead-in TOC records never enable overreading");
        }
        constexpr BYTE sessionTypes[]={0x10,0x20,0xff};
        for (const BYTE type : sessionTypes) {
            Reset(Mode::Good);
            SingleSessionToc();
            fullToc[4+9]=type;
            run();
            check(noReport() && leadProbes.empty() && text.find("Invalid A0 disc type")!=std::string::npos,
                "16: an audio-only session requires a zero A0 disc type");
        }
        for (bool expected : {false,true}) {
            Reset(Mode::Good);
            SingleSessionToc();
            sample.tracks.front().hasPreemphasis=expected;
            if(!expected)fullToc[37+1]|=1;
            run();
            check(noReport() && leadProbes.empty() && text.find("Pre-emphasis mismatch on track 1")!=std::string::npos,
                "16: an audio track pre-emphasis disagreement in either direction blocks a TOC match");
        }
        Reset(Mode::Good);
        SingleSessionToc();
        fullToc[37+1]|=1;
        run();
        check(ok && text.find("[OK]   Lead-in TOC matches")!=std::string::npos,"16: matching pre-emphasis is valid");
        sample=disc;
        Reset(Mode::Good);
        failFullToc=true;aaAddress=1000;
        run();
        check(!ok && !clean() && text.find("Full TOC read failed")!=std::string::npos && leadReads.back()==1149,
            "16: a TOC medium error stays visible even when the separate lead-out probe works");
        Reset(Mode::Good);
        SingleSessionToc();
        cancelFullToc=true;
        run();
        check(noReport() && released() && !aaReads && leadProbe==MAXDWORD,"16: cancellation during Full TOC stops probing");
        Reset(Mode::Good);
        SingleSessionToc();
        onLeadRead=[](int at,auto&,auto&){if(at==1149)g_interrupt.SetInterrupted(true);};
        run();
        check(noReport() && released() && leadReads.back()==1149,
            "16: cancellation on the last lead-out sector suppresses publication");
        Reset(Mode::Good);
        SingleSessionToc();
        sample.mediaIdentity=surfaceMedia;
        onLeadRead=[](int at,auto&,auto&){if(at==1149)++surfaceMedia->changeCount;};
        run();
        check(noReport() && released() && !sample.mediaIdentity,"16: a disc swap during lead-out invalidates the whole report");

        Reset(Mode::Good);
        sample=disc;
        sample.sessionCount=2;
        sample.audioLeadOutLBA=1000;
        sample.leadOutLBA=2000;
        TrackInfo dataSession;
        dataSession.trackNumber=2;dataSession.session=2;dataSession.isAudio=false;
        dataSession.pregapLBA=dataSession.startLBA=1100;dataSession.endLBA=1999;
        sample.tracks.push_back(dataSession);
        SingleSessionToc();
        fullToc[3]=2;
        AppendLeadRecord(2,0xa0,2,true);
        AppendLeadRecord(2,0xa1,2,true);
        AppendLeadRecord(2,0xa2,2000,true);
        AppendLeadRecord(2,2,1100,true);
        run();
        check(ok && text.find("2 tracks in 2 sessions")!=std::string::npos &&
            leadReads.back()==1099 && row("[OK] Lead-out 1000 to 1099 100/100 0 of 100"),
            "16: use the audio session A2, limiting overreads before a later data session");
        for (const BYTE type : sessionTypes) {
            fullToc[4+4*11+9]=type;
            run();
            check(type==0xff ? noReport() : ok && text.find("[OK]   Lead-in TOC matches")!=std::string::npos,
                "16: A0 accepts CD-i and XA only on a data session and rejects a reserved disc type");
        }
        Reset(Mode::Good);
        sample.sessionCount=1;sample.tracks[1].session=1;
        fullToc={0,0,1,1};
        AppendLeadRecord(1,0xa0,1);
        AppendLeadRecord(1,0xa1,2);
        AppendLeadRecord(1,0xa2,2000,true);
        AppendLeadRecord(1,1,0);
        AppendLeadRecord(1,2,1100,true);
        run();
        check(ok && leadReads.back()==999 && text.find("No verified CD-DA lead-out")!=std::string::npos,
            "16: audio followed by data in the same session never receives an invented audio lead-out");
        sample=disc;
        Reset(Mode::Good);
        g_interrupt.SetInterrupted(true);
        run();
        check(noReport() && lockCalls==0 && leadProbe==MAXDWORD,"16: pre-cancelled scans send no commands");
    }
    int errors=0;
    Reset(Mode::BadQ);
    text=Capture([&]{ok=drive.VerifySubchannelIntegrity(disc,errors,4);});
    check(!ok && errors==200 && text.find("INCOMPLETE")!=std::string::npos,
        "17: the 200-error early abort cannot return successful completion");
    Reset(Mode::Good);
    text=Capture([&]{ok=drive.VerifySubchannelIntegrity(disc,errors,4);});
    check(ok && errors==0 && text.find("[OK] CLEAN")!=std::string::npos, "17: full integrity coverage still completes");
    Reset(Mode::Good);
    scripted=[](DWORD at,unsigned) {
        Packet q{};
        EncodeISRC(q.data(),"USABC2600001",BYTE(at%75));
        return q;
    };
    text=Capture([&]{ok=drive.VerifySubchannelIntegrity(disc,errors,4);});
    check(!ok && !errors && text.find("INCOMPLETE")!=std::string::npos && text.find("[OK] CLEAN")==std::string::npos,
        "17: valid metadata alone cannot supply program timing");
    Reset(Mode::Good);
    scripted=[](DWORD at,unsigned n) {return Position(at,at==100 && n<=3 ? 99 : 1);};
    text=Capture([&]{ok=drive.VerifySubchannelIntegrity(disc,errors,4);});
    check(ok && errors==1 && attempts[100]==5 && text.find("RECOVERABLE")!=std::string::npos,
        "17: index outliers and wrong-index retry pairs cannot poison later positions");
    Reset(Mode::CancelControl);
    Capture([&]{ok=drive.VerifySubchannelIntegrity(disc,errors,4);});
    check(!ok, "17: cancellation during the late Q-control check reaches the caller");
    {
        DiscInfo sample=disc;
        sample.tracks[0].endLBA=69;
        sample.leadOutLBA=70;
        sample.pregapMode=PregapMode::Skip;
        sample.selectedSession=2;
        sample.rawSectors={{1,2,3}};
        const auto original=sample.rawSectors;
        auto scan=[&] {
            text=Capture([&]{ok=drive.VerifySubchannelIntegrity(sample,errors,4);});
        };
        auto has=[&](const char* s){return text.find(s)!=std::string::npos;};
        Reset(Mode::Good);
        scripted=[](DWORD at,unsigned attempt)->std::optional<Packet> {
            if (at==20 && attempt==1) return {};
            auto q=Position(at,at<30 ? 1 : at<50 ? 2 : 99);
            if (at==8) EncodeMCN(q.data(),"0075677229726",BYTE(at));
            if (at==22) EncodeISRC(q.data(),"USABC2600001",BYTE(at));
            if (at==12 || (at==17 && attempt==1)) q[11]^=1;
            if (at==0 || at==40 || at==60) q[11]^=3;
            return q;
        };
        scan();
        check(ok && errors==6 && has("Initial CRC errors: 5") && has("Raw read failures: 1") &&
            has("Valid MCN/ISRC packets: 2") && has("RECOVERABLE") && has("Unresolved sectors: 0"),
            "17: preserve raw counts and separate metadata from position clocks");
        check(has("Single-bit CRC reconstructable: 1") && has("Multi-bit CRC reconstructable: 3") &&
            has("Recovered by matching rereads: 2") && attempts[17]==3 && attempts[40]==5,
            "17: distinguish matching rereads from inference at INDEX 01 start and INDEX 02/99 interiors");
        check(attempts[40]==5 && qWindows[40]==std::vector<std::pair<unsigned,DWORD>>{{3,3},{4,7}},
            "17: fixed-speed recovery keeps single, three-sector, seven-sector and single reads in order");
        check(sample.rawSectors==original && sample.selectedSession==2 && sample.pregapMode==PregapMode::Skip &&
            !sample.tracks[0].qIndexes && formatted==0,"17: scan leaves image, selection and physical boundaries untouched");
        const auto logMark=text.find("Subchannel log: ");
        std::string detail;
        if (logMark!=std::string::npos) {
            const size_t begin=logMark+std::strlen("Subchannel log: ");
            const auto file=text.substr(begin,text.find('\n',begin)-begin);
            std::ifstream log(std::filesystem::path(std::u8string(file.begin(),file.end())));
            std::ostringstream data;
            data<<log.rdbuf();
            detail=data.str();
        }
        check(detail.starts_with("# OptiScan raw Q integrity scan") && detail.find(BuildInfo::Current().log)!=detail.npos,
            "17: the integrity log identifies the executable and build after its scan header");
        check(detail.find("LBA 40 original Q=")!=std::string::npos && detail.find(" stored=")!=std::string::npos &&
            detail.find(" calculated=")!=std::string::npos && detail.find("Pass 4 | no change (no eligible read rate) | actual read speed 4.0x (704 kB/s)")!=std::string::npos &&
            has("Raw Q recovery pass 4 | no change (no eligible read rate) | actual read speed 4.0x") &&
            detail.find("LBA 40 result: multi-bit CRC reconstructable")!=std::string::npos &&
            detail.find("LBA 20 original | raw read failed")!=std::string::npos,
            "17: diagnostic log retains original bytes, CRCs, retry outcomes and per-LBA decisions");
        Reset(Mode::Good);
        scripted=[](DWORD at,unsigned attempt) {
            return Position(at,at==9 && attempt==1 ? 99 : 1);
        };
        scan();
        check(ok && errors==1 && has("RECOVERABLE") && attempts[9]==4 && attempts[10]==2 &&
            has("Index progression errors: 0 / 0"),
            "17: a disputed first packet cannot advance the index clock for later reads");
        Reset(Mode::Good);
        scripted=[](DWORD at,unsigned) {
            auto q=Position(at);
            if (at==14) { EncodeMCN(q.data(),"0075677229726",BYTE(at)); q[11]^=3; }
            if (at==17) EncodeISRC(q.data(),"USABC2600001",BYTE(at+1));
            return q;
        };
        scan();
        check(ok && errors==2 && has("Initial CRC errors: 1") && has("Absolute time errors: 1 / 1") &&
            has("Unresolved sectors: 2") && has("Multi-bit CRC reconstructable: 0"),
            "17: a damaged catalog and a displaced ISRC cannot be inferred from position clocks");
        Reset(Mode::FormattedOnly);
        scan();
        check(ok && errors==70 && has("UNRESOLVED") && has("Raw read failures: 70") && !formatted,
            "17: formatted-only support cannot supply raw evidence");
        Reset(Mode::Good);
        scripted=[](DWORD at,unsigned attempt)->std::optional<Packet> {
            auto q=Position(at,at<30 ? 1 : 2);
            if (at==30 || (at==50 && attempt!=2)) q[10]^=0x81;
            if (at==5) {
                q[0]=BYTE(((attempt%4)<<4)|1);
                SubchannelFillCRC(q.data());
            }
            return q;
        };
        scan();
        check(ok && errors==3 && attempts[5]==6 && has("Boundary read disagreements: 1") &&
            has("Unresolved sectors: 3") && has("UNRESOLVED"),
            "17: unstable control, a subindex transition and a lone good retry stay unresolved");
        Reset(Mode::Good);
        scripted=[](DWORD at,unsigned) {
            auto q=Position(at,at==35 ? 1 : at>=30 ? 2 : 1);
            if (at==8) q[9]=0x09;
            if (at==11) q[5]=0x10;
            if (at==14) q[1]=2;
            if (at==16) q[2]=0x1a;
            if (at==18) q[2]=0;
            SubchannelFillCRC(q.data());
            return q;
        };
        scan();
        check(ok && errors==6 && has("Unresolved sectors: 6") && has("Absolute time errors: 1 / 1") &&
            has("Elapsed time errors: 1 / 1") && has("Track mismatches: 1 / 1") &&
            has("Index progression errors: 2 / 2") && has("Track boundary errors: 2 / 2"),
            "17: matching CRCs never waive address, elapsed, track, BCD, progression or boundary checks");
        for (BYTE end : {BYTE{70},BYTE{71}}) {
            Reset(Mode::Good);
            leadOut=end;
            scripted=[](DWORD at,unsigned) {
                auto q=Position(at);
                if (at==69) q[11]^=3;
                return q;
            };
            scan();
            check(ok && errors==1 && tocReads==1 && (end==70 ? has("RECOVERABLE") : has("UNRESOLVED")),
                "17: final INDEX 01 inference needs a matching fresh lead-out");
        }
        Reset(Mode::Good);
        scripted=[](DWORD at,unsigned attempt) {
            auto q=Position(at);
            if (at==15) {
                q[11]^=1;
                if (attempt==2) g_interrupt.SetInterrupted(true);
            }
            return q;
        };
        scan();
        check(!ok && errors==1 && has("INCOMPLETE") && !has("RECOVERABLE") && !has("CLEAN"),
            "17: cancellation during retries suppresses the final grade");
        TrackInfo second=sample.tracks[0];
        second.trackNumber=2;
        second.pregapLBA=10;
        second.startLBA=25;
        second.qIndexes=QTrackIndexes{10,25};
        sample.tracks[0].endLBA=9;
        sample.tracks.push_back(second);
        sample.tracks[1].qIndexes=QTrackIndexes{12,26};
        Reset(Mode::Good);
        scripted=[](DWORD at,unsigned) {
            auto q=Position(at);
            if (at>=12) BuildPositionQ(q.data(),0,2,at<26 ? 0 : 1,0,0,
                BYTE(at<26 ? 26-at : at-26),0,2,BYTE(at));
            return q;
        };
        scan();
        check(ok && !errors && has("[OK] CLEAN") && sample.tracks[1].startLBA==25 &&
            sample.tracks[1].pregapLBA==10 && sample.tracks[1].qIndexes->index01LBA==26,
            "17: shifted physical Q boundaries take precedence without moving the TOC");
        sample.tracks[1].qIndexes=QTrackIndexes{10,25};
        for (bool damagedClock : {false,true}) {
            Reset(Mode::Good);
            scripted=[=](DWORD at,unsigned) {
                auto q=Position(at);
                if (at>=10) BuildPositionQ(q.data(),0,2,at<25 ? 0 : 1,0,0,
                    BYTE(at==15 && damagedClock ? 8 : at<25 ? 25-at : at-25),0,2,BYTE(at));
                if (at==10 || at==24) q[11]^=3;
                return q;
            };
            scan();
            check(ok && (damagedClock ? has("Pregap countdown errors: 1 / 1") && has("UNRESOLVED") :
                errors==2 && has("Multi-bit CRC reconstructable: 2") && has("RECOVERABLE")),
                "17: check both pregap edges against the physical countdown even with rip pregaps disabled");
        }
    }
    for (Mode scenario : {Mode::NoRaw,Mode::EmptyRaw,Mode::FormattedOnly,Mode::HalfRaw,Mode::BadCrc}) {
        Reset(scenario); SubchannelBurnResult result;
        text=Capture([&]{ok=drive.VerifySubchannelBurnStatus(disc,result,4);});
        check(!ok && !result.complete && result.verdict.find("EMPTY -")==std::string::npos &&
            text.find("Subchannel extraction can be skipped")==std::string::npos &&
            text.find("Do not skip subchannel extraction")!=std::string::npos,
            "18: failed, zero-filled, formatted-only and partial raw reads cannot prove absent R-W");
        check(result.formattedQVerified==(scenario==Mode::FormattedOnly),
            "18: formatted Q support is retained separately from raw coverage");
    }
    Reset(Mode::Good); SubchannelBurnResult burn;
    text=Capture([&]{ok=drive.VerifySubchannelBurnStatus(disc,burn,4);});
    check(ok && burn.complete && burn.qCrcValidPercent==100 && !burn.subchannelBurned &&
        text.find("NONE IN SAMPLE")!=std::string::npos,
        "18: clean raw samples support a qualified basic-subchannel observation");
    Reset(Mode::RawRW);
    text=Capture([&]{ok=drive.VerifySubchannelBurnStatus(disc,burn,4);});
    check(ok && burn.complete && burn.subchannelBurned && burn.rwDataPresent>0 &&
        text.find("Repeated reads confirmed R-W data.")!=std::string::npos && text.find("Preserve raw subchannels.")!=std::string::npos,
        "18: a complete positive R-W observation still recommends preservation");
    Reset(Mode::CancelQProbe);
    text=Capture([&]{ok=drive.VerifySubchannelBurnStatus(disc,burn,4);});
    check(!ok && !burn.complete && MenuOutcome::SubchannelBurn(burn,false)==2 &&
        text.find("CANCELLED by user")!=text.npos, "18: cancelling the formatted fallback never publishes a completed result");
    failures+=RunBurnChecks(drive,disc);
    for (Mode scenario : {Mode::FailSeeks,Mode::PartialSeeks,Mode::OriginFail,Mode::Good}) {
        Reset(scenario); std::vector<SeekTimeResult> seeks;
        text=Capture([&]{ok=drive.RunSeekTimeAnalysis(disc,seeks);});
        if (scenario==Mode::FailSeeks || scenario==Mode::OriginFail)
            check(!ok && seeks.size()==110 && std::none_of(seeks.begin(),seeks.end(),[](const SeekTimeResult& r){ return r.timingAvailable; }) && text.find("INCOMPLETE")!=std::string::npos && text.find("(normal)")==std::string::npos,
                "24: failed origins or destinations cannot supply seek timing statistics");
        else if (scenario==Mode::PartialSeeks)
            check(!ok && seeks.size()==110 && seeks.front().successfulAttempts==4 && seeks.front().failedAttempts==1 &&
                text.find("(normal)")==std::string::npos,
                "24: mixed attempts retain failures and calculate medians from successful seeks only");
        else
            check(ok && seeks.size()==110 && seeks.front().successfulAttempts==5 && seeks.front().timingAvailable,
                "24: fully successful seeks still complete with measured medians");
    }
    Reset(Mode::PairFail); std::vector<SeekTimeResult> pairFailure;
    text=Capture([&]{ok=drive.RunSeekTimeAnalysis(disc,pairFailure);});
    check(!ok && pairFailure.size()==110 && !pairFailure.front().timingAvailable &&
        pairFailure.front().failedAttempts==5 && pairFailure.front().abnormal &&
        std::count_if(pairFailure.begin(),pairFailure.end(),[](const SeekTimeResult& r){ return r.timingAvailable; })==109,
        "24: an entirely failed pair remains in structured results alongside 109 measured pairs");
    check(text.find("None - consistent mechanical performance")==std::string::npos &&
        text.find("109 / 110")!=std::string::npos && text.find("Unmeasured pairs: 1")!=std::string::npos,
        "24: failed pairs remain visible in the final mechanical summary and coverage");
    Reset(Mode::Good);
    Capture([&]{ok=drive.RunSeekTimeAnalysis(disc,pairFailure);});
    check(ok && pairFailure.size()==110 && std::all_of(pairFailure.begin(),pairFailure.end(),
        [](const SeekTimeResult& r){ return r.timingAvailable && r.failedAttempts==0; }),
        "24: a reused result clears failed-pair metadata after a new fully measured scan");
    {
        SeekTimeResult r;
        r.timingsMs={100,4};
        r.Summarize(5);
        check(r.seekTimeMs==52 && r.maximumMs==100 && r.failedAttempts==3,
            "24: two successes use the mean of both middle values");
        r.timingsMs={60,10,30,20};
        r.Summarize(5);
        check(r.seekTimeMs==25 && r.maximumMs==60 && r.timingsMs.front()==60 && r.failedAttempts==1,
            "24: four successes use the two middle values without disturbing acquisition order");
        r.timingsMs={10,210,11,9,10};
        r.Summarize(5);
        check(r.seekTimeMs==10 && r.maximumMs==210 && r.spikes==1 && r.abnormal && !r.failedAttempts,
            "24: one 210 ms seek remains visible alongside the 10 ms median");
        r.timingsMs={100,100,100,151,199};
        r.Summarize(5);
        check(!r.spikes && !r.abnormal,
            "24: a high absolute latency alone is not a spike");

        auto sample=disc;
        auto run=[&]{text=Capture([&]{ok=drive.RunSeekTimeAnalysis(sample,pairFailure);});};
        auto discarded=[&]{return !ok && pairFailure.empty() && trayDepth==0 &&
            text.find("Maximum seek:")==std::string::npos;};
        Reset(Mode::Good);
        TrackInfo data=track;
        data.isAudio=false;
        data.endLBA=9999;
        sample.tracks[0].trackNumber=2;
        sample.tracks[0].startLBA=sample.tracks[0].pregapLBA=10000;
        sample.tracks[0].endLBA=309999;
        sample.tracks.insert(sample.tracks.begin(),data);
        sample.leadOutLBA=310000;
        bool valid=true;
        seekFixture.onSeek=[&](DWORD at) {
            valid &= at>=10000 && at<310000 && trayDepth==1;
            return true;
        };
        verifyRead=[&](DWORD at,BYTE*){return seekFixture.onSeek(at);};
        run();
        verifyRead={};
        check(ok && valid && pairFailure.size()==110 && seekCalls==1650 && audioReads==552 &&
            lockCalls==1 && unlockCalls==1 && !trayDepth,
            "24: preparation, warm-up and measurements stay on audio even when data comes first");
        check(text.find("KB/s")==std::string::npos && text.find("Seek pairs")!=std::string::npos &&
            text.find("Elapsed ")!=std::string::npos && text.find("110/110")!=std::string::npos &&
            text.find("Maximum seek:")!=std::string::npos && text.find("Latency spikes:")!=std::string::npos,
            "24: progress counts pairs and elapsed time, and the report includes individual peaks");

        Reset(Mode::Good);
        sample.tracks[1].pregapLBA=9999;
        run();
        check(discarded() && !lockCalls && !audioReads && !seekCalls && text.find("overlapping")!=std::string::npos,
            "24: overlapping audio and data ranges are rejected before accessing the drive");
        sample=disc;
        auto overlap=track;
        overlap.trackNumber=2;
        overlap.pregapLBA=600;
        overlap.startLBA=1000;
        overlap.endLBA=1599;
        sample.tracks.push_back(overlap);
        sample.leadOutLBA=1600;
        run();
        check(discarded() && !lockCalls && !seekCalls,
            "24: an overlapping pregap cannot create duplicate positions across audio tracks");
        sample=disc;
        sample.leadOutLBA=2;
        sample.tracks.front().endLBA=1;
        run();
        check(ok && pairFailure.size()==2 && pairFailure[0].fromLBA==0 && pairFailure[0].toLBA==1 &&
            pairFailure[1].fromLBA==1 && pairFailure[1].toLBA==0,
            "24: a two-sector disc tests both distinct directions without zero-distance seeks");
        sample=disc;
        for (auto warmup:{Mode::NoAudio,Mode::HalfAudio}) {
            Reset(warmup);
            run();
            check(discarded() && audioReads==(warmup==Mode::NoAudio ? 1 : 2) && !seekCalls &&
                text.find("warm up")!=std::string::npos,
                "24: a failed boundary warm-up prevents publishing measurements");
        }
        for (int failAt:{1,2}) {
            Reset(Mode::Good);
            seekFixture.onSeek=[=](DWORD){return seekCalls!=failAt;};
            run();
            check(!ok && pairFailure.size()==110 && pairFailure.front().timingsMs.size()==4 &&
                pairFailure.front().failedAttempts==1 && seekCalls==1647+failAt,
                "24: failed preparation or positioning cannot supply a timed destination");
        }

        Reset(Mode::Good);
        seekFixture.unsupportedAt=1;
        run();
        check(discarded() && seekCalls==1 && audioReads==2 && text.find("does not support SEEK")!=std::string::npos,
            "24: unsupported SEEK stops at the first rejection");
        Reset(Mode::Good);
        int polls=0;
        seekFixture.speed=[&]()->WORD {return ++polls==1 ? CD_SPEED_MAX : 4*CD_SPEED_1X;};
        run();
        check(ok && seekFixture.requested==1 && polls==3 && text.find("Start 4.0x | End 4.0x")!=std::string::npos,
            "24: a settling drive can clamp a 1x request to a measured 4x");
        Reset(Mode::Good);
        seekFixture.speed=[]()->WORD{return CD_SPEED_MAX;};
        run();
        check(!ok && pairFailure.size()==110 && text.find("speed unverified")!=std::string::npos &&
            text.find("Start unavailable | End unavailable")!=std::string::npos && text.find("372")==std::string::npos,
            "24: unknown readback preserves measurements but never becomes a verified speed");
        Reset(Mode::Good);
        seekFixture.acceptSpeed=false;
        run();
        check(!ok && text.find("request rejected")!=std::string::npos && text.find("INCOMPLETE")!=std::string::npos,
            "24: a rejected speed request cannot produce a complete result");

        Reset(Mode::Good);
        sample.mediaIdentity=surfaceMedia;
        ++surfaceMedia->changeCount;
        run();
        check(discarded() && !sample.mediaIdentity && !seekCalls && !audioReads && !seekFixture.requested,
            "24: stale disc information prevents all preparation and invalidates the cached identity");
        Reset(Mode::Good);
        sample.mediaIdentity=surfaceMedia;
        seekFixture.onSeek=[](DWORD){if(seekCalls==1650) ++surfaceMedia->changeCount;return true;};
        run();
        check(discarded() && seekCalls==1650 && !sample.mediaIdentity && text.find("disc changed")!=std::string::npos,
            "24: even a swap during the final destination discards every pair");
        Reset(Mode::Good);
        sample.mediaIdentity=surfaceMedia;
        seekFixture.changeOnUnlock=true;
        run();
        check(discarded() && seekCalls==1650 && !sample.mediaIdentity && unlockCalls==1,
            "24: the tray release can report the only medium change before publication");
        Reset(Mode::Good);
        surfaceMedia.reset();
        lockAccepted=false;
        seekFixture.mediumChangeAt=16;
        run();
        check(discarded() && seekCalls==16 && unlockCalls==1 && text.find("disc changed")!=std::string::npos,
            "24: a medium change reported by a command stops a drive without locking or change counters");
        Reset(Mode::Good);
        surfaceMedia.reset();
        seekFixture.onSeek=[](DWORD){trayReady=false;return false;};
        run();
        check(discarded() && seekCalls==1 && text.find("no longer ready")!=std::string::npos,
            "24: a counterless drive losing readiness stops on the failed attempt");

        Reset(Mode::Good);
        g_interrupt.SetInterrupted(true);
        run();
        check(discarded() && !seekCalls && !audioReads && !lockCalls && !identityQueries && !seekFixture.requested,
            "24: pending cancellation prevents even the initial tray and speed commands");
        for (int cancelAt:{1,3}) {
            Reset(Mode::Good);
            verifyRead=[=](DWORD,BYTE*){if(audioReads==cancelAt)g_interrupt.SetInterrupted(true);return true;};
            run();
            verifyRead={};
            check(discarded() && audioReads==cancelAt && seekCalls==(cancelAt==1 ? 0 : 1),
                "24: cancellation during warm-up or an origin read prevents the next command");
        }
        for (int cancelAt:{1,2,1650}) {
            Reset(Mode::Good);
            drive.GetDriveRef().SetSpeed(8);
            seekFixture.onSeek=[=](DWORD){if(seekCalls==cancelAt)g_interrupt.SetInterrupted(true);return true;};
            run();
            check(discarded() && seekCalls==cancelAt && audioReads==(cancelAt==1 ? 2 : cancelAt==2 ? 3 : 552) &&
                drive.GetDriveRef().GetCurrentSpeed()==8*CD_SPEED_1X && unlockCalls==1,
                "24: cancellation between seeks stops further work, restores speed and releases the tray");
        }
        Reset(Mode::Good);
    }
    ProtectionCheckResult protection;
    protection.indicators={{"Intentional Errors","",true,2},{"Data Track Present","",true,0},{"Pre-Emphasis Anomaly","",true,0}};
    FinalizeProtectionAssessment(protection);
    check(!protection.protectionLikely && protection.detectedCount==1,
        "19: one strong and two informational observations are not corroborated protection");
    protection.indicators[1].severity=1;
    FinalizeProtectionAssessment(protection);
    check(!protection.protectionLikely, "19: one strong, one weak and one informational remains inconclusive");
    protection.indicators[2].severity=1;
    FinalizeProtectionAssessment(protection);
    check(protection.protectionLikely, "19: one strong and two actual warnings meet the intended threshold");
    protection.indicators={{"a","",true,2},{"b","",true,2}};
    FinalizeProtectionAssessment(protection);
    check(protection.protectionLikely, "19: two strong indicators still corroborate protection");
    protection.indicators={{"a","",true,0},{"b","",true,0}};
    FinalizeProtectionAssessment(protection);
    check(!protection.protectionLikely && protection.detectedCount==0,
        "19: informational-only observations clear a previous positive verdict");
    check(!Diagnostics::HasDistinctBalanceSpeeds({16,16,16,16,16,16},{25,25,25,25,25,25},25),
        "26: six requests at one actual speed cannot form a measured speed sweep");
    check(!Diagnostics::HasDistinctBalanceSpeeds({0,0,0,0,0,0},{50,50,50,50,50,50},25),
        "26: unknown actual speeds do not become independent measurements");
    check(!Diagnostics::HasDistinctBalanceSpeeds({4,8},{50,24},25) &&
        Diagnostics::HasDistinctBalanceSpeeds({4,8},{50,25},25),
        "26: distinct speed measurements must meet sample coverage");
    check(Diagnostics::BalanceCoverageCap({25,25,25,25,25,25},50,5,5)==0 &&
        Diagnostics::BalanceCoverageCap({25,25,25,25,25,25},50,0,5)==0,
        "26: 50 percent failed coverage cannot return full marks even at a collapsed comparison");
    check(Diagnostics::BalanceCoverageCap({50,45},50,0,1)==60 &&
        Diagnostics::BalanceCoverageCap({50,50},50,0,1)==100,
        "26: coverage limits retain severity while preserving fully measured clean coverage");
    check(Diagnostics::BalanceCoverageCap({0,50,50},50,0,2)==0,
        "26: unreadable low-speed rows cannot disappear when choosing a later baseline");
    for (int operation=0; operation<5; ++operation) {
        Reset(Mode::Good); drive.GetDriveRef().SetSpeed(8);
        Capture([&] {
            if (operation==0) drive.AnalyzeAudioContent(disc,audio,4);
            else if (operation==1) drive.CheckLeadAreas(disc,4);
            else if (operation==2) drive.VerifySubchannelIntegrity(disc,errors,4);
            else if (operation==3) drive.VerifySubchannelBurnStatus(disc,burn,4);
            else { std::vector<SeekTimeResult> seeks; drive.RunSeekTimeAnalysis(disc,seeks); }
        });
        check(drive.GetDriveRef().GetCurrentSpeed()==8*CD_SPEED_1X,
            "Diagnostic workflow restores the previous drive speed");
    }
    Reset(Mode::Good);
    return failures;
}
