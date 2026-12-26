#include "LiteOnMeasurementChecks.h"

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
    live=cl9p(S::FailLater,plain(70*75));
    check(live.status==1 && live.preserved() && live.partial.starts_with("# completed=false") &&
          live.partial.find("# samples=58\n")!=std::string::npos && !live.has("100.0%"),
          "a failed CL9P interval preserves the previous file and publishes only validated minutes");
    live=cl9p(S::Cancel);
    check(live.status==2 && live.preserved() && dev.cl9p.polls==2 && !dev.cl9p.running &&
          !dev.cl9p.summaries && !dev.cl9p.details,
          "CL9P cancellation drains status, verifies speed and starts no further commands");
    live=cl9p(S::Change);
    check(live.status==1 && !live.hasTOC && live.preserved() && dev.cl9p.polls==1 &&
          !dev.cl9p.details,"a media change vetoes CL9P cleanup commands and data publication");
    auto mixed=plain();track(mixed,2,375,449,false);
    live=cl9p(S::Good,mixed);
    check(live.status==1 && live.preserved() && !dev.cl9p.polls,"mixed CDs never start FF");
    live=cl9p(S::Good,plain(),Case::NoIdentity);
    check(live.status==1 && live.preserved() && !dev.cl9p.polls,"CL9P requires a media counter");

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
