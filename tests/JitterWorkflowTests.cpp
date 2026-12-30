#include "LiteOnMeasurementChecks.h"
#include "../Cl9pJitter.h"
#include "../Cl9pRawCompare.h"
#include "../Cl9pRotation.h"

namespace {
Report run(Case test, DiscInfo disc=plain()) {
    return runMeasurement<JitterMenuOperation>(test,std::move(disc));
}

bool quietRetries(const Report& scan,unsigned total) {
    const auto summary=scan.text.find("--- CL9P jitter (raw readings) ---");
    const auto line=scan.text.find("Total retries");
    const auto expected="Total retries      "+std::to_string(total);
    return summary<line && line!=std::string::npos && scan.text.rfind("Total retries")==line &&
           scan.text.compare(line,expected.size(),expected)==0 &&
           scan.text.find_first_of(" \n",line+expected.size())==line+expected.size() &&
           !scan.has("CL9P interval [") && !scan.has("Rereading CD seconds") &&
           !scan.has("Retrying") && !scan.has("Deferring this second") &&
           !scan.has("Rechecking deferred") && !scan.has(" Attempt ");
}
}

// Python owns the working directory and inspects the actual exported files.
// Keep this mode isolated from the default suite and its cleanup.
static int menu31Case(std::string_view name) {
    using S=Cl9pJitterDevice::S;
    auto disc=plain(5*75);
    auto media=Case::CdrPreset;
    auto mode=Cl9pBetaCadence::PerSecond;
    auto scenario=S::Good;
    if (name=="rollover") disc=plain(60*75+10);
    else if (name=="jitter-only") mode=Cl9pBetaCadence::Off;
    else if (name=="empty") disc={};
    else if (name=="no-identity") media=Case::NoIdentity;
    else if (name=="too-short") disc=plain(74);
    else if (name=="too-long") disc=plain(80*60*75+1);
    else if (name=="limit") {disc=plain(80*60*75);mode=Cl9pBetaCadence::Off;}
    else if (name=="two-gaps") {disc=plain(8*75);scenario=S::TwoGaps;}
    else if (name=="cancel") scenario=S::CancelLater;
    else if (name=="stale-beta") scenario=S::BetaStale;
    else if (name=="retained-beta") {disc=plain(10*75);scenario=S::BetaRetained;}
    else if (name=="cd-r-replay") {disc=plain(176830);scenario=S::DiscReplay;}
    else if (name=="two-late") scenario=S::TwoLate;
    else if (name=="two-late-always") scenario=S::TwoLateAlways;
    else if (name=="cdr-idle") scenario=S::CdrIdle;
    else if (name=="disc-change") scenario=S::Change;
    else if (name=="cleanup") scenario=S::BetaRestore;
    else if (name=="failed-save") media=Case::BlockLog;
    else if (name=="seek-rate") scenario=S::SeekRate;
    else if (name=="seek-notice") scenario=S::SeekNotice;
    else if (name=="initial-speed-notice") scenario=S::InitialSpeedNotice;
    else if (name=="seek-no-readback") scenario=S::SeekNoReadback;
    else return 2;
    root=fs::current_path()/"menu31-test";
    if (!fs::create_directory(root)) return 2;
    const auto result=runMeasurement<JitterMenuOperation>(media,std::move(disc),
        IhasServoDevice::S::None,scenario,mode);
    std::cout << result.status << ' ' << result.hasTOC << ' ' << dev.cl9p.starts << ' '
              << dev.cl9p.triggers << ' ' << dev.cl9p.Restored() << ' ' << dev.read << '\n';
    return 0;
}

