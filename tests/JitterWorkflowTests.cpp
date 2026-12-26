#include "LiteOnMeasurementChecks.h"
#include "../Cl9pJitter.h"

namespace {
Report run(Case test, DiscInfo disc=plain()) {
    return runMeasurement<JitterMenuOperation>(test,std::move(disc));
}
}

int main() {
    root=fs::temp_directory_path()/(L"OptiScan-jitter-"+std::to_wstring(GetCurrentProcessId())+
        L"-"+std::to_wstring(GetTickCount64()));
    if(!fs::create_directory(root))return 2;
    using S=Cl9pJitterDevice::S;
    auto cl9p=[](S scenario,DiscInfo d=plain(),Case test=Case::Control) {
        return runMeasurement<JitterMenuOperation>(test,std::move(d),IhasServoDevice::S::None,scenario);
    };
    auto live=cl9p(S::Good,plain(120*75+10));
    check(live.complete() && live.has("100.0%") && live.has("Beta unavailable") &&
          live.has("120/120") && dev.cl9p.starts==3 && !dev.sets && !dev.seeks &&
          live.normal.find("trailing_sectors_excluded=10")!=std::string::npos &&
          live.normal.find("4275,908,1,0,2,0,2,58,58,11,11,")!=std::string::npos &&
          live.normal.find("jitter,beta")==std::string::npos,
          "CL9P validates absolute minute rollover, paired summary index and fractional tail");
    check(!dev.cl9p.writes,"jitter-only scans never write measurement registers");
    auto beta=[](S scenario,DiscInfo d=plain()) {
        return runMeasurement<JitterMenuOperation>(Case::Control,std::move(d),IhasServoDevice::S::None,scenario,Cl9pBetaCadence::PerMinute);
    };
    live=beta(S::Good,plain(70*75));
    check(live.complete() && live.has("2/2 verified") && dev.cl9p.triggers==2 && dev.cl9p.writes==24 &&
          dev.cl9p.Restored() && live.normal.find(",60,4667,443,-63,-445,13.9404")!=std::string::npos &&
          live.normal.find(",72,3584,400,50,-400,-12.5000")!=std::string::npos,
          "CL9P calculates signed post-interval estimates and verifies restoration");
    live=beta(S::Hole);
    check(live.complete() && dev.cl9p.starts==2 && dev.cl9p.triggers==1 && dev.cl9p.Restored(),
          "a recovery read never generates a second beta snapshot");
    for (S scenario:{S::BetaWrong,S::BetaStale}) {
        live=beta(scenario);
        check(live.complete() && live.has("0/1 verified") && dev.cl9p.Restored() &&
              live.normal.find(",443,-63,-445,")==std::string::npos,"omit invalid or stale beta without manufacturing zero");
    }
    live=beta(S::BetaBadIdle);
    check(live.status==1 && !dev.cl9p.writes && live.preserved(),"unknown initial control state prevents writes");
    for (S scenario:{S::BetaSetup,S::BetaTorn,S::BetaCancel}) {
        live=beta(scenario);
        check(live.status==(scenario==S::BetaCancel ? 2 : 1) && live.preserved() && dev.cl9p.Restored(),
              "restore controls after a failed write, unstable data or cancellation");
    }
    live=beta(S::BetaRestore,plain(70*75));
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
    check(live.has("Jitter - raw readings") && live.has("Beta - experimental estimate (%)") &&
          live.has("range -12.50% to 13.94%"),"accessible reports include both series and signed beta extrema");

    Accessibility::enabled=false;
    live=seconds(S::EmptyOnce,plain(5*75));
    check(live.complete() && live.has("returned no jitter marker") && dev.cl9p.starts==6 &&
          dev.cl9p.summaries==6 && dev.cl9p.details==5 && dev.cl9p.triggers==5 && dev.cl9p.Restored() &&
          live.normal.find("150,908,0,5,2,2,4,1,1,11,11,")!=std::string::npos,
          "empty third second is remeasured with no stale detail or extra beta trigger");
    check(live.has("Jitter - raw readings") && live.has("Beta - experimental estimate (%)") &&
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
          live.has("Beta - experimental estimate (%) - no verified samples."),
          "missing beta is labelled instead of drawing a zero trace");
    live=cl9p(S::Good);
    check(live.complete() && live.has("Jitter - raw readings") && !live.has("Beta - experimental estimate"),
          "jitter-only mode draws only the requested series");
    live=seconds(S::CancelLater);
    check(live.status==2 && live.has("Partial scan - verified disc time") &&
          live.has("Jitter - raw readings") && live.has("Beta - experimental estimate") &&
          live.has("0:01") && !live.has("100.0%"),"partial plots stop at the last verified pair");
    live=seconds(S::BetaRestore);
    check(live.status==1 && !live.has("Jitter - raw readings") && !live.has("Beta - experimental estimate"),
          "failed cleanup cannot display measurements");
    Accessibility::enabled=true;
    live=beta(S::EmptyRecovery);
    check(live.complete() && dev.cl9p.starts==3 && dev.cl9p.summaries==3 &&
          dev.cl9p.details==2 && dev.cl9p.triggers==1 && dev.cl9p.Restored(),
          "an empty single-second recovery in minute mode is retried without extra beta");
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
          dev.cl9p.triggers==3 && dev.cl9p.Restored() && live.has("Discarded. Retrying"),
          "one-second overrun observed while busy drains before fresh measurement");
    live=beta(S::LateBusy,plain(58*75));
    check(live.complete() && dev.cl9p.starts==2 && dev.cl9p.triggers==1 &&
          dev.cl9p.summaries==1 && dev.cl9p.details==1 && dev.cl9p.Restored(),
          "busy overrun across absolute minute rolls back before beta or progress");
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
    live=cl9p(S::Hole);
    check(live.complete() && dev.cl9p.starts==2 && dev.cl9p.details==2 &&
          live.normal.find("150,913,0,5,2,1,4,1,1,11,11,")!=std::string::npos,
          "a skipped marker gets an independent one-second read and summary");
    for (S scenario:{S::Busy,S::OtherRate,S::BadMean,S::BadPeak,S::BadCount,S::WrongEnd,
                    S::Duplicate,S::Short,S::BadFrame,S::LostMarker,S::SpeedChanged}) {
        live=cl9p(scenario);
        check(live.status==1 && live.preserved() && live.partial.empty() && !dev.sets &&
              !live.has("100.0%") && ((scenario!=S::Busy && scenario!=S::OtherRate) || !dev.cl9p.starts),
              "CL9P fails closed on invalid state or evidence "+std::to_string(int(scenario)));
    }
    live=cl9p(S::PreviousAbort);
    check(live.complete() && dev.cl9p.polls==3 && dev.cl9p.starts==1 && live.has("stable stopped"),
          "CL9P can start after a confirmed previous abort");
    live=cl9p(S::AbortOnce);
    check(live.complete() && dev.cl9p.starts==2 && dev.cl9p.details==1 && dev.cl9p.summaries==1 &&
          live.has("aborted") && live.normal.find("0,913,")!=std::string::npos,
          "CL9P retries a stable abort with fresh data only");
    for (auto scenario:{S::AbortAlways,S::AbortChange,S::AbortSpeed}) {
        live=cl9p(scenario);
        check(live.status==1 && live.preserved() && live.partial.empty() && !dev.cl9p.summaries &&
              !dev.cl9p.details && dev.cl9p.starts==(scenario==S::AbortAlways ? 3 : 1) &&
              (scenario!=S::AbortChange || !live.hasTOC),
              "persistent aborts, changed media or rates cannot yield CL9P data "+std::to_string(int(scenario)));
    }
    live=cl9p(S::LateOnce);
    check(live.complete() && live.has("Discarded. Retrying") && dev.cl9p.starts==2 &&
          dev.cl9p.summaries==1 && dev.cl9p.details==1 && live.normal.find("0,913,")!=std::string::npos,
          "a clean one-second end mismatch is discarded before fetching fresh CL9P data");
    live=cl9p(S::LateReread);
    check(live.complete() && dev.cl9p.starts==3 && dev.cl9p.summaries==2 && dev.cl9p.details==2 &&
          live.normal.find("150,908,0,5,2,1,4,1,1,11,11,")!=std::string::npos,
          "a late isolated recovery must pass its own fresh end, count and summary checks");
    live=cl9p(S::WrongEnd);
    check(live.status==1 && dev.cl9p.starts==3 && !dev.cl9p.summaries && !dev.cl9p.details &&
          live.preserved() && live.partial.empty(),"persistent wrong endpoints stop after two retries");
    live=cl9p(S::FailLater,plain(70*75));
    check(live.status==1 && live.preserved() && live.partial.starts_with("# completed=false") &&
          live.partial.find("# samples=58\n")!=std::string::npos && !live.has("100.0%"),
          "a failed CL9P interval preserves the previous file and publishes only validated minutes");
    live=cl9p(S::Cancel);
    check(live.status==2 && live.preserved() && dev.cl9p.polls==2 && !dev.cl9p.running &&
          !dev.cl9p.summaries && !dev.cl9p.details && !live.has("Could not verify CL9P"),
          "CL9P cancellation drains status and verifies speed without collecting cancelled data");
    live=cl9p(S::CancelLater,plain(130*75));
    check(live.status==2 && live.preserved() && dev.cl9p.starts==2 && !dev.cl9p.running &&
          dev.cl9p.summaries==1 && dev.cl9p.details==1 && !dev.sets && !live.has("Could not verify CL9P") &&
          live.partial.starts_with("# completed=false") && live.partial.find("# samples=58\n")!=std::string::npos &&
          live.partial.find("# reason=Cancelled.")!=std::string::npos && !live.has("100.0%"),
          "CL9P cancellation during the second interval saves only the 58 verified samples");
    live=cl9p(S::CancelWrongSpeed,plain(130*75));
    check(live.status==2 && live.preserved() && live.partial.empty() && live.has("Could not verify CL9P") &&
          !dev.sets && dev.cl9p.starts==2 && dev.cl9p.details==1,
          "cancellation still verifies actual rates and withholds partial data on a mismatch");
    live=cl9p(S::Change);
    check(live.status==1 && !live.hasTOC && live.preserved() && dev.cl9p.polls==1 &&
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
          live.normal.find("0,2622,0,3,2,0,2,5,5,32,0,")!=std::string::npos,
          "CL9P keeps the raw maximum when the summary peak code wraps");
    live=cl9p(S::BadWrappedPeak);
    check(live.status==1 && live.preserved() && live.partial.empty(),"reject an inconsistent high peak code");
    check(Cl9pJitter::Addressable(4799,1) && !Cl9pJitter::Addressable(4799,2) &&
          !Cl9pJitter::Addressable(4800,1),"absolute 79:59 is the final inclusive CD command second");
    live=cl9p(S::Good,plain(80*60*75));
    check(live.status==1 && live.preserved() && !live.has("100.0%") && dev.cl9p.end==4800 &&
          dev.cl9p.starts==80 && live.partial.starts_with("# completed=false") &&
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
    for(auto test:{Case::Short0,Case::Short6,Case::Short11,Case::ShortLegacy,Case::LateEmpty,Case::BadLength80,Case::BadLength12}){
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
    jr.completed=true;jr.totalSectors=jr.covered=1;
    jr.format=JitterFormat::LegacyA2;
    auto& row=jr.samples.emplace_back();
    row.sectors=1;row.bytes=12;row.packet[2]=2;
    auto target=root/L"prior.csv";std::ofstream(target)<<"keep";
    check(o.SaveJitterLog(jr,(root/L"valid.csv").wstring()),"valid single-row staged report can be saved");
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
