#include "LiteOnMeasurementChecks.h"

namespace {
Report run(Case test, DiscInfo disc=plain()) {
    return runMeasurement<FeTeMenuOperation>(test,std::move(disc));
}
}

int main() {
    root=fs::temp_directory_path()/(L"OptiScan-fete-"+std::to_wstring(GetCurrentProcessId())+
        L"-"+std::to_wstring(GetTickCount64()));
    if(!fs::create_directory(root))return 2;
    auto r=run(Case::Control);
    check(r.complete() && dev.probes==2 && dev.trials==1 && dev.polls==5 &&
          dev.positioning==std::vector<DWORD>{75,1} && dev.initializations==dev.positioning &&
          dev.addresses==std::vector<DWORD>{75,1,75,150,225,300},
        "separate trial, nonzero restart, and addressed 16-byte readbacks");
    check(r.has("100.0%") && r.has("900 at LBA 0") && r.has("800 at LBA 0") &&
          r.has("190.8") && r.has("178.8") && r.has("experimental raw values") && r.has("unverified"),
        "statistics include the first interval and avoid a calibrated quality verdict");
    check(r.normal.find("# experimental=true")!=std::string::npos &&
          r.normal.find("4-5 unsigned BE16 FE, 6-7 unsigned BE16 TE")!=std::string::npos &&
          r.normal.find("# msf_offset_frames=0")!=std::string::npos &&
          r.normal.find("# format=DF 08 02 (16 bytes)")!=std::string::npos &&
          r.normal.find("lba,focus_error,tracking_error,sectors,reported_lba,raw_packet_hex\n"
                        "0,900,800,75,1,00000001038403200000000000000000\n")!=std::string::npos,
        "CSV preserves provisional fields, host coverage, reported position and full packet");
    check(dev.read==3520 && dev.write==5280 && !dev.wrongWrite && dev.sets==2,
        "successful scan restores read speed and never changes selected write rate");
    check(r.has("Use Cancel to stop") && !r.has("Ctrl+C") && !r.has("Escape"),
        "instructions match the GUI cancellation control");
    r=run(Case::Control,plain(1));
    check(r.status==1 && r.preserved() && !dev.sets && !dev.gateCalls && !dev.probes && dev.addresses.empty(),
        "cannot borrow a nonzero LBA outside a zero-only range");
    r=run(Case::ZeroPosition);
    check(r.status==1 && r.preserved() && dev.polls==3 && r.partial.empty(),
        "zero position with nonzero counters cannot confirm an addressed read");
    r=run(Case::Reject);
    check(r.status==1 && r.preserved() && !dev.sets && !dev.legacySpeedCalls && !dev.trials &&
          r.has("Trial initialization DF 08 01 at LBA 75 rejected a command field (05/24/00)") &&
          r.has("CDB byte 4 bit 2") && r.has("FE/TE support remains unconfirmed") &&
          r.has("No focus or tracking error measurements") && r.has("cannot determine disc quality") &&
          !r.has("not supported") && !r.has("recognised"),
        "invalid field identifies the failed initialization without a hardware or disc verdict");
    r=run(Case::RejectTrial);
    check(r.status==1 && r.preserved() && !dev.sets && !dev.polls && dev.trials==1 &&
          r.has("Trial readback DF 08 02 at LBA 75 rejected a command field (05/24/00)"),
        "readback rejection cannot be mistaken for initialization failure");
    for(auto test:{Case::Gate,Case::Transient,Case::Deferred,Case::BadInit,Case::BadTrialInit,
                   Case::FailProbeHead,Case::NoSense,Case::Pioneer}){
        r=run(test);
        check(r.status==1 && r.preserved() && !dev.sets && !dev.legacySpeedCalls && dev.heads.empty() &&
              dev.addresses.empty() && r.has("unconfirmed") &&
              ((test!=Case::Gate && test!=Case::Pioneer) || !dev.probes),
            "unavailable or incomplete trial cannot start a sweep "+std::to_string(int(test)));
    }
    r=run(Case::NoField);
    check(r.has("05/24/00") && !r.has("CDB byte") && !r.has("parameter byte"),
        "missing field pointer never becomes an invented byte or bit");
    r=run(Case::Gate);
    check(!dev.probes && r.has("No FE/TE command was tested"),"prerequisite failure reports untested servo commands");
    r=run(Case::FailProbeHead);
    check(!dev.probes && r.has("Trial FE/TE positioning") && r.has("READ CD at LBA 75 (03/11/00)"),
        "trial positioning failure includes failing sector and sense");
    r=run(Case::FailStartHead);
    check(dev.probes==1 && r.has("Scan FE/TE positioning") && r.has("READ CD at LBA 1 (03/11/00)"),
        "restart positioning failure is distinguished from a failed trial");
    r=run(Case::ShortHead);
    check(r.status==1 && r.preserved() && !dev.polls && r.has("READ CD at LBA 16 short transfer"),
        "a partial audio transfer cannot drive an interval");
    for(auto test:{Case::Short0,Case::Short6,Case::Short15,Case::Overlong,Case::DeferredData,
                   Case::LateEmpty,Case::IncompleteSense,Case::FailedWithData}){
        r=run(test);
        check(r.status==1 && r.preserved() && r.partial.starts_with("# completed=false") &&
            r.partial.find("sectors_covered=225")!=std::string::npos && dev.heads.size()==4,
            "incomplete packet cannot become a terminal zero sample "+std::to_string(int(test)));
    }
    checkAudioPlan<FeTeMenuOperation>();
    for(auto test:{Case::Seek,Case::Head,Case::OneChunk,Case::RejectRestart,Case::FailStartHead,Case::BadRestartLength}){
        r=run(test);
        check(r.status==1 && r.preserved() && !dev.polls && !r.has("FE/TE Report") &&
            (test!=Case::OneChunk || (r.has("READ CD at LBA 16") && r.has("03/11/00"))),
            "failed scan positioning or head read cannot supply measurements "+std::to_string(int(test)));
    }
    checkMeasurementLifecycle<FeTeMenuOperation>();
    dev=Device(Case::Control);
    ScsiDrive a,b;a.Open(L'X');b.Open(L'Y');
    bool done=false;FeTeSample sample;
    check(a.SupportsLiteOnFeTe(75,449) && a.LiteOnFeTeStart(75,449) &&
        b.SupportsLiteOnFeTe(5000,5374) && b.LiteOnFeTeStart(5000,5374) &&
        a.LiteOnFeTePoll(sample,done) && sample.lba==75 &&
        b.LiteOnFeTePoll(sample,done) && sample.lba==5000,
        "two interleaved drives retain independent cursors");
    a.LiteOnFeTeStop();b.Close();
    check(!a.LiteOnFeTePoll(sample,done) && !b.LiteOnFeTePoll(sample,done) &&
        b.Open(L'X') && !b.LiteOnFeTePoll(sample,done),"stopped and reopened drives reject orphan polls");

    OpticalDrive o;FeTeResult result;
    result.completed=true;result.totalSectors=result.covered=1;
    auto& row=result.samples.emplace_back();
    row.sectors=1;row.bytes=16;row.packet[2]=2;
    auto target=root/L"prior.csv";std::ofstream(target)<<"keep";
    check(o.SaveFeTeLog(result,(root/L"valid.csv").wstring()),"valid single-row staged report can be saved");
    row.bytes=15;
    check(!o.SaveFeTeLog(result,target.wstring()) && contents(target)=="keep",
        "a short packet cannot be exported even when the caller marks the scan complete");
    row.bytes=16;row.sectors=2;
    check(!o.SaveFeTeLog(result,target.wstring()) && contents(target)=="keep",
        "CSV checks row coverage against the completed scan");
    row.sectors=1;
    check(!o.SaveFeTeLog(result,target.wstring(),[]{g_interrupt.SetInterrupted(true);return true;}) &&
        contents(target)=="keep","cancel before atomic replace preserves the prior log");
    g_interrupt.SetInterrupted(false);
    check(!o.SaveFeTeLog(result,target.wstring(),[]{return false;}) && contents(target)=="keep",
        "final identity veto preserves the prior log");
    HANDLE held=CreateFileW(target.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    bool replaced=o.SaveFeTeLog(result,target.wstring());
    if(held!=INVALID_HANDLE_VALUE)CloseHandle(held);
    check(held!=INVALID_HANDLE_VALUE && !replaced && contents(target)=="keep",
        "failed replacement leaves a locked destination intact");
    // Speed policy must cover opening and switching drives, and unwind on cancellation.
    for(auto test:{Case::Deferred,Case::Qualified,Case::ServoOpcode,Case::EmptyTrial,Case::Transient,
                   Case::DeferredOpcode,Case::NoQualifier}){
        dev=Device(test);
        ScsiDrive d;d.Open(L'X');
        const bool failed=!d.SupportsLiteOnFeTe(0,374);
        dev.test=Case::Control;
        check(failed && d.SupportsLiteOnFeTe(0,374) && dev.probes==2,
            "a previous failure does not poison the next probe "+std::to_string(int(test)));
        dev.test=Case::Reject;
        check(!d.SupportsLiteOnFeTe(0,374) && dev.probes==3 && !d.LiteOnFeTeStart(0,374),
            "a previous positive trial cannot mask a later rejection "+std::to_string(int(test)));
    }
    r=run(Case::EmptyTrial);
    check(r.status==1 && r.preserved() && !dev.sets && dev.trials==3 &&
          r.has("Trial readback DF 08 02 at LBA 75 returned 16 bytes") &&
          r.has("No usable position after three readbacks"),"empty trial identifies the readback and stops");
    r=run(Case::InvalidTrial);
    check(r.status==1 && !dev.sets && r.has("Trial readback DF 08 02") && r.has("returned 16 bytes") &&
          r.has("Invalid minute"),"malformed trial cannot confirm support");
    r=run(Case::ShortTrial);
    check(r.status==1 && !dev.sets && r.has("DF 08 02 at LBA 75 returned 6 of 16 bytes"),
        "short trial preserves the actual transfer length");

    fs::remove_all(root);
    return failures?1:0;
}