int main(int argc,char** argv) {
    if (argc==3 && std::string_view(argv[1])=="--menu31-case") return menu31Case(argv[2]);
    root=fs::temp_directory_path()/(L"OptiScan-jitter-"+std::to_wstring(GetCurrentProcessId())+
        L"-"+std::to_wstring(GetTickCount64()));
    if(!fs::create_directory(root))return 2;
    {
        // The endpoint can lie in a run that crosses the offset sector.
        auto endRun=[](int length) {
            std::array<BYTE,AUDIO_SECTOR_SIZE> a{},b{};
            a.fill(1); b.fill(1);
            std::fill_n(a.end()-(length-6)*4,(length-6)*4,BYTE{0});
            std::fill_n(b.begin(),6*4,BYTE{0});
            Cl9pJitter::EndSilence e;
            e.Add(a.data(),74); e.Add(b.data(),75);
            return e.found;
        };
        check(!endRun(587) && endRun(588),"silence requires 588 contiguous stereo frames at the aligned endpoint");
        JitterResult r;
        r.format=JitterFormat::Cl9pRaw;
        r.completed=true;
        r.totalSeconds=120;
        r.samples.resize(r.totalSeconds);
        for (DWORD i=0;i<r.totalSeconds;++i) {
            auto& sample=r.samples[i];
            sample.lba=i*75;
            sample.sectors=75;
            sample.jitter=900+(i<2 ? 20 : i==2 ? 19 : 0);
        }
        check(Cl9pJitter::SelectPeaks(r.samples)==2 && r.samples[0].peak && r.samples[1].peak &&
              !r.samples[2].peak,"local threshold includes an exact 20-unit rise at the edge of a disc");
        for (int i:{0,1}) {
            auto& peak=r.samples[i].peak.value();
            peak.pairedSectors=76;
            peak.silentEnd=true;
        }
        r.samples[0].peak->c2=true;
        Accessibility::enabled=false;
        std::ostringstream out;
        auto* old=std::cout.rdbuf(out.rdbuf());
        OpticalDrive().PrintJitterReport(r);
        std::cout.rdbuf(old);
        Accessibility::enabled=true;
        const auto txt=out.str();
        const auto start=txt.find("     Peaks  ");
        const auto markers=start==std::string::npos ? "" : txt.substr(start,txt.find('\n',start)-start);
        check(markers.find('!')!=std::string::npos && markers.find('S')==std::string::npos &&
              txt.find("Silent end (1)  0:01")!=std::string::npos,
              "a shared graph column shows the warning and still lists the separate silent peak");
    }
    using S=Cl9pJitterDevice::S;
    auto cl9p=[](S scenario,DiscInfo d=plain(),Case test=Case::Control) {
        return runMeasurement<JitterMenuOperation>(test,std::move(d),IhasServoDevice::S::None,scenario);
    };
    auto live=cl9p(S::Good,plain(120*75+10));
    check(live.complete() && live.has("100.0%") && live.has("Beta unavailable") &&
          live.has("120/120") && dev.cl9p.starts==120 && !dev.sets && !dev.seeks &&
          live.normal.find("trailing_sectors_excluded=10")!=std::string::npos &&
          live.normal.find("4275,908,1,0,2,57,59,1,1,11,11,")!=std::string::npos &&
          live.normal.find("jitter,beta")==std::string::npos,
          "CL9P validates absolute minute rollover, paired summary index and fractional tail");
    check(!dev.cl9p.writes,"jitter-only scans never write measurement registers");
    for (auto scenario:{S::Good,S::LateOnce}) {
        auto late=cl9p(scenario,plain(75),Case::CancelAtHundred);
        const auto progress=late.text.find("100.0%");
        const auto total=late.text.find("Total retries");
        check(late.status==2 && late.preserved() && late.partial.starts_with("# completed=false") &&
              late.has("Jitter / beta scan cancelled.") && progress<total && total==late.text.rfind("Total retries") &&
              late.has(scenario==S::Good ? "Total retries      0\n" : "Total retries      1\n") &&
              !late.has("--- CL9P jitter (raw readings) ---"),
              "cancelling at 100% prints the correct retry total once and preserves the prior report");
    }
    live=cl9p(S::Good,plain(),Case::Cdr);
    check(live.complete() && dev.cl9p.details==5 && !dev.cl9p.writes && !dev.sets && !dev.legacySpeedCalls,
          "CL9P accepts a recorded CD-R reporting 8468/8468 without changing speeds");
    for (auto test:{Case::CdrLowerWrite,Case::RomWithWrite,Case::UnknownWithWrite}) {
        live=cl9p(S::Good,plain(),test);
        check(live.status==1 && live.preserved() && !dev.cl9p.starts && !dev.sets &&
              live.has(test==Case::CdrLowerWrite ? "7057 KB/s write" : "8468 KB/s write"),
              "CL9P rejects unverified write speeds or media before starting "+std::to_string(int(test)));
    }
    live=cl9p(S::Good,plain(),Case::CdrWriteChanged);
    check(live.status==1 && live.preserved() && live.partial.empty() && dev.cl9p.starts==1 &&
          !dev.cl9p.summaries && !dev.sets && live.has("Could not verify CL9P"),
          "CL9P discards the interval if the CD-R write rate drops to zero during cleanup");
    for (auto scenario:{S::PromptRate,S::PromptBusy,S::BadIdleTime}) {
        live=cl9p(scenario);
        check(live.status==1 && live.preserved() && !dev.cl9p.starts && !dev.cl9p.writes,
              "reject unsafe CL9P state before jitter-only start "+std::to_string(int(scenario)));
    }
    auto unknownSession=plain();
    unknownSession.sessionCount=0;
    live=cl9p(S::Good,unknownSession);
    check(live.status==1 && live.preserved() && !dev.cl9p.polls,"unknown session count cannot start CL9P");
    auto beta=[](S scenario,DiscInfo d=plain(75)) {
        return runMeasurement<JitterMenuOperation>(Case::Control,std::move(d),IhasServoDevice::S::None,scenario,Cl9pBetaCadence::PerSecond);
    };
    for (auto cadence:{Cl9pBetaCadence::Off,Cl9pBetaCadence::PerSecond}) {
        live=runMeasurement<JitterMenuOperation>(Case::CdrPreset,plain(120*75+10),IhasServoDevice::S::None,
                                                S::ExtraAtBoundary,cadence);
        check(live.complete() && dev.cl9p.starts==121 && dev.cl9p.summaries==121 && dev.cl9p.details==120 &&
              dev.cl9p.Restored() && !dev.sets && quietRetries(live,1) && live.has("Jitter requests    121\n") &&
              live.normal.find("4275,908,1,0,2,57,59,1,1,11,11,")!=std::string::npos &&
              live.normal.find("4350,908,1,1,2,58,60,1,1,11,11,")!=std::string::npos &&
              live.normal.find("8925,908,2,2,2,119,121,1,1,11,11,")!=std::string::npos,
              "both modes retry only the ambiguous second and preserve minute rollovers");
        if (cadence==Cl9pBetaCadence::PerSecond)
            check(dev.cl9p.triggers==120 && dev.cl9p.writes==480 && live.has("120/120 verified") &&
                  live.normal.find("# beta_cadence=per_cd_second\n")!=std::string::npos,
                  "a repeated second triggers beta only after a valid replacement");
        else
            check(!dev.cl9p.triggers && !dev.cl9p.modeReads && !dev.cl9p.writes &&
                  live.normal.find("beta_cadence=")==std::string::npos,
                  "jitter-only retries keep all beta controls idle");
    }
    auto preset=[](S s,Case media=Case::CdrPreset,Cl9pBetaCadence cadence=Cl9pBetaCadence::PerSecond) {
        return runMeasurement<JitterMenuOperation>(media,plain(2*75),
                                                IhasServoDevice::S::None,s,cadence);
    };
    live=preset(S::Good,Case::CdrPreset,Cl9pBetaCadence::PerSecond);
    check(quietRetries(live,0),"a clean scan reports zero retries once in the final summary");
    check(live.complete() && live.has("2/2 verified") && dev.cl9p.writes==8 && dev.cl9p.Restored(),
          "per-second beta verifies the CD-R preset after each snapshot");
    live=preset(S::Good,Case::CdrPreset,Cl9pBetaCadence::Off);
    check(live.complete() && !dev.cl9p.writes && !dev.cl9p.modeReads,
          "jitter only does not inspect or change beta controls on a CD-R");
    for (auto cadence:{Cl9pBetaCadence::Off,Cl9pBetaCadence::PerSecond}) {
        live=preset(S::TwoLate,Case::CdrPreset,cadence);
        check(live.complete() && dev.cl9p.starts==3 && dev.cl9p.summaries==2 &&
              dev.cl9p.details==2 && dev.cl9p.triggers==(cadence==Cl9pBetaCadence::Off ? 0 : 2) &&
              quietRetries(live,1) && dev.cl9p.Restored(),
              "a confirmed two-second CD-R overshoot is discarded before reading any results");
    }
    for (auto s:{S::TwoLateAlways,S::ThreeLate,S::FarBusy,S::TwoLateUnstable,
                 S::TwoLateChange,S::TwoLateSpeed,S::TwoLateCancel}) {
        live=preset(s);
        check(live.status==(s==S::TwoLateCancel ? 2 : 1) && live.preserved() &&
              live.partial.empty() && dev.cl9p.starts==(s==S::TwoLateAlways ? 3 : 1) &&
              !dev.cl9p.running && !dev.cl9p.summaries && !dev.cl9p.triggers &&
              (s!=S::TwoLateChange || !live.hasTOC),
              "unconfirmed or repeated CD-R overshoots cannot produce measurements "+std::to_string(int(s)));
    }
    live=cl9p(S::TwoLate);
    check(live.status==1 && dev.cl9p.starts==1 && !dev.cl9p.summaries,
          "the CD-R two-second recovery does not apply to other media");
    live=preset(S::BetaStale);
    check(quietRetries(live,1) && live.has("(0 jitter, 1 beta)") &&
          live.has("Jitter requests    2\n"),"a beta recheck counts once without inflating the jitter request count");
    check(live.complete() && live.has("2/2 verified") && dev.cl9p.starts==2 && dev.cl9p.triggers==3 &&
          dev.cl9p.writes==12 && dev.cl9p.Restored() && live.normal.find(",3,3584,")!=std::string::npos,
          "a clean retained beta tuple gets one fresh trigger at the same verified endpoint");
    for (auto s:{S::RetryBetaRestore,S::RetryBetaCancel}) {
        live=preset(s);
        check(live.status==(s==S::RetryBetaCancel ? 2 : 1) && dev.cl9p.triggers==2 &&
              dev.cl9p.starts==1 && live.preserved() && live.partial.empty() &&
              dev.cl9p.Restored()==(s==S::RetryBetaCancel),
              "beta rechecks respect cancellation and the same restoration checks");
    }
    live=preset(S::CdrIdle);
    check(live.complete() && dev.cl9p.triggers==2 && dev.cl9p.writes==24 && dev.cl9p.Restored(),
          "CD-R mode 14/01/08 can start and finish with standard idle parameters");
    live=preset(S::CdrIdleCancel);
    check(live.status==2 && dev.cl9p.triggers==1 && dev.cl9p.writes==12 && dev.cl9p.Restored(),
          "CD-R cancellation restores all standard idle controls");
    live=preset(S::CdrIdleRestore);
    check(live.status==1 && dev.cl9p.triggers==1 && !dev.cl9p.Restored() &&
          live.preserved() && live.partial.empty(),"failed CD-R idle restore vetoes publication");
    for (auto media:{Case::RomPreset,Case::CdrZeroPreset}) for (auto s:{S::Good,S::CdrIdle}) {
        live=preset(s,media);
        check(live.status==1 && !dev.cl9p.writes && live.preserved() && live.has("No beta settings changed"),
              "the CD-R preset requires the recorded media profile and both tested rates");
    }
    for (auto scenario:{S::PresetMismatch,S::PresetFlip,S::BetaBadIdle,S::CdrIdleMixed,S::CdrIdleFlip}) {
        live=preset(scenario);
        check(live.status==1 && !dev.cl9p.writes && live.preserved(),
              "partial, changing or busy CD-R control states prevent all writes");
    }
    for (auto scenario:{S::BetaSetup,S::BetaCancel,S::BetaTorn}) {
        live=preset(scenario);
        check(live.status==(scenario==S::BetaCancel?2:1) && live.preserved() &&
              dev.cl9p.Restored() && dev.cl9p.writes==(scenario==S::BetaSetup?2:4),
              "CD-R cleanup preserves preconfigured settings on setup failure, cancellation and torn data");
    }
    for (auto scenario:{S::BetaRestore,S::PresetDrift}) {
        live=preset(scenario);
        check(live.status==1 && live.preserved() && live.partial.empty() && dev.cl9p.starts==1 &&
              live.has("beta control restoration"),"unverified CD-R restoration blocks publication");
    }
    live=preset(S::BetaChange);
    check(live.status==1 && live.preserved() && !live.hasTOC && dev.cl9p.writes==2,
          "a changed CD-R receives no further beta commands");
    for (auto scenario:{S::ShortRetry,S::CancelRetry}) {
        live=cl9p(scenario,plain(),Case::Cdr);
        check(live.status==(scenario==S::CancelRetry?2:1) && live.preserved() &&
              live.partial.find("# samples=1\n")!=std::string::npos && live.partial.find("\n75,")==std::string::npos &&
              dev.cl9p.starts==3 && !dev.cl9p.running && !dev.cl9p.triggers,
              "a cancelled or short retry saves only the previous second");
    }
    live=cl9p(S::BadCount,plain(75),Case::Cdr);
    check(live.status==1 && live.preserved() && dev.cl9p.starts==3 && !dev.cl9p.details &&
          !dev.cl9p.triggers && !dev.seeks && live.has("two CD-R jitter markers") &&
          live.has("Total retries      2\n") && !live.has("Retrying") && !live.has("Rereading CD seconds"),
          "persistent single-second CD-R overcounts stop after three attempts without collecting data");
    for (auto cadence:{Cl9pBetaCadence::Off,Cl9pBetaCadence::PerSecond}) {
        live=runMeasurement<JitterMenuOperation>(Case::CdrPreset,plain(5*75),IhasServoDevice::S::None,
                                                S::ExtraTwice,cadence);
        check(live.complete() && dev.seeks==1 && dev.cl9p.starts==7 && dev.cl9p.details==5 &&
              dev.cl9p.triggers==(cadence==Cl9pBetaCadence::PerSecond ? 5 : 0) &&
              live.normal.find("225,908,0,6,2,3,5,1,1,")!=std::string::npos && dev.cl9p.Restored(),
              "CD-R repositions before the final attempt and retains only the verified reading");
    }
    for (auto scenario:{S::SeekError,S::SeekSwap,S::SeekRate,S::SeekCancel,S::ExtraThree}) {
        live=runMeasurement<JitterMenuOperation>(Case::CdrPreset,plain(4*75),IhasServoDevice::S::None,
                                                scenario,Cl9pBetaCadence::PerSecond);
        check(live.status==(scenario==S::SeekCancel ? 2 : 1) && dev.seeks==1 && live.preserved() &&
              dev.cl9p.starts==(scenario==S::ExtraThree ? 6 : 5) && dev.cl9p.details==3 &&
              dev.cl9p.triggers==3 && dev.cl9p.Restored() &&
              (scenario!=S::SeekSwap || (!live.hasTOC && live.partial.empty())),
              "failed or interrupted repositioning and persistent duplicate markers cannot create a sample");
    }
    live=runMeasurement<JitterMenuOperation>(Case::CdrPreset,plain(1806*75),IhasServoDevice::S::None,
                                            S::ExtraAt1806,Cl9pBetaCadence::PerSecond);
    check(live.complete() && dev.seeks==1 && dev.cl9p.starts==1808 && dev.cl9p.triggers==1806 &&
          dev.cl9p.details==1806 && dev.cl9p.Restored() &&
          live.normal.find("135300,908,30,7,2,1804,1806,1,1,")!=std::string::npos,
          "duplicate CD-R markers at second 1806 use one longer seek and preserve the original timestamp");
    live=runMeasurement<JitterMenuOperation>(Case::CdrPreset,plain(176830),IhasServoDevice::S::None,
                                            S::DiscReplay,Cl9pBetaCadence::PerSecond);
    check(live.complete() && quietRetries(live,2) && live.has("2 (1 jitter, 1 beta)") &&
          live.has("Jitter requests    2358\n") && live.has("2357/2357 verified") &&
          dev.cl9p.starts==2358 && dev.cl9p.triggers==2358,
          "the full CD-R replay reports mixed retries once after all previews");
    for (auto cadence:{Cl9pBetaCadence::Off,Cl9pBetaCadence::PerSecond}) {
        live=runMeasurement<JitterMenuOperation>(Case::CdrPreset,plain(8*75),IhasServoDevice::S::None,
                                                S::TwoGaps,cadence);
        check(live.complete() && dev.cl9p.starts==15 && dev.cl9p.details==8 && dev.seeks==3 &&
              dev.cl9p.visits[5]==4 && dev.cl9p.visits[7]==5 && dev.cl9p.Restored() &&
              quietRetries(live,7) && live.has("Jitter requests    15\n") &&
              live.has("6/8 CD seconds  Verified samples 6") &&
              live.has("7/8 CD seconds  Verified samples 7") &&
              live.normal.find("225,908,0,6,2,3,5,1,1,")!=std::string::npos &&
              live.normal.find("375,908,0,8,2,5,7,1,1,")!=std::string::npos &&
              (cadence==Cl9pBetaCadence::Off ? dev.cl9p.triggers==0 :
               dev.cl9p.triggers==8 && live.normal.find(",6,4460,")!=std::string::npos &&
               live.normal.find(",8,3584,")!=std::string::npos),
              "one deferred CD-R pass restores disc order and keeps each snapshot with its verified reading");
    }
    for (auto scenario:{S::GapCancel,S::GapSwap,S::GapShort,S::GapPersistent,S::AdjacentGaps,S::TooManyGaps}) {
        live=runMeasurement<JitterMenuOperation>(Case::CdrPreset,plain(16*75),IhasServoDevice::S::None,
                                                scenario,Cl9pBetaCadence::PerSecond);
        const bool early=scenario==S::AdjacentGaps || scenario==S::TooManyGaps;
        check(live.status==(scenario==S::GapCancel ? 2 : 1) && live.preserved() && dev.cl9p.Restored() &&
              dev.cl9p.visits[5]==(early ? 3 : 4) &&
              (early || dev.cl9p.visits[7]==(scenario==S::GapPersistent ? 5 : 4)) &&
              (scenario==S::GapSwap ? (!live.hasTOC && live.partial.empty()) :
               live.partial.find(early ? "# samples=3\n" : "# samples=5\n")!=std::string::npos &&
               live.partial.find(early ? "\n225," : "\n375,")==std::string::npos),
              "unresolved CD-R gaps export only a verified prefix and respect cancellation and disc identity");
    }
    live=preset(S::ExtraOnce,Case::CdrPreset,Cl9pBetaCadence::PerSecond);
    check(live.complete() && dev.cl9p.starts==3 && dev.cl9p.details==2 && dev.cl9p.triggers==2 &&
          dev.cl9p.Restored() && quietRetries(live,1) && live.has("2/2 verified"),
          "a single-second CD-R retry takes beta only after an unambiguous replacement");
    live=cl9p(S::BadCount,plain(75));
    check(live.status==1 && live.preserved() && dev.cl9p.starts==1 && !dev.cl9p.details,
          "a single-second overcount outside CD-R still stops immediately");
    live=preset(S::EarlySecond,Case::CdrPreset,Cl9pBetaCadence::PerSecond);
    check(live.complete() && dev.cl9p.starts==3 && dev.cl9p.triggers==2 && dev.cl9p.Restored() &&
          quietRetries(live,1) && live.normal.find("0,913,0,3,2,0,2,1,1,")!=std::string::npos,
          "retry an early CD-R marker before decoding it as a lead-in address");
    live=preset(S::EarlyAlways,Case::CdrPreset,Cl9pBetaCadence::PerSecond);
    check(live.status==1 && dev.cl9p.starts==3 && !dev.cl9p.triggers && live.preserved(),
          "persistent early markers cannot produce beta or bypass the retry limit");
    live=cl9p(S::Duplicate,plain(),Case::Cdr);
    check(live.status==1 && live.preserved() && dev.cl9p.starts==1,
          "identical timestamps are not a CD-R frame transition");
    live=beta(S::Good,plain(2*75));
    check(live.complete() && live.has("2/2 verified") && dev.cl9p.triggers==2 && dev.cl9p.writes==24 &&
          dev.cl9p.Restored() && live.normal.find(",3,4667,443,-63,-445,13.9404")!=std::string::npos &&
          live.normal.find(",4,3584,400,50,-400,-12.5000")!=std::string::npos,
          "CL9P calculates signed post-interval estimates and verifies restoration");
    for (S scenario:{S::BetaWrong,S::BetaStale}) {
        live=beta(scenario);
        check(live.complete() && live.has("0/1 verified") && dev.cl9p.Restored() &&
              live.normal.find(",443,-63,-445,")==std::string::npos,"omit invalid or stale beta without manufacturing zero");
    }
    live=beta(S::BetaPadding);
    check(live.complete() && live.has("0/1 verified") && dev.cl9p.Restored(),
          "changes outside the ten-bit levels cannot establish fresh beta");
    live=beta(S::BetaAttention);
    check(live.status==1 && !live.hasTOC && live.preserved() && !dev.cl9p.afterAttention,
          "a unit attention during beta latches the stop even when the media counter is unchanged");
    live=beta(S::BetaBadIdle);
    check(live.status==1 && !dev.cl9p.writes && live.preserved(),"unknown initial control state prevents writes");
    for (S scenario:{S::BetaSetup,S::BetaTorn,S::BetaCancel}) {
        live=beta(scenario);
        check(live.status==(scenario==S::BetaCancel ? 2 : 1) && live.preserved() && dev.cl9p.Restored(),
              "restore controls after a failed write, unstable data or cancellation");
    }
    live=beta(S::BetaRestore);
    check(live.status==1 && live.preserved() && live.partial.empty() && dev.cl9p.starts==1 &&
          !dev.cl9p.Restored() && live.has("beta control restoration"),"failed cleanup stops the scan and vetoes publication");
    live=beta(S::BetaChange);
    check(live.status==1 && live.preserved() && !live.hasTOC && dev.cl9p.writes==6,
          "never send restore commands to replacement media");
    auto seconds=[](S scenario,DiscInfo d=plain(3*75+10)) {
        return runMeasurement<JitterMenuOperation>(Case::Control,std::move(d),IhasServoDevice::S::None,
                                                    scenario,Cl9pBetaCadence::PerSecond);
    };
    live=seconds(S::Good);
    check(live.complete() && live.has("3/3 verified after individual CD seconds") &&
          live.has("Beta 13.94%") && live.has("Beta -12.50%") && dev.cl9p.Restored() &&
          dev.cl9p.starts==3 && dev.cl9p.details==3 && dev.cl9p.summaries==3 &&
          dev.cl9p.triggers==3 && dev.cl9p.writes==36 &&
          live.normal.find("# beta_cadence=per_cd_second")!=std::string::npos &&
          live.normal.find("# trailing_sectors_excluded=10")!=std::string::npos &&
          live.normal.find("0,908,0,3,2,0,2,1,1,11,11,")!=std::string::npos &&
          live.normal.find("75,913,0,4,2,1,3,1,1,11,11,")!=std::string::npos &&
          live.normal.find("150,908,0,5,2,2,4,1,1,11,11,")!=std::string::npos &&
          live.normal.find(",3,4667,443,-63,-445,13.9404")!=std::string::npos &&
          live.normal.find(",4,3584,400,50,-400,-12.5000")!=std::string::npos &&
          live.normal.find(",5,4667,443,-63,-445,13.9404")!=std::string::npos,
          "each full CD second owns a verified jitter record and one separate beta measurement");
    check(live.has("Jitter - raw readings") && live.has("Beta - estimate (%)") &&
          live.has("range -12.50% to 13.94%"),"accessible reports include both series and signed beta extrema");

    Accessibility::enabled=false;
    live=seconds(S::EmptyOnce,plain(5*75));
    check(live.complete() && quietRetries(live,1) && dev.cl9p.starts==6 &&
          dev.cl9p.summaries==6 && dev.cl9p.details==5 && dev.cl9p.triggers==5 && dev.cl9p.Restored() &&
          live.normal.find("150,908,0,5,2,2,4,1,1,11,11,")!=std::string::npos,
          "empty third second is remeasured with no stale detail or extra beta trigger");
    check(live.has("Jitter - raw readings") && live.has("Beta - estimate (%)") &&
          live.has("-12.50%") && live.has("13.94%") && live.has("0:05") && live.has("\xe2\x96\x88"),
          "console graphs include the time axis, mean glyph and positive and negative levels");
    live=seconds(S::Good,plain(21*75));
    check(live.complete() && live.has("Typical here (middle ~90%)  908 to 908") &&
          live.has("Highest jitter  913 near 0:01") && live.has("Furthest from median  -12.50% near 0:01") &&
          live.has("Lower suggests steadier timing") && live.has("Zero means balanced peaks") &&
          live.has("No pass/fail limits") && live.has("C2 and an AccurateRip comparison"),
          "guidance compares signed estimates and jitter with this scan and locates the extremes");
    live=seconds(S::Good,plain(240*75));
    check(live.complete() && live.has("Scan in progress") && dev.cl9p.triggers==240 &&
          dev.cl9p.Restored(),"long per-second scans preview verified results without extra triggers");
    live=seconds(S::BetaStale,plain(75));
    check(live.complete() && live.has("Jitter - raw readings") &&
          live.has("Beta - estimate (%) - no verified samples."),
          "missing beta is labelled instead of drawing a zero trace");
    live=cl9p(S::Good);
    check(live.complete() && live.has("Jitter - raw readings") && !live.has("Beta - estimate"),
          "jitter-only mode draws only the requested series");
    live=seconds(S::CancelLater);
    check(live.status==2 && live.has("Partial scan - verified disc time") &&
          live.has("Jitter - raw readings") && live.has("Beta - estimate") &&
          live.has("0:01") && !live.has("100.0%"),"partial plots stop at the last verified pair");
    live=seconds(S::BetaRestore);
    check(live.status==1 && !live.has("Jitter - raw readings") && !live.has("Beta - estimate"),
          "failed cleanup cannot display measurements");
    Accessibility::enabled=true;
    auto review=[&](S s){
        auto disc=plain(20*75);
        disc.accurateRipLookupAttempted=true;
        return cl9p(s,disc);
    };
    live=review(S::PeakQuiet);
    check(live.complete() && live.normal.find("# optical=900 . 7 0 3 0")!=std::string::npos &&
          !dev.cl9p.trackReads && !dev.ihas.enabled && dev.ihas.disables==1 && !dev.ihas.switched,
          "a quiet peak gets all three 0x6C and Q visits without triggering a track check on flat spans");
    check(live.complete() && live.has("Silent end (1)  0:12") && dev.cl9p.audioReads==10 &&
          live.normal.find(",silence,24.0,76,1,0,0,0,76")!=std::string::npos &&
          live.has("Unconfirmed 0x20") && live.has("Silence / C2 check"),
          "exact silence and the isolated 296-byte tail are accessible and recorded");
    Accessibility::enabled=false;
    {
        using Servo=IhasServoDevice::S;
        auto optical=[](Servo scenario,S jitter=S::PeakQuiet,const std::string& peer={}) {
            auto d=plain(975);
            track(d,2,975,1499);
            d.accurateRipLookupAttempted=true;
            return runMeasurement<JitterMenuOperation>(Case::Control,d,scenario,jitter,Cl9pBetaCadence::Off,peer);
        };
        auto openingReads=[](DWORD count) {
            return std::count(dev.ihas.qReads.begin(),dev.ihas.qReads.end(),std::pair<DWORD,DWORD>{0,count});
        };
        const auto opening=optical(Servo::OpeningAdvance,S::Good);
        check(opening.complete() && opening.has("20/20 seconds with usable 0x6C evidence") &&
              opening.normal.find("# span=1 0 0 50:26:56|50:26:56|50:26:56")!=std::string::npos &&
              openingReads(8)==3 && openingReads(75)==3 && quietRetries(opening,3),
              "a short opening anchor keeps CL9P read-ahead inside the first second on all passes");
        const auto late=optical(Servo::OpeningLate,S::Good);
        check(late.complete() && late.normal.find("# span=1 0 0 50:22:52|50:22:52|50:22:52")!=std::string::npos &&
              openingReads(4)==3 && openingReads(75)==3 && quietRetries(late,6),
              "a span ending exactly at LBA 75 is discarded and repositioned inside second zero");
        const auto weak=optical(Servo::OpeningBadQ,S::Good);
        check(weak.complete() && weak.normal.find("# span=1 0 0 50:34:64|50:34:64|50:34:64")!=std::string::npos &&
              openingReads(8)==6 && openingReads(4)==6 && openingReads(16)==3 &&
              weak.normal.find("# optical=0 . 7 0 3 0")!=std::string::npos && quietRetries(weak,15),
              "unreliable opening Q anchors require a majority and cannot add checksum votes");
        const auto outside=optical(Servo::OpeningOutside,S::Good);
        check(outside.complete() && outside.normal.find("# span=1 0 0 -|-|-")!=std::string::npos &&
              outside.normal.find("# optical=0 ? 0 0 3 0")!=std::string::npos &&
              outside.has("19/20 seconds with usable 0x6C evidence") && quietRetries(outside,12),
              "four out-of-window attempts per pass leave a missing span without losing Q coverage");
        const auto flatWarning=optical(Servo::SilentRun,S::Good);
        check(flatWarning.complete() && flatWarning.has("No local rises") &&
              flatWarning.has("0x6C warning 0:11 - 0:13") &&
              flatWarning.normal.find("# span=1 900 0 210:")!=std::string::npos &&
              flatWarning.has("20/20 seconds with three matched visits") && dev.cl9p.compactSectors==1500,
              "a sustained disturbance without a jitter peak gets a warning and both affected track checks");
        auto plateau=[](unsigned start,unsigned length,unsigned passes=3) {
            Cl99Servo::Rescan area;
            for (unsigned i=0;i<90;++i) {
                auto& row=area.seconds.emplace_back();
                row.lba=i*75;
                for (unsigned p=0;p<Cl99Servo::Visits;++p) {
                    const bool high=p<passes && i>=start && i<start+length;
                    row.channels[Cl99Servo::SignalSpan][p]={high ? 210 : 50,row.lba+22,row.lba+55};
                }
            }
            Cl99Servo::AnalyzeOptical(area,true);
            return area;
        };
        auto warnings=[](const Cl99Servo::Rescan& area) {
            return std::count_if(area.seconds.begin(),area.seconds.end(),
                [](const auto& row){return row.optical.Mark()=='D';});
        };
        for (unsigned length:{16u,17u,30u}) {
            const auto area=plateau(30,length,2);
            check(warnings(area)==length && area.seconds[30].optical.repeated &&
                  area.seconds[29+length].optical.repeated && area.seconds[36].optical.localReference[0]==50,
                  "a long two-pass rise retains its reference and both endpoints");
        }
        check(warnings(plateau(0,30))==30 && warnings(plateau(60,30))==30 &&
              !warnings(plateau(0,90)) && !warnings(plateau(30,30,1)),
              "either edge can support a long rise, but a flat disc or single high pass cannot");
        auto broken=plateau(30,30);
        broken.seconds[45].channels[Cl99Servo::SignalSpan]={};
        Cl99Servo::AnalyzeOptical(broken,true);
        check(broken.seconds[45].optical.Mark()=='?' && warnings(broken)==29,
              "missing span evidence splits a sustained rise and cannot cast a vote");
        const auto rotation=optical(Servo::Rotation,S::Good);
        check(rotation.complete() && rotation.has("Possible rotation-related subchannel defect") &&
              rotation.has("6 sites, about 9.58 sectors per turn") && !rotation.has("0x6C warning") &&
              rotation.normal.find(" 6 110:12:15:3 129:28:15:3")!=std::string::npos &&
              !dev.ihas.enabled && !dev.cl9p.trackReads,
              "four raw passes confirm rotating Q errors independently of both jitter and optical alerts");
        const auto rawShort=optical(Servo::RotationShort,S::Good);
        check(rawShort.complete() && rawShort.has("Rotation check incomplete") &&
              rawShort.normal.find("# rotation=")==std::string::npos,
              "short raw transfer cannot produce a rotation verdict");
        const auto lateShort=optical(Servo::RotationLateShort,S::Good);
        check(lateShort.complete() && lateShort.has("Rotation check incomplete") &&
              lateShort.normal.find("# rotation_coverage=3 4 ")!=std::string::npos &&
              lateShort.normal.find("# rotation_incomplete=Raw P-W read failed or incomplete.")!=std::string::npos &&
              lateShort.normal.find(" 6 110:12:15:3 129:28:15:3")!=std::string::npos,
              "a short final packet preserves coverage and a pattern from fully visited seconds only");
        const auto pregap=optical(Servo::RotationPregap,S::Good);
        check(pregap.complete() && pregap.normal.find(" 6 110:12:15:3 129:28:15:3")!=std::string::npos,
              "a stable high P level permits single P or R-W discrepancies in a pregap");
        const auto transition=optical(Servo::RotationTransition,S::Good);
        check(transition.complete() && transition.normal.find("# rotation=")==std::string::npos,
              "mixed P levels cannot corroborate a rotation site");
        const auto rawCancel=optical(Servo::RotationCancel,S::Good);
        check(rawCancel.status==2 && rawCancel.preserved() && !dev.ihas.enabled &&
              rawCancel.partial.find("# rotation=")==std::string::npos,
              "cancellation after optical cleanup cannot publish partial rotation evidence");
        using Cl9pRotation::Find;
        const auto paired=Find({{34400,12},{34405,12},{34423,45},{34428,45},{34458,46},{34463,46},
                                {34493,47},{34498,47},{34551,83},{34556,83},{34586,85},{34591,85}});
        check(paired.size()==2 && paired[0].sites.size()==6 && paired[1].sites.size()==6 &&
              paired[0].sites.back().lba==34586 && paired[1].sites.front().lba==34405,
              "interleaved marks at different angles retain both six-site rotation patterns");
        check(Find({{110,12},{129,28},{158,4}}).empty() &&
              Find({{110,12},{120,12},{130,12},{140,12}}).empty() &&
              Find({{110,12},{129,28},{158,4},{186,61}}).empty(),
              "short, fixed-slot and off-phase patterns do not trigger a rotation warning");
        const auto baseline=optical(Servo::Live);
        const auto reads=dev.ihas.qReads.size();
        // Each pass starts with a 54-sector lead. The mock advances only
        // 32 sectors, so it needs one reset and fresh anchor on each pass.
        check(baseline.complete() && quietRetries(baseline,3) && baseline.has("(0 jitter, 3 positioning)") &&
              reads==3*(20*2+2) && dev.ihas.positions==3*(20*2+1),
              "three actual positioning retries exclude the scheduled optical reads");
        const auto qRetry=optical(Servo::QRetry);
        check(qRetry.complete() && quietRetries(qRetry,4) && qRetry.has("(0 jitter, 1 formatted Q, 3 positioning)") &&
              dev.ihas.qReads.size()==reads+1 && dev.ihas.qReads[0]==dev.ihas.qReads[1],
              "repeating a 32-sector formatted Q anchor counts once");
        const auto shifted=optical(Servo::RepeatQRetry);
        check(shifted.complete() && dev.shiftedOpticalQ && dev.ihas.qReads.size()==reads+1 &&
              quietRetries(shifted,4) && shifted.has("(0 jitter, 1 formatted Q, 3 positioning)") &&
              shifted.normal.find("# optical=0 . 7 0 3 0")!=std::string::npos,
              "a repeated 75-sector Q packet counts once without adding a fourth vote");
        const auto reposition=optical(Servo::FirstPositionOld);
        check(reposition.complete() && quietRetries(reposition,4) && reposition.has("(0 jitter, 4 positioning)") &&
              dev.ihas.qReads.size()==reads+2,
              "an optical reset and fresh anchor count as one positioning retry");
        auto o=optical(Servo::SilentRun);
        check(quietRetries(o,4) && o.has("(0 jitter, 1 raw Q, 3 positioning)"),
              "an optical raw Q retry contributes to the final count without a per-block message");
        check(o.complete() && o.has("Silent end (1)  0:12") && o.has("0x6C warning 0:11 - 0:13") &&
              o.has("Silent-end peaks within warning 0:12") && o.has("  Optic  ") && o.has("  Q CRC  ") &&
              o.normal.find("# optical=900 D 7 7 3 1 900")!=std::string::npos &&
              o.normal.find("# span=1 900 1 210:")!=std::string::npos && !dev.ihas.switched && !dev.ihas.enabled,
              "a silent jitter peak preserves D, the verified silent endpoint and same-address Q failures");
        check(o.complete() && dev.ihas.rawReads && o.has("Likely disc-local disturbance") && o.has("L likely disc-local") &&
              o.has("  Raw PW ") && o.normal.find("# raw_pw=825 1050 disc_local 9 3 0 ")!=std::string::npos &&
              o.normal.find("# raw_second=900 event 4 12 3 900:50:96:15")!=std::string::npos,
              "menu 31 checks raw symbols after cleanup and reports disc evidence even during silence");
        check(o.normal.find("# raw_toc=1500 0 975\n")!=std::string::npos &&
              !o.has("\n  Match  ") && o.has("Menu 33 comparison skipped"),
              "no matches inferred from a previous invalid sweep");
        const std::string peer=
            "# completed=true\n# drive=ATAPI iHAS124 F CL9P\n# raw_toc=1500 0 975\n"
            "# q_sectors_traversed=1500\n# q_sectors_planned=1500\n"
            "# raw_pw=900 1125 inconclusive 3 1 1 1 Check\n"
            "# raw_second=825 control 4 4 1 825:50:96:15\n"
            "# raw_second=900 event 4 12 3 900:50:96:7 907:50:51:15 926:51:96:15\n"
            "# raw_second=975 event 4 0 0\n# raw_second=1050 event 4 0 0\n"
            "# optical=900 D 7 7 3 1 900\n# optical=975 D 7 7 3 0\n# optical=1050 D 7 7 3 0\n"
            "host_start_lba,q_sectors,q_matches,first_q_lba\n0,1500,1490,0\n";
        auto cross=optical(Servo::SilentRun,S::PeakQuiet,peer);
        check(cross.complete() && cross.has("1 exact match in 2 shared s") &&
              cross.has("Menu 31 = 6   Menu 33 = 3") && cross.has("\n     Match  ") &&
              cross.text.find("\n  Match  "+std::string(12,' ')+"10")!=std::string::npos &&
              cross.has("Silent end (1)") && cross.normal==o.normal,
              "menu 31 aligns only shared event seconds and matches both slots regardless of visit masks");

        auto parse=[](const std::string& csv,const std::vector<Cl9pTrackCheck>& verified={}) {
            std::istringstream stream(csv);
            Cl9pCompare::Peer other;
            if (!other.Parse(stream,false,1500,"1500 0 975",verified)) return -1;
            return int(other.rows.size());
        };
        auto edited=[&](const std::string& from,const std::string& to) {
            auto copy=peer;
            copy.replace(copy.find(from),from.size(),to);
            return copy;
        };
        check(parse(edited("825:50:96:15","825:50:96:3"))<0 &&
              parse(edited("825 control","900 control"))<0 &&
              parse(edited("control 4 4 1","control 4 4 0"))<0,
              "malformed or overlapping raw comparison controls invalidate matching");
        check(parse(edited("3 1 1 1 Check","3 1 0 1 Check"))<0 &&
              parse(edited("3 1 1 1 Check","3 1 1 2 Check"))<0 &&
              parse(edited("3 1 1 1 Check","3"))<0,
              "require complete raw summaries consistent with their control rows");
        check(parse(edited("900 D 7 7 3 1 900","900 D"))<0 &&
              parse(edited("900 D 7 7 3 1 900","900 D 7 7 3 1 901"))<0 &&
              parse(edited("3 1 1 1 Check","3 1 1 1oops Check"))<0 &&
              parse(edited("900 D 7 7","900 D 7 1"))<0,
              "incomplete warning, wrong Q evidence and malformed control counts cannot authorize matches");
        check(parse(edited("completed=true","completed=false"))<0 && parse(peer.substr(0,peer.size()-4))<0 &&
              parse(edited("900:50:96:7","900:50:96:3"))<0 && parse(edited("907:50","900:50"))<0 &&
              parse(edited("907:50","975:50"))<0 && parse(edited("900 event 4","900 event 3"))<0 &&
              parse(edited("975 event","975 control"))<0,
              "incomplete exports, weak masks, duplicate or misplaced sites and missing visits cannot match");
        auto old=edited("# raw_toc=1500 0 975\n",
            "# track_1=start 0 end_exclusive 975 paired 975 c2 0 pcm_diff 0 disputed 0 tail20 975 reference 1 "
            "result verified v1 0000aabb v2 0000ccdd confidence1 1 confidence2 0\n");
        Cl9pTrackCheck verified;
        verified.number=1;verified.end=verified.paired=975;verified.calculated=verified.reference=true;
        verified.v1=0xaabb;verified.v2=0xccdd;verified.confidence2=3;
        check(parse(old)==0 && parse(old,{verified})==1,
              "a pre-TOC log requires the same verified track checksums and limits to cover the entire second");
        ++verified.v2;
        check(parse(old,{verified})==0,"a different v2 checksum invalidates legacy matches even with identical v1");
        check(o.complete() && o.normal.find("# track_2=")!=std::string::npos && dev.cl9p.compactSectors==1500 &&
              !dev.ihas.measurements && dev.ihas.enables==1 && dev.ihas.disables==1,
              "a sustained disturbance reaching the next track checks both tracks once after PLDS cleanup");
        o=optical(Servo::SilentRun,S::PeakC2);
        check(o.complete() && o.has("C2 or audio mismatch (1)") && o.has("Repeatable optical disturbance") &&
              !o.has("Silent end (1)") && o.normal.find(",read_warning,24.0,76,1,1")!=std::string::npos,
              "the optical warning and a real compact C2 pointer remain independently visible");
        o=optical(Servo::WrongSlot,S::PeakAudio);
        check(o.complete() && !dev.ihas.enables && o.has("Optical checks unavailable") &&
              o.normal.find("# optical=")==std::string::npos && dev.cl9p.compactSectors==975,
              "an incompatible monitor skips only optical checks, leaving non-silent track verification intact");
        o=optical(Servo::RescanStale);
        check(o.complete() && o.normal.find("# optical=900 ? 0 0 3 0")!=std::string::npos &&
              !dev.cl9p.trackReads && !o.has("Repeatable optical disturbance"),
              "stale positions remain unverified even with all Q passes");
        o=optical(Servo::Cancel);
        check(o.status==2 && o.preserved() && !dev.ihas.enabled && dev.ihas.disables==1 &&
              !o.has("100.0%") && o.partial.find("# optical=")==std::string::npos,
              "cancellation during optical setup restores temporary mode and cannot publish optical results");
        o=optical(Servo::RestoreFailure);
        check(o.status==1 && o.preserved() && o.partial.empty() && !o.has("100.0%") && !dev.cl9p.trackReads,
              "failed PLDS cleanup blocks publication and subsequent audio reads");
    }
    live=review(S::PeakAudio);
    check(live.complete() && live.has("S silent end") && live.has("Recheck outside silence (1)  0:12") &&
          live.normal.find(",review,24.0,76,0,0,0,0,76")!=std::string::npos,
          "one nonzero channel at the +6 corrected endpoint prevents the silence label");
    {
        DiscInfo d=plain(1200);
        track(d,2,1200,1499);
        d.accurateRipLookupAttempted=true;
        // Independently construct the expected +6 aligned PCM. The last
        // sector of track one needs bytes from track two.
        std::vector<std::vector<BYTE>> pcm(1200,std::vector<BYTE>(2352));
        for (DWORD i=0;i<1200;++i) {
            if (i<900 || i>=976) pcm[i][3]=BYTE(1+i%173);
            pcm[i][2328]=i+1<900 || i+1>=976 ? BYTE(1+(i+1)%193) : (i+1<973 ? 17 : 0);
            if (i+1==975) pcm[i][2348+3]=1;
        }
        uint32_t a=0,b=0;
        check(AccurateRip::CalculateCRCs(pcm,1,2,a,b) && a && b && a!=b,"two independent track reference variants");
        d.accurateRipPressings={{{15,a,0,false},{}},{{27,b,0,false},{}}};
        auto ok=cl9p(S::PeakAudio,d);
        check(ok.complete() && ok.has("AR match  v1 15  v2 27") && ok.has("C2 0/1200") &&
              ok.has("C2 clear and AccurateRip verified (1)  0:12") &&
              ok.normal.find(",verified,1\n")!=std::string::npos && dev.cl9p.offsetLba==1200 &&
              dev.cl9p.compactSectors==1200 && ok.has("AccurateRip matched 1/2 tracks") &&
              ok.has("AR unavailable  C2 not requested"),
              "unreferenced quiet track is reported separately with no redundant C2 read");
        ok=cl9p(S::PeakAudio,d,Case::Cdr);
        check(ok.complete() && ok.has("AR match  v1 15  v2 27") && dev.cl9p.firstCompactLba==0 &&
              dev.cl9p.compactSectors==1200,"a CD-R starting at LBA zero never requests a preceding sector");
        {
            auto all=d;
            std::vector<std::vector<BYTE>> last(300,std::vector<BYTE>(2352));
            for (DWORD i=1200;i<1500;++i) {
                last[i-1200][3]=BYTE(1+i%173);
                if (i<1499) last[i-1200][2328]=BYTE(1+(i+1)%193);
            }
            uint32_t v1=0,v2=0;
            check(AccurateRip::CalculateCRCs(last,2,2,v1,v2) && v1 && v2,
                  "last-track reference includes the final track exclusions");
            all.accurateRipPressings={{{15,a,0,false},{21,v1,0,false}},
                                      {{27,b,0,false},{62,v2,0,false}}};
            auto full=cl9p(S::PeakAudio,all,Case::Cdr);
            check(full.complete() && full.has("AccurateRip matched 2/2 tracks") &&
                  full.has("AR match  v1 21  v2 62") && dev.cl9p.compactSectors==1501 &&
                  full.normal.find("# track_2=start 1200 end_exclusive 1500 paired 300")!=std::string::npos &&
                  full.normal.find(",verified,1\n")!=std::string::npos,
                  "a peak on track 1 also verifies the quiet final CD-R track without changing peak attribution");
            auto flat=seconds(S::Good,all);
            check(flat.complete() && flat.has("No local rises") && flat.has("AccurateRip matched 2/2 tracks") &&
                  flat.has("AR match  v1 21  v2 62") && dev.cl9p.triggers==20 &&
                  dev.cl9p.audioReads==0 && dev.cl9p.compactSectors==1500 &&
                  flat.normal.find("# track_2=start 1200 end_exclusive 1500 paired 300")!=std::string::npos,
                  "peak-free jitter/beta scan verifies and reports the entire disc exactly once");
            ++all.accurateRipPressings[0][1].checksum;
            ++all.accurateRipPressings[1][1].checksum;
            all.accurateRipPressings[0][0].hasFrame450Checksum=true;
            auto partial=cl9p(S::Good,all);
            check(partial.complete() && partial.has("AccurateRip matched 1/2 tracks") &&
                  partial.has("AR no match") && partial.normal.find("result ar_no_match")!=std::string::npos &&
                  dev.cl9p.compactSectors==1500,
                  "jitter-only reports a bad final track even with no peaks");
            all.accurateRipPressings.clear();
            auto missing=seconds(S::Good,all);
            check(missing.complete() && missing.has("AR unavailable") && !dev.cl9p.trackReads &&
                  missing.normal.find("# track_2=start 1200 end_exclusive 1500 paired 0")!=std::string::npos,
                  "no peaks and no database records report unavailable tracks without reading the disc again");
        }
        {
            // Copied CD-R. Track 2 alone is affected. Its reference is the
            // unshifted audio, so the +6 capture needs six frames of track 1.
            DiscInfo copy=plain(300);
            track(copy,2,300,1199);
            track(copy,3,1200,1499);
            copy.accurateRipLookupAttempted=true;
            std::vector<std::vector<BYTE>> raw(900,std::vector<BYTE>(2352));
            for (DWORD i=300;i<1200;++i) {
                auto& row=raw[i-300];
                if (i<900 || i>=976) {
                    row[0]=BYTE(1+i%193);
                    row[27]=BYTE(1+i%173);
                } else if (i<973) row[0]=17;
                else if (i==975) row[23]=1;
            }
            uint32_t v1=0,v2=0;
            check(AccurateRip::CalculateCRCs(raw,2,3,v1,v2) && v1 && v2 && v1!=v2,
                  "copied CD-R has distinct full-track reference checksums");
            const uint32_t probe=uint32_t(raw[450][0])+(uint32_t(raw[450][27])<<24)*7u;
            copy.accurateRipPressings={{{},{26,v1,probe,true},{}},{{},{61,v2,probe,true},{}}};
            auto verified=cl9p(S::PeakAudio,copy,Case::Cdr);
            check(verified.complete() && verified.has("AR match  v1 26  v2 61") &&
                  verified.normal.find("# track_2=start 300 end_exclusive 1200 paired 900")!=std::string::npos &&
                  verified.normal.find("confidence1 26 confidence2 61 verification_offset -6")!=std::string::npos &&
                  verified.normal.find(",verified,2\n")!=std::string::npos && dev.cl9p.compactSectors==901,
                  "menu 31 uses shared AccurateRip search with original track index and unselected neighbours");
            copy.accurateRipPressings={{{},{26,v1+1,probe,true},{}}};
            auto wrong=cl9p(S::PeakAudio,copy,Case::Cdr);
            check(wrong.complete() && wrong.normal.find(",ar_no_match,2\n")!=std::string::npos &&
                  !wrong.has("AR match  v"),"a matching Frame450 cannot certify a mismatched full track");
            copy.accurateRipPressings={{{},{26,v1,0,false},{}}};
            auto limited=cl9p(S::PeakAudio,copy,Case::Cdr);
            check(limited.complete() && limited.has("AR incomplete") &&
                  limited.normal.find(",unverified,2\n")!=std::string::npos &&
                  !limited.has("AR no match"),"no usable probe leaves a failed direct match inconclusive");

            // A peak crosses INDEX 01. Track 2 is shorter than 451 sectors
            // and has no probe, so both must use the shift found by track 1.
            auto split=plain(916);
            track(split,2,916,1199);
            track(split,3,1200,1499);
            split.accurateRipLookupAttempted=true;
            std::vector<std::vector<BYTE>> first(300,std::vector<BYTE>(2352));
            for (DWORD i=0;i<300;++i) {
                first[i][0]=BYTE(1+i%193);
                first[i][27]=BYTE(1+i%173);
            }
            first.insert(first.end(),raw.begin(),raw.begin()+616);
            std::vector<std::vector<BYTE>> second(raw.begin()+616,raw.end());
            uint32_t firstCrc=0,secondCrc=0,other=0;
            check(AccurateRip::CalculateCRCs(first,1,3,firstCrc,other) &&
                  AccurateRip::CalculateCRCs(second,2,3,secondCrc,other),
                  "cross-track reference includes the short second track without final-track exclusions");
            const auto firstProbe=uint32_t(first[450][0])+(uint32_t(first[450][27])<<24)*7u;
            split.accurateRipPressings={{{21,firstCrc,firstProbe,true},{22,secondCrc,0,false},{}}};
            auto shared=cl9p(S::PeakLaterStart,split,Case::Cdr);
            check(shared.complete() && shared.has("AR match  v1 21") && shared.has("AR match  v1 22") &&
                  shared.normal.find(",verified,1|2\n")!=std::string::npos,
                  "a single shared offset verifies both tracks even when one has no Frame450 probe");
            ++split.accurateRipPressings[0][1].checksum;
            auto damaged=cl9p(S::PeakLaterStart,split,Case::Cdr);
            check(damaged.complete() && damaged.has("AR match  v1 21") && !damaged.has("AR match  v1 22") &&
                  damaged.normal.find(",ar_no_match,1|2\n")!=std::string::npos,
                  "diagnostic offset preserves one real match and marks the overlapping peak as mismatched");
        }
        for (auto scenario:{S::PeakStart,S::PeakLaterStart}) {
            const DWORD start=scenario==S::PeakStart ? 900 : 916;
            auto boundary=plain(start);
            track(boundary,2,start,1199);
            track(boundary,3,1200,1499);
            boundary.accurateRipLookupAttempted=true;
            auto reference=[&](DWORD from,DWORD to,int number) {
                std::vector<std::vector<BYTE>> audio(pcm.begin()+from,pcm.begin()+to);
                uint32_t v1=0,v2=0;
                check(AccurateRip::CalculateCRCs(audio,number,3,v1,v2) && v1,"boundary test reference");
                return v1;
            };
            boundary.accurateRipPressings={{{12,reference(0,start,1),0,false},
                                            {13,reference(start,1200,2),0,false},{}}};
            auto result=cl9p(scenario,boundary,Case::Cdr);
            check(result.complete() && dev.cl9p.peakCrossings==1 && dev.cl9p.audioReads==10 &&
                  result.normal.find(",76,0,0,0,0,76,verified,")!=std::string::npos &&
                  result.normal.find("# track_2=start "+std::to_string(start))!=std::string::npos &&
                  result.has("AR match  v1 13"),
                  scenario==S::PeakStart ? "peak starting at CD-R INDEX 01 gets all 76 sectors and a verified track" :
                      "later peak batch at CD-R INDEX 01 excludes repeated sector and verifies both tracks");
        }
        {
            auto gap=d;
            gap.tracks[0].startLBA=gap.tracks[0].index01LBA=32;
            gap.rawTocEntries={{1,32,1199},{2,1200,1499}};
            // Same disc audio, but only INDEX 01 onward belongs to the track.
            std::vector<std::vector<BYTE>> first(pcm.begin()+32,pcm.end());
            uint32_t v1=0,v2=0;
            check(AccurateRip::CalculateCRCs(first,1,2,v1,v2) && v1 && v1!=a,"distinct reference after a 32-sector pregap");
            gap.accurateRipPressings={{{15,v1,0,false},{}}};
            auto result=runMeasurement<JitterMenuOperation>(Case::CdrPreset,gap,IhasServoDevice::S::None,
                                                           S::PeakAudio,Cl9pBetaCadence::PerSecond);
            check(result.complete() && result.has("20/20 verified") && dev.cl9p.Restored() &&
                  result.normal.find("# optical=900 . 7 0 3 0")!=std::string::npos &&
                  result.normal.find("# raw_toc=1500 32 1200\n")!=std::string::npos &&
                  result.normal.find("# track_1=start 32 end_exclusive 1200 paired 1168 ")!=std::string::npos &&
                  result.normal.find(",verified,1\n")!=std::string::npos && dev.cl9p.offsetLba==1200 &&
                  dev.cl9p.firstCompactLba==31 && dev.cl9p.compactSectors==1169 &&
                  result.has("C2 0/1168") && result.has("AR match  v1 15"),
                  "CD-R transfer crosses INDEX 01 but excludes the preceding sector from track C2 and AccurateRip");
            auto rom=cl9p(S::PeakAudio,gap,Case::Control);
            check(rom.complete() && rom.has("AR match  v1 15") && dev.cl9p.firstCompactLba==32 &&
                  dev.cl9p.compactSectors==1168,"pressed CD with a pregap starts C2 reads exactly at INDEX 01");
            for (auto scenario:{S::PrefixPlain,S::PrefixExtended,S::PrefixCompact}) {
                auto fallback=cl9p(scenario,gap,Case::Cdr);
                check(fallback.complete() && dev.cl9p.prefixErrors==1 && dev.cl9p.directAttempts==1 &&
                      quietRetries(fallback,4) && fallback.has("(0 jitter, 1 CD-R audio, 3 positioning)") &&
                      dev.cl9p.firstCompactLba==32 && dev.cl9p.compactSectors==1168 &&
                      fallback.has("C2 0/1168") && fallback.has("AR match  v1 15") &&
                      fallback.normal.find(",verified,1\n")!=std::string::npos,
                      "one direct CD-R read recovers an unreadable prefix without counting sectors twice");
            }
            for (auto scenario:{S::PrefixBoth,S::PrefixShort,S::PrefixDeferred,S::PrefixFailedData}) {
                auto failed=cl9p(scenario,gap,Case::Cdr);
                const bool both=scenario==S::PrefixBoth;
                check(failed.complete() && dev.cl9p.prefixErrors==(both ? 2 : 1) &&
                      dev.cl9p.directAttempts==(both ? 1 : 0) && !dev.cl9p.compactSectors &&
                      failed.normal.find(",unverified,1\n")!=std::string::npos,
                      "a second failure, short transfer, failed transfer with data or deferred error ends the CD-R boundary check");
            }
            auto stopped=cl9p(S::PrefixCancel,gap,Case::Cdr);
            check(stopped.status==2 && stopped.preserved() && !dev.cl9p.directAttempts,
                  "cancel at a CD-R boundary prevents the fallback read");
            auto swapped=cl9p(S::PrefixChange,gap,Case::Cdr);
            check(swapped.status==1 && !swapped.hasTOC && swapped.preserved() && !dev.cl9p.directAttempts,
                  "disc change at a CD-R boundary prevents the fallback read");
            JitterResult edge;
            edge.totalSectors=1500;
            auto& sample=edge.samples.emplace_back();
            sample.sectors=75;
            sample.peak.emplace().pairedSectors=76;
            Cl9pJitter::SelectTracks(gap,edge);
            check(edge.trackChecks.size()==2 && edge.trackChecks[0].first==32 &&
                  edge.trackChecks[0].readWithoutReference && !edge.trackChecks[1].readWithoutReference,
                  "all tracks retain original TOC starts while the pregap peak requires C2 on track 1");
            if (!edge.trackChecks.empty()) {
                auto& t=edge.trackChecks[0];
                t.paired=t.end-t.first;
                t.reference=t.calculated=true;
                t.confidence1=15;
                check(Cl9pJitter::ResultMark(edge,sample)==PeakMark::Unknown,
                      "a matching track cannot verify the portion of a peak in the leading pregap");
                t.c2=1;
                check(Cl9pJitter::ResultMark(edge,sample)==PeakMark::Warning,
                      "partial track coverage cannot hide a read warning");
            }
            gap.rawTocEntries[0].originalStartLBA=0;
            result=cl9p(S::PeakAudio,gap,Case::Cdr);
            check(result.complete() && result.has("Optical checks unavailable") && !dev.ihas.enables &&
                  !dev.cl9p.trackReads && result.normal.find("# raw_toc=")==std::string::npos,
                  "a rewritten track 1 start still blocks optical and full-track checks");
        }
        auto warning=cl9p(S::TrackC2,d);
        check(warning.complete() && warning.has("C2 1/1200") && warning.has("AR match") &&
              warning.has("C2 or audio mismatch (1)") && warning.normal.find(",read_warning,1\n")!=std::string::npos,
              "one real compact pointer anywhere on track overrides both matching checksums");
        auto tail=cl9p(S::TrackTail,d);
        check(tail.complete() && tail.has("Unconfirmed 0x20 1200") && tail.has("C2 0/1200") &&
              tail.has("AR match"),"isolated extended trailer remains visible without a false warning");
        auto diff=cl9p(S::TrackDifferent,d);
        check(diff.complete() && diff.has("Audio differences 1") && diff.has("AR incomplete") &&
              diff.has("C2 or audio mismatch (1)"),"contradictory audio vetoes track verification");
        auto dispute=cl9p(S::TrackDispute,d);
        check(dispute.complete() && dispute.has("Disputed 1") && dispute.has("AR match") &&
              dispute.has("Unverified (1)"),"unresolved extended evidence cannot earn a verified marker");
        for (auto scenario:{S::TrackShort,S::TrackBoundary}) {
            auto shortRead=cl9p(scenario,d);
            check(shortRead.complete() && shortRead.has("AR incomplete") && shortRead.has("Unverified (1)") &&
                  shortRead.normal.find(",unverified,1\n")!=std::string::npos &&
                  !shortRead.has("AR match  v"),"short paired or offset read leaves the track unverified");
        }
        auto cancel=cl9p(S::TrackCancel,d);
        check(cancel.status==2 && cancel.preserved() && !cancel.has("100.0%"),"cancel during full track read prevents publication");
        auto change=cl9p(S::TrackChange,d);
        check(change.status==1 && change.preserved() && !change.hasTOC && change.partial.empty(),
              "media change during track check invalidates all results");
        d.accurateRipPressings={{{12,a+1,b,true},{}}};
        auto bad=cl9p(S::PeakAudio,d);
        check(bad.complete() && bad.has("AR no match at +6") && bad.has("No AccurateRip match (1)") &&
              bad.normal.find(",ar_no_match,1\n")!=std::string::npos,"sector 450 cannot verify audio");
        d.accurateRipPressings={{{0,a,b,true},{}},{{11,0,a,true},{}},{{22,b,0,false}}};
        auto none=cl9p(S::PeakAudio,d);
        check(none.complete() && none.has("AR unavailable") && none.has("C2 0/1200") &&
              !dev.cl9p.offsetLba,"no usable references still permits complete C2 checking");
        d.accurateRipPressings={{{24,b,0,false},{}}};
        auto one=cl9p(S::PeakAudio,d);
        check(one.complete() && one.has("AR match  v2 24") && one.has("C2 clear and AccurateRip verified"),
              "a single version match verifies with its own confidence");
        JitterResult r;
        r.totalSectors=1500;
        for (DWORD lba:{1050UL,1125UL,1175UL}) {
            auto& row=r.samples.emplace_back();
            row.lba=lba;
            row.sectors=75;
            row.peak.emplace().pairedSectors=76;
        }
        Cl9pJitter::SelectTracks(d,r);
        check(r.trackChecks.size()==2 && r.trackChecks.front().number==1 && r.trackChecks.back().number==2,
              "overlapping peaks deduplicate tracks and include both sides of a TOC crossing");
        auto& t=r.trackChecks[0];
        t.paired=1200; t.reference=t.calculated=true; t.confidence1=4;
        r.trackChecks[1].c2=1;
        check(Cl9pJitter::ResultMark(r,r.samples[1])==PeakMark::Verified &&
              Cl9pJitter::ResultMark(r,r.samples[2])==PeakMark::Warning,
              "a crossing peak inherits the worse track, the adjacent peak does not");
    }
    live=review(S::PeakC2);
    check(live.complete() && live.has("C2 or audio mismatch (1)") && !live.has("Silent end (1)") &&
          live.normal.find(",read_warning,24.0,76,1,1,0,0,75")!=std::string::npos,
          "a compact 0x20 C2 pointer overrides the quiet audio at the peak");
    live=review(S::PeakMismatch);
    check(live.complete() && live.has("C2 or audio mismatch (1)") &&
          live.normal.find(",read_warning,24.0,76,,0,1,0,76")!=std::string::npos,
          "inconsistent PCM cannot qualify a peak as silent");
    live=review(S::PeakPlainMismatch);
    check(live.complete() && live.has("C2 or audio mismatch (1)") &&
          live.normal.find(",read_warning,24.0,76,,0,1,0,76")!=std::string::npos,
          "the positioning read must also agree with both C2 audio reads");
    live=review(S::PeakDisputed);
    check(live.complete() && live.has("Unverified (1)") &&
          live.normal.find(",unverified,24.0,76,1,0,0,1,75")!=std::string::npos,
          "other extended bitmap disagreements remain unverified");
    live=review(S::PeakShort);
    check(live.complete() && live.has("Unverified (1)") &&
          live.normal.find(",unverified,24.0,64,")!=std::string::npos,
          "short C2 read cannot classify a window as silent");
    live=review(S::PeakLast);
    check(live.complete() && live.has("Unverified (1)") &&
          live.normal.find(",unverified,24.0,75,")!=std::string::npos,
          "offset inspection never reads into the lead-out");
    live=review(S::PeakChange);
    check(live.status==1 && !live.hasTOC && live.preserved() && live.partial.empty() &&
          !live.has("100.0%") && dev.cl9p.audioReads==1,"medium change vetoes peak publication");
    live=review(S::PeakCancel);
    check(live.status==2 && live.preserved() && !live.partial.empty() && !live.has("100.0%") &&
          dev.cl9p.audioReads==1,"cancellation during peak read keeps the previous complete report");
    Accessibility::enabled=true;
    for (S s:{S::EmptyAlways,S::LateBusyAlways,S::LateBusyThenEmpty}) {
        live=seconds(s);
        check(live.status==1 && live.preserved() && dev.cl9p.starts==3 && !dev.cl9p.details &&
              !dev.cl9p.triggers && !dev.cl9p.running && !live.has("100.0%"),
              "three-attempt budget is shared across endpoint and empty retries "+std::to_string(int(s)));
    }
    for (S s:{S::EmptyCancel,S::EmptyChange,S::LateBusySpeed,S::LateBusyCancel,S::FarBusy}) {
        live=seconds(s);
        check(live.status==((s==S::EmptyCancel || s==S::LateBusyCancel) ? 2 : 1) &&
              live.preserved() && !dev.cl9p.running && !dev.cl9p.triggers && !dev.cl9p.details &&
              dev.cl9p.starts==1 && (s!=S::EmptyChange || !live.hasTOC),
              "cancel, media or speed changes and large overruns veto retries "+std::to_string(int(s)));
    }
    live=seconds(S::LateBusy);
    check(live.complete() && dev.cl9p.starts==4 && dev.cl9p.summaries==3 && dev.cl9p.details==3 &&
          dev.cl9p.triggers==3 && dev.cl9p.Restored() && quietRetries(live,1),
          "one-second overrun observed while busy drains before fresh measurement");
    live=seconds(S::LateOnce);
    check(live.complete() && dev.cl9p.starts==4 && dev.cl9p.triggers==3 && dev.cl9p.details==3 &&
          dev.cl9p.Restored(),"discard a late interval before beta and repeat only its requested second");
    live=seconds(S::BetaStale,plain(75));
    check(live.complete() && live.has("Beta n/a") && live.has("0/1 verified") &&
          live.normal.find(",,,,,,\n")!=std::string::npos && dev.cl9p.Restored(),
          "a stale snapshot stays blank in per-second mode");
    live=seconds(S::CancelLater);
    check(live.status==2 && live.preserved() && dev.cl9p.triggers==1 && dev.cl9p.Restored() &&
          live.partial.find("# samples=1\n")!=std::string::npos &&
          live.partial.find(",3,4667,443,-63,-445,13.9404")!=std::string::npos &&
          live.partial.find("75,913,")==std::string::npos,
          "cancelling the next CD second saves only the previous verified pair");
    live=seconds(S::BetaRestore);
    check(live.status==1 && live.preserved() && live.partial.empty() && dev.cl9p.starts==1 &&
          live.has("beta control restoration"),"stop on a failed per-second beta restore");
    live=cl9p(S::EmptyOnce);
    check(live.complete() && dev.cl9p.starts==6 && dev.cl9p.details==5 && !dev.cl9p.writes &&
          live.normal.find("150,908,0,5,2,2,4,1,1,11,11,")!=std::string::npos,
          "jitter only retries a missing second without repeating the earlier samples");
    for (S scenario:{S::Busy,S::OtherRate,S::BadMean,S::BadPeak,S::BadCount,S::WrongEnd,
                    S::Duplicate,S::Short,S::BadFrame,S::LostMarker,S::SpeedChanged}) {
        live=cl9p(scenario);
        check(live.status==1 && live.preserved() && live.partial.empty() && !dev.sets &&
              !live.has("100.0%") && ((scenario!=S::Busy && scenario!=S::OtherRate) || !dev.cl9p.starts),
              "CL9P fails closed on invalid state or evidence "+std::to_string(int(scenario)));
    }
    live=cl9p(S::PreviousAbort,plain(75));
    check(live.complete() && dev.cl9p.polls==5 && dev.cl9p.starts==1 && live.has("stable stopped"),
          "CL9P can start after a confirmed previous abort");
    live=cl9p(S::AbortOnce,plain(75));
    check(live.complete() && dev.cl9p.starts==2 && dev.cl9p.details==1 && dev.cl9p.summaries==1 &&
          quietRetries(live,1) && live.normal.find("0,913,")!=std::string::npos,
          "CL9P retries a stable abort with fresh data only");
    for (auto scenario:{S::AbortAlways,S::AbortChange,S::AbortSpeed}) {
        live=cl9p(scenario);
        check(live.status==1 && live.preserved() && live.partial.empty() && !dev.cl9p.summaries &&
              !dev.cl9p.details && dev.cl9p.starts==(scenario==S::AbortAlways ? 3 : 1) &&
              (scenario!=S::AbortChange || !live.hasTOC),
              "persistent aborts, changed media or rates cannot yield CL9P data "+std::to_string(int(scenario)));
    }
    live=cl9p(S::LateOnce,plain(75));
    check(live.complete() && quietRetries(live,1) && dev.cl9p.starts==2 &&
          dev.cl9p.summaries==1 && dev.cl9p.details==1 && live.normal.find("0,913,")!=std::string::npos,
          "a clean one-second end mismatch is discarded before fetching fresh CL9P data");
    live=cl9p(S::LateReread,plain(150));
    check(live.complete() && dev.cl9p.starts==3 && dev.cl9p.summaries==2 && dev.cl9p.details==2 &&
          live.normal.find("75,908,0,4,2,1,3,1,1,11,11,")!=std::string::npos,
          "a late second request must pass its own fresh end, count and summary checks");
    live=cl9p(S::WrongEnd);
    check(live.status==1 && dev.cl9p.starts==3 && !dev.cl9p.summaries && !dev.cl9p.details &&
          live.preserved() && live.partial.empty(),"persistent wrong endpoints stop after two retries");
    live=cl9p(S::FailLater,plain(70*75));
    check(live.status==1 && live.preserved() && live.partial.starts_with("# completed=false") &&
          live.partial.find("# samples=1\n")!=std::string::npos && !live.has("100.0%"),
          "a failed CL9P interval preserves the previous file and publishes only verified seconds");
    live=cl9p(S::Cancel);
    check(live.status==2 && live.preserved() && dev.cl9p.polls==3 && !dev.cl9p.running &&
          !dev.cl9p.summaries && !dev.cl9p.details && !live.has("Could not verify CL9P"),
          "CL9P cancellation drains status and verifies speed without collecting cancelled data");
    live=cl9p(S::CancelLater,plain(130*75));
    check(live.status==2 && live.preserved() && dev.cl9p.starts==2 && !dev.cl9p.running &&
          dev.cl9p.summaries==1 && dev.cl9p.details==1 && !dev.sets && !live.has("Could not verify CL9P") &&
          live.partial.starts_with("# completed=false") && live.partial.find("# samples=1\n")!=std::string::npos &&
          live.partial.find("# reason=Cancelled.")!=std::string::npos && !live.has("100.0%"),
          "CL9P cancellation on the second request saves the first verified sample");
    live=cl9p(S::CancelWrongSpeed,plain(130*75));
    check(live.status==2 && live.preserved() && live.partial.empty() && live.has("Could not verify CL9P") &&
          !dev.sets && dev.cl9p.starts==2 && dev.cl9p.details==1,
          "cancellation still verifies actual rates and withholds partial data on a mismatch");
    live=cl9p(S::Change);
    check(live.status==1 && !live.hasTOC && live.preserved() && dev.cl9p.polls==2 &&
          !dev.cl9p.details,"a media change vetoes CL9P cleanup commands and data publication");
    auto mixed=plain();track(mixed,2,375,449,false);
    live=cl9p(S::Good,mixed);
    check(live.status==1 && live.preserved() && !dev.cl9p.polls,"mixed CDs never start FF");
    live=cl9p(S::Good,plain(),Case::NoIdentity);
    check(live.status==1 && live.preserved() && !dev.cl9p.polls,"CL9P requires a media counter");
    auto unstamped=plain();
    unstamped.mediaIdentity.reset();
    live=cl9p(S::Good,unstamped);
    check(live.status==1 && live.preserved() && !dev.cl9p.polls && !dev.cl9p.starts &&
          live.has("recorded with the TOC"),"a newly available counter cannot certify an unstamped CL9P TOC");
    live=cl9p(S::Good,plain(),Case::Stale);
    check(live.status==1 && !live.hasTOC && live.preserved() && !dev.cl9p.polls,"a stale CL9P TOC is invalidated");
    check(Cl9pJitter::PeakCode(2621)==31 && Cl9pJitter::PeakCode(2622)==0 &&
          Cl9pJitter::PeakCode(3000)==4 && Cl9pJitter::PeakCode(65535)==31,
          "CL99 peak extraction uses bits 11 to 15 of the product");
    live=cl9p(S::PeakWrap);
    check(live.complete() && live.has("2622 near LBA 0") &&
          live.normal.find("0,2622,0,3,2,0,2,1,1,32,0,")!=std::string::npos,
          "CL9P keeps the raw maximum when the summary peak code wraps");
    live=cl9p(S::BadWrappedPeak);
    check(live.status==1 && live.preserved() && live.partial.empty(),"reject an inconsistent high peak code");
    check(Cl9pJitter::Addressable(4799,1) && !Cl9pJitter::Addressable(4799,2) &&
          !Cl9pJitter::Addressable(4800,1),"absolute 79:59 is the final inclusive CD command second");
    live=cl9p(S::Good,plain(80*60*75));
    check(live.status==1 && live.preserved() && !live.has("100.0%") && dev.cl9p.end==4800 &&
          dev.cl9p.starts==4798 && live.partial.starts_with("# completed=false") &&
          live.partial.find("# samples=4798\n")!=std::string::npos &&
          live.partial.find("# trailing_sectors_excluded=150\n")!=std::string::npos &&
          live.partial.find("359775,")!=std::string::npos && live.partial.find("absolute 79:59")!=std::string::npos,
          "80-minute media save a verified partial scan and never request minute 80");

    auto r=run(Case::Control);
    check(r.complete() && dev.trials==1 && dev.polls==5 && dev.probes==1 &&
        dev.addresses.front()==75 && dev.addresses[1]==1 && r.has("DF 1B 80 (16 bytes)"),
        "addressed readback uses a nonzero LBA and a separate 16-byte trial");
    check(r.has("100.0%") && r.has("900 at LBA 0") && r.has("-300 to -2") &&
        r.normal.find("0,900,-300,75,1,")!=std::string::npos && r.normal.find("experimental=true")!=std::string::npos,
        "first interval peak and signed beta remain in report and raw CSV");
    check(dev.read==3520 && dev.write==5280 && !dev.wrongWrite && dev.sets==2,
        "successful scan restores read speed and never changes selected write rate");
    check(r.has("Use Cancel to stop") && !r.has("Ctrl+C") && !r.has("Escape"),
        "instructions match the GUI cancellation control");
    r=run(Case::LegacyAbsolute,plain(1));
    check(r.complete() && dev.polls==1 && dev.chunks==1 && r.has("1/1 sectors"),
        "a single sector at LBA zero can be measured with positioned absolute MSF");
    r=run(Case::Control,plain(1));
    check(r.status==1 && r.preserved() && !dev.sets && dev.addresses.empty(),
        "addressed variant never probes outside a one-sector range to obtain a nonzero address");
    r=run(Case::ZeroPosition);
    check(r.status==1 && r.preserved() && dev.polls==3 && r.partial.empty(),
        "zero position with nonzero counters cannot confirm an addressed read");
    r=run(Case::RejectRestart);
    check(r.status==1 && r.preserved() && !dev.polls && dev.probes==2 && dev.read==3520,
        "failed legacy restart cannot switch protocols or leave a live scan");
    r=run(Case::Legacy);
    check(r.complete() && dev.probes==2 && dev.trials==1 && r.has("DF 1B A2 (12 bytes)"),
        "A1/A2 uses the same exact 12-byte format in probe and scan");
    r=run(Case::Reject);
    check(r.status==1 && r.preserved() && dev.sets==0 && !dev.polls && r.has("05/24/00") &&
        r.has("CDB byte 4 bit 2") && r.has("DF 1B A1") && r.has("DF 1B 80") &&
        r.has("unconfirmed") && r.has("No jitter") && r.has("cannot determine disc quality") && !r.has("not supported"),
        "field rejection records both attempts without claiming missing hardware or changing speeds");
    for(auto test:{Case::Gate,Case::Transient,Case::Deferred,Case::ShortTrial,Case::BadInit,Case::FailProbeHead,Case::NoSense,Case::Pioneer}){
        r=run(test);
        check(r.status==1 && r.preserved() && !dev.sets && dev.heads.empty() &&
            (test==Case::ShortTrial || dev.addresses.empty()) && r.has("unconfirmed"),
            "unavailable or incomplete probe cannot start a sweep or guess a fallback "+std::to_string(int(test)));
    }
    check(run(Case::RecoveredData).complete(),"complete current recovered jitter data remains usable");
    r=run(Case::MalformedInit);
    check(r.status==1 && r.preserved() && dev.addresses.empty(),"malformed sense cannot authorize DF 1B fallback");
    for(auto test:{Case::Short0,Case::Short6,Case::Short11,Case::ShortLegacy,Case::LateEmpty,Case::BadLength80,Case::BadLength12,
                   Case::DeferredData,Case::IncompleteSense,Case::MalformedSense}){
        r=run(test);
        check(r.status==1 && r.preserved() && r.partial.starts_with("# completed=false") &&
            r.partial.find("sectors_covered=225")!=std::string::npos && dev.heads.size()==4,
            "incomplete packet cannot become a terminal zero sample "+std::to_string(int(test)));
    }
    checkAudioPlan<JitterMenuOperation>();
    for(auto test:{Case::Seek,Case::Head,Case::OneChunk}){
        r=run(test);
        check(r.status==1 && r.preserved() && !dev.polls && !r.has("Jitter / Beta Report") &&
            (test!=Case::OneChunk || (r.has("READ CD at LBA 16") && r.has("03/11/00"))),
            "failed scan positioning or head read cannot supply measurements "+std::to_string(int(test)));
    }
    checkMeasurementLifecycle<JitterMenuOperation>();
    dev=Device(Case::Control);
    ScsiDrive a,b;a.Open(L'X');b.Open(L'Y');
    bool done=false;JitterSample sample;
    check(a.SupportsLiteOnJitter(75,449) && a.LiteOnJitterStart(75,449) &&
        b.SupportsLiteOnJitter(5000,5374) && b.LiteOnJitterStart(5000,5374) &&
        a.LiteOnJitterPoll(sample,done) && sample.lba==75 &&
        b.LiteOnJitterPoll(sample,done) && sample.lba==5000,
        "two interleaved drives retain independent cursors");
    a.LiteOnJitterStop();b.Close();
    check(!a.LiteOnJitterPoll(sample,done) && !b.LiteOnJitterPoll(sample,done) &&
        b.Open(L'X') && !b.LiteOnJitterPoll(sample,done),"stopped and reopened drives reject orphan polls");

    OpticalDrive o;JitterResult jr;
    {
        JitterResult stale;
        stale.maxJitterSampleIndex=0;
        std::ostringstream printed;
        auto* previous=std::cout.rdbuf(printed.rdbuf());
        for (auto format:{JitterFormat::LegacyA2,JitterFormat::Cl9pRaw}) {
            stale.format=format;
            o.PrintJitterReport(stale);
        }
        std::cout.rdbuf(previous);
        check(printed.str().find("LBA")==std::string::npos,
              "an empty report with a stale maximum index cannot claim a peak location");
    }
    jr.completed=true;jr.totalSectors=jr.covered=1;
    jr.format=JitterFormat::LegacyA2;
    auto& row=jr.samples.emplace_back();
    row.sectors=1;row.bytes=12;row.packet[2]=2;
    auto target=root/L"prior.csv";std::ofstream(target)<<"keep";
    check(o.SaveJitterLog(jr,(root/L"valid.csv").wstring()),"valid single-row staged report can be saved");
    jr.format=static_cast<JitterFormat>(99);
    check(!o.SaveJitterLog(jr,(root/L"unknown.csv").wstring()),"unknown jitter format cannot be exported as legacy");
    jr.format=JitterFormat::LegacyA2;
    row.bytes=11;
    check(!o.SaveJitterLog(jr,target.wstring()) && contents(target)=="keep",
        "a short packet cannot be exported even when the caller marks the scan complete");
    row.bytes=12;row.sectors=2;
    check(!o.SaveJitterLog(jr,target.wstring()) && contents(target)=="keep",
        "CSV checks row coverage against the completed scan");
    row.sectors=1;
    check(!o.SaveJitterLog(jr,target.wstring(),[]{g_interrupt.SetInterrupted(true);return true;}) &&
        contents(target)=="keep","cancel before atomic replace preserves the prior log");
    g_interrupt.SetInterrupted(false);
    check(!o.SaveJitterLog(jr,target.wstring(),[]{return false;}) && contents(target)=="keep",
        "final identity veto preserves the prior log");
    HANDLE held=CreateFileW(target.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    bool replaced=o.SaveJitterLog(jr,target.wstring());
    if(held!=INVALID_HANDLE_VALUE)CloseHandle(held);
    check(held!=INVALID_HANDLE_VALUE && !replaced && contents(target)=="keep",
        "failed replacement leaves a locked destination intact");
    // Speed policy must cover opening and switching drives, and unwind on cancellation.
    r=run(Case::Reject);
    check(!dev.legacySpeedCalls && !dev.sets && dev.read==3520 && dev.write==5280 &&
          r.has("after seek to LBA 75") && r.has("Readback DF 1B 80 at LBA 75"),
        "failed negotiation leaves both original speeds intact and distinguishes seek from addressed read");
    r=run(Case::EmptyTrial);
    check(r.status==1 && r.preserved() && r.has("DF 1B A1") &&
          r.has("Trial readback DF 1B 80 (16 bytes) at LBA 75 returned 16 bytes") &&
          r.has("No usable position after three readbacks") && dev.trials==3,
        "empty fallback identifies both commands, address, received bytes and failure");
    r=run(Case::InvalidTrial);
    check(r.status==1 && r.has("Trial readback DF 1B 80") && r.has("returned 16 bytes") &&
          r.has("Invalid minute"),"malformed trial keeps the failing variant and payload length");
    r=run(Case::ShortTrial);
    check(r.status==1 && r.has("DF 1B 80 at LBA 75 returned 6 of 16 bytes"),
        "short fallback preserves the actual transfer length");

    check(MenuOutcome::StepOutcome(JitterMenuOperation,1,true)==2 &&
          MenuOutcome::StepOutcome(24,0,true)==2 &&
          MenuOutcome::AfterStep(MenuOutcome::CompletedWithWarnings,0)==MenuOutcome::CompletedWithWarnings,
        "cancellation still affects uncommitted scans and unrelated steps, preserving prior warnings");
    for(bool published:{true,false}){
        int outcome=-1;
        const bool started=GuiWorker::RunAsync([&]{
            GuiWorker::SetOutcome(0,published);
            GuiWorker::RequestCancel();
        },[&](uint64_t,int status){outcome=status;});
        check(started && GuiWorker::WaitAndJoin(5000) && outcome==(published?0:2) && g_interrupt.IsInterrupted(),
            published ? "GUI completion preserves a published report and keeps queued work cancelled" :
                        "GUI publication state does not leak into the next worker");
    }
    g_interrupt.SetInterrupted(false);
    fs::remove_all(root);
    return failures?1:0;
}
