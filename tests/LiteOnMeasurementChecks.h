#pragma once
#include "LiteOnMeasurementDevice.h"

// Run the same failure scenarios through both real workflows. Command layout,
// measurement fields and negotiation are tested in the individual suites.
namespace {
template<int Operation>
void checkAudioPlan() {
    Report r;
    r=runMeasurement<Operation>(Case::Empty);
    check(r.status==1 && r.preserved() && !r.has("100.0%") && dev.polls==3 && dev.heads.size()==1,
        "all empty polls stop after bounded retries at the same position");
    r=runMeasurement<Operation>(Case::Retry);
    check(r.complete() && dev.polls==6 && dev.heads.size()==5 && dev.addresses[2]==dev.addresses[3],
        "one transient empty response is retried without a gap");
    r=runMeasurement<Operation>(Case::ZeroValues);
    check(r.complete() && r.has("0 at LBA 0"),"positioned zero counters remain valid");
    for(auto test:{Case::BadMSF,Case::Jump,Case::Rewind,Case::SwitchOrigin,Case::Duplicate,Case::BadFrame}){
        r=runMeasurement<Operation>(test);
        check(r.status==1 && r.preserved() && dev.heads.size()<=4 &&
              dev.heads.back().first==(dev.heads.size()-1)*75,
            "invalid, stale or inconsistent position never directs a read "+std::to_string(int(test)));
    }
    r=runMeasurement<Operation>(Case::Offset);
    check(r.complete() && dev.heads.size()==5 && dev.heads.back().first==300 &&
          r.normal.find("# msf_offset_frames=150")!=std::string::npos,
        "consistent absolute MSF offset does not skip audio");
    for(DWORD n:{1UL,74UL,75UL,76UL,309UL,375UL}){
        DiscInfo d;track(d,1,0,4999,false);track(d,2,5000,4999+n);
        r=runMeasurement<Operation>(Case::Control,d);
        check(r.complete() && dev.gateFirst==5000 && dev.gateLast==4999+(std::min)(n,225UL) &&
            dev.heads.size()==(n+74)/75 && dev.heads.back().first+dev.heads.back().second==5000+n,
            "data-first disc clips the last read for "+std::to_string(n)+" audio sectors");
    }
    DiscInfo mixed;track(mixed,1,0,149);track(mixed,2,150,299,false);track(mixed,3,300,449,true,2);
    r=runMeasurement<Operation>(Case::Control,mixed);
    check(r.complete() && dev.heads.size()==4 && dev.heads[2].first==300 && r.has("300/300 sectors"),
        "mixed tracks and separated sessions restart at the next audio range");
    mixed.selectedSession=2;r=runMeasurement<Operation>(Case::Control,mixed);
    check(r.complete() && dev.gateFirst==300 && dev.heads.size()==2 && dev.heads[0].first==300,
        "selected session limits probe, samples and progress");
    auto invalid=plain();invalid.tracks[0].isAudio=false;
    r=runMeasurement<Operation>(Case::Control,invalid);
    check(r.status==1 && !dev.gateCalls && !dev.sets && r.preserved(),"no audio means no probe or speed request");
    invalid.tracks[0].isAudio=true;invalid.tracks[0].startLBA=400;
    r=runMeasurement<Operation>(Case::Control,invalid);
    check(r.status==1 && !dev.gateCalls && !dev.sets,"inverted ranges cannot wrap into large scans");

    r=runMeasurement<Operation>(Case::Replay,plain(74));
    check(r.status==1 && r.preserved() && r.partial.empty() && dev.polls==3 &&
          dev.addresses[0]==73 && dev.addresses[1]==1 && r.has("Cannot confirm a fresh measurement"),
        "a 74-sector scan cannot complete using a replayed trial");
    r=runMeasurement<Operation>(Case::Replay,plain(150));
    check(r.status==1 && r.preserved() && dev.polls==1 && dev.addresses.front()==75,
        "a replay outside the first interval fails the position check immediately");
    DiscInfo shortAudio;track(shortAudio,1,0,4999,false);track(shortAudio,2,5000,5073);
    r=runMeasurement<Operation>(Case::Replay,shortAudio);
    check(r.status==1 && r.preserved() && dev.addresses.front()==5073 && dev.addresses[1]==5000,
        "data-first short extent uses a separate in-range trial position");
    r=runMeasurement<Operation>(Case::RetryTrial,shortAudio);
    const char* fresh=Operation==FeTeMenuOperation ? "5000,401,65532,74,5000," : "5000,401,-4,74,5000,";
    check(r.complete() && dev.polls==2 && dev.heads.size()==1 && r.normal.find(fresh)!=std::string::npos,
        "a fresh position with equal counters is accepted after a stale response");
    r=runMeasurement<Operation>(Case::Replay,plain(2));
    check(r.status==1 && r.preserved() && r.has("Cannot confirm a fresh measurement"),
        "indistinguishable trial replay at the only usable address remains unverified");
    r=runMeasurement<Operation>(Case::PaddingOnly,plain(2));
    check(r.status==1 && r.preserved() && dev.polls==3,
        "changes outside the position and measurement bytes cannot prove freshness");

}

template<int Operation>
void checkMeasurementLifecycle() {
    constexpr bool servo=Operation==FeTeMenuOperation;
    constexpr const char* title=servo ? "FE/TE Report" : "Jitter / Beta Report";
    Report r;
    for(auto test:{Case::CancelInit,Case::CancelTrial,Case::CancelHead,Case::CancelMiddle,Case::CancelLast,Case::CancelRestore,Case::CancelSet,Case::CancelRestart}){
        r=runMeasurement<Operation>(test);
        check(r.status==2 && r.preserved() && !dev.postCancel && dev.read==3520 &&
            (test!=Case::CancelHead || dev.chunks==1) &&
            !r.has(title) && (r.partial.empty() || r.partial.starts_with("# completed=false")),
            "cancellation prevents further vendor commands and completed publication "+std::to_string(int(test)));
    }
    for(auto test:{Case::Stale,Case::Swap,Case::ChangeSense,Case::Reopen,Case::LostDrive,
                  Case::ProbeReopen,Case::ClearedDuringProbe,Case::FailedIdentity,Case::MediumAtEnd}){
        r=runMeasurement<Operation>(test);
        check(r.status==1 && r.preserved() && r.partial.empty() && !r.hasTOC &&
            (test!=Case::Reopen || (dev.sets==1 && dev.chunks==6)) && (test!=Case::Stale || dev.gateCalls==0),
            "stale or changed disc and lost session invalidate TOC and block publication "+std::to_string(int(test)));
    }
    r=runMeasurement<Operation>(Case::NoIdentity);
    check(r.complete(),"readiness and sense monitoring support drives without generation counters");
    r=runMeasurement<Operation>(Case::NoRate);
    check(r.complete() && !dev.sets && r.has("Speed unchanged"),"unknown write speed keeps the drive in control");
    r=runMeasurement<Operation>(Case::Refused);
    check(r.complete() && dev.sets==1 && r.has("rejected") && r.has("3520 KB/s"),
        "rejected speed commands never claim a measured target");
    r=runMeasurement<Operation>(Case::Clamp);
    check(r.complete() && dev.read==3520 && r.normal.find("read_speed_KB_s=1760")!=std::string::npos,
        "clamped speed readback is recorded and both rates are restored");
    r=runMeasurement<Operation>(Case::Ignore);
    check(r.complete() && dev.read==3520 && r.has("3520 KB/s"),"ignored speed requests retain the observed rate");
    r=runMeasurement<Operation>(Case::NoReadback);
    check(r.complete() && dev.read==3520 && r.normal.find("read_speed_KB_s=unknown")!=std::string::npos,
        "missing scan speed readback is never filled with the requested speed");
    r=runMeasurement<Operation>(Case::BadRestore);
    check(r.status==1 && r.preserved() && r.partial.find("speed_cleanup_failed=true")!=std::string::npos &&
        !r.has(title),"failed restoration cannot publish a completed result");
    r=runMeasurement<Operation>(Case::FailedPoll);
    check(r.status==1 && r.preserved() && r.has("medium error") && r.has("03/11/00") &&
        r.partial.find("sectors_covered=150")!=std::string::npos,"partial CSV retains prior measured rows and sense");
    r=runMeasurement<Operation>(Case::BlockLog);
    check(r.status==MenuOutcome::CompletedWithWarnings && r.has("Could not replace"),
        "failed log export produces completed-with-warnings status");
    r=runMeasurement<Operation>(Case::BlockPartial);
    check(r.status==1 && r.preserved() && r.has("Could not save the partial"),"partial export failure is visible");

    dev=Device(Case::Control);
    {
        ScsiDrive prescan;
        {
            ScopedMeasurementPrescan hold(prescan,Operation);
            prescan.Open(L'X');
            prescan.SetSpeed(4);
            prescan.SetSpeed(0);
            prescan.Close();
            prescan.Open(L'Y');
            prescan.SetSpeed(8);
            g_interrupt.SetInterrupted(true);
            prescan.SetSpeed(0);
        }
        g_interrupt.SetInterrupted(false);
        check(!dev.legacySpeedCalls && !dev.sets,"fresh open, refresh and cancelled prescan preserve both rates");
        ScopedMeasurementPrescan other(prescan,24);
        prescan.SetSpeed(4);
        check(dev.legacySpeedCalls==1,"leaving the prescan restores ordinary speed handling for other operations");
    }

    r=runMeasurement<Operation>(Case::RecoverRestore);
    check(r.complete() && dev.sets==3 && dev.read==3520 && dev.write==5280 &&
          r.has("Original rates verified") && r.normal.find("speed_cleanup_failed=false")!=std::string::npos,
        "successful repair and verified final rates supersede an initial restore failure");
    r=runMeasurement<Operation>(Case::IgnoreThenRefuse);
    check(r.complete() && dev.read==3520 && !dev.wrongWrite && r.has("Original rates verified"),
        "unchanged rates still count as verified when a redundant SET is rejected");

    r=runMeasurement<Operation>(Case::GateSwap);
    check(r.status==1 && !r.hasTOC && r.preserved() && dev.gateCalls==1 && dev.stopsAfterSwap==1 &&
          !dev.readsAfterSwap && !dev.commandsAfterSwap && !dev.sets && !dev.probes,
        "silent change during prerequisite allows only the required stop");
    r=runMeasurement<Operation>(Case::MidChange);
    check(r.status==1 && !r.hasTOC && r.preserved() && dev.chunks==1 && !dev.readsAfterSwap &&
          !dev.polls && dev.read==3520,"silent change stops remaining chunks before readback and permits speed cleanup");
    for(auto test:{Case::ChangeDuringProbe,Case::CancelChanged}){
        r=runMeasurement<Operation>(test);
        check(r.status==(test==Case::CancelChanged ? 2 : 1) && !r.hasTOC && r.preserved() &&
              dev.addresses.empty() && !dev.sets && !dev.postCancel,
            test==Case::CancelChanged ? "simultaneous cancellation and unit attention invalidate the TOC" :
                                        "unit attention during initialization invalidates the TOC");
    }

    for(auto test:{Case::CancelEnterCommit,Case::CancelLeaveCommit}){
        r=runMeasurement<Operation>(test);
        const auto step=MenuOutcome::StepOutcome(Operation,r.status,r.stopped);
        check(r.complete() && r.stopped && step==0 && std::wstring(MenuOutcome::BatchLabel(step))==L"COMPLETED" &&
              !r.has("cancelled") && r.has(servo ? "FE/TE log saved" : "Jitter log saved"),
            test==Case::CancelEnterCommit ? "cancel at replacement entry cannot duplicate a committed scan" :
                                            "cancel at replacement return cannot relabel the completed step");
    }
}
}
