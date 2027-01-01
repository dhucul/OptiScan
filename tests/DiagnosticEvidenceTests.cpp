#define NOMINMAX
#include "../OpticalDrive.h"
#include "../DiscFollowUp.h"
#include "../BalanceMeasurements.h"
#include "../DiscRotQuality.h"
#include "../ComprehensiveQuality.h"
#include <cstdio>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
using namespace Diagnostics;
struct ReadClock {
    static inline int tick=0;
    static std::chrono::milliseconds now() {return std::chrono::milliseconds(++tick*20);}
};
struct TransitionClock {
    static inline std::array<int,4> durationUs{};
    static inline size_t tick=0;
    static std::chrono::microseconds now() {
        const size_t n=tick++;
        return std::chrono::microseconds((n/2)*100000+(n%2 ? durationUs.at(n/2) : 0));
    }
};
struct Simulated {
    int speed=0, speedCommands=0;
    bool noSpeed=false;
    bool clamp=false, approach=true, missingQ=false;
    int calls=0, dissent=2;
    DWORD badQ=MAXDWORD;
    void SetSpeed(int x) {speed=x;++speedCommands;}
    bool GetActualSpeed(WORD& x,WORD&) {x=WORD((clamp?8:speed)*CD_SPEED_1X);return !noSpeed;}
    bool ReadSectorAudioOnly(DWORD at,BYTE* data, C2ReadTrace* = nullptr) {
        if (!approach) return false;
        std::fill_n(data,AUDIO_SECTOR_SIZE,BYTE(at));
        return true;
    }
    bool ReadSectorWithC2(DWORD at,BYTE* data,BYTE*,int& c2) {
        ++calls;
        std::fill_n(data,AUDIO_SECTOR_SIZE,BYTE(at));
        if (calls==dissent) {data[2351]^=1;c2=7;}
        if (speed==40) data[120]^=1;
        return true;
    }
    bool ReadSectorWithC2Ex(DWORD at,BYTE* data,BYTE* sub,int& c2,BYTE*,const C2ReadOptions&) {
        return ReadSectorWithC2(at,data,sub,c2);
    }
    bool ReadSector(DWORD at,BYTE*,BYTE* sub) {
        if (missingQ) return false;
        BurnFidelity::PW raw{};
        BurnFidelity::Q q{};
        const auto frame=at+150;
        BuildPositionQ(q.data(),0,1,1,0,0,0,BYTE(frame/4500),BYTE(frame/75%60),BYTE(frame%75));
        if (at==badQ) q[11]^=1;
        BurnFidelity::Overlay(raw,q);
        std::copy(raw.begin(),raw.end(),sub);
        return true;
    }
};

// Simulate READ CD with and without raw P-W. Only a full transfer may
// contribute audio, and a missing subchannel alone must not count as damage.
struct AdaptiveDrive : Simulated {
    std::map<DWORD,int> visits;
    int qRequests=0;
    bool rejectQ=false, inject=false, failRetry=false;
    BYTE rejectionKey=5;
    bool GetLastReadSense(BYTE& key,BYTE& asc,BYTE& ascq) const {
        key=rejectionKey;asc=key==5 ? 0x24 : 0;ascq=0;
        return rejectQ;
    }
    bool ReadSectorAudioOnly(DWORD at,BYTE* data) {
        const int visit=++visits[at];
        std::fill_n(data,AUDIO_SECTOR_SIZE,BYTE(at));
        if (inject && visit==3 && at==400) data[AUDIO_SECTOR_SIZE-1]^=1;
        return !(inject && visit==2 && at==400) && !(failRetry && visit==3);
    }
    bool ReadSector(DWORD at,BYTE* data,BYTE* pw) {
        ++qRequests;
        if (rejectQ) {data[0]=255;return false;}
        return Simulated::ReadSector(at,data,pw) && ReadSectorAudioOnly(at,data);
    }
};
}

int RunDiagnosticEvidenceTests(const std::filesystem::path& temp) {
    using namespace Diagnostics;
    int failures=0;
    auto check=[&](bool ok,const char* message) {
        std::cout<<(ok ? "[PASS] " : "[FAIL] ")<<message<<'\n';
        if (!ok) ++failures;
    };
    {
        DiscInfo disc;
        auto add=[&](int n,DWORD first,DWORD start,DWORD last,bool audio) {
            auto& t=disc.tracks.emplace_back();
            t.trackNumber=n; t.isAudio=audio;
            t.pregapLBA=first; t.startLBA=start; t.endLBA=last;
        };
        add(1,0,75,499,true);
        add(2,500,500,899,false);
        add(3,1000,1121,6000,true);
        const BalanceLocations locate(disc);
        disc={};
        check(locate(0)=="LBA 0 (Track 1, -00:01.000 pregap)" &&
            locate(499)=="LBA 499 (Track 1, 00:05.653)" &&
            locate(500)=="LBA 500" && locate(999)=="LBA 999" && locate(6001)=="LBA 6001",
            "26: keep the original TOC across media changes and leave data, gaps and lead-out unmapped");
        check(locate(1000)=="LBA 1000 (Track 3, -00:01.613 pregap)" &&
            locate(1120)=="LBA 1120 (Track 3, -00:00.013 pregap)" &&
            locate(1121)=="LBA 1121 (Track 3, 00:00.000)" &&
            locate(5620)=="LBA 5620 (Track 3, 00:59.987)" &&
            locate(5621)=="LBA 5621 (Track 3, 01:00.000)",
            "26: track times start at TOC INDEX 01 and round CD frames to milliseconds");
        BalanceMeasurements events;
        events.locations=locate;
        History history;
        BalancePoint problem;
        problem.raw.failedReads=1;
        problem.raw.c2Total=7;
        problem.different=true;
        events.Record(problem,1121,{{1000,6000}},16,"retest",history,false,true,true);
        events.Record(problem,1121,{{1000,6000}},24,"confirm",history,false,true);
        check(events.mismatchSites.size()==1 && events.mismatchSites.count(1121),
            "26: repeated audio differences across speeds and phases count as one affected address");
        events.SetIdentification({FingerprintStatus::Different,1121});
        check(events.mismatchSites.size()==1,"26: the fingerprint cannot charge a mismatching address twice");
        events.SetIdentification({FingerprintStatus::Failed,1120});
        check(events.PreparationFailures()==1,"26: a failed fingerprint read counts without a command trace");
        events.probe.Failure(BalanceProbeEvidence::Phase::Fingerprint,1120,3,0x11,5);
        check(events.PreparationFailures()==1,"26: the same fingerprint command fault counts once");
        events.probe.Failure(BalanceProbeEvidence::Phase::Positioning,1120,3,0x11,5);
        std::ostringstream log;
        events.IncompleteWarnings(log);
        check(log.str().find("LBA 1121 (Track 3, 00:00.000) | retest 16x failed 1 C2 pointers 7 audio differed"
            " | confirm 24x failed 1 C2 pointers 7 audio differed")!=std::string::npos &&
            log.str().find("Head positioning at LBA 1120 (Track 3, -00:00.013 pregap): medium error")!=std::string::npos &&
            events.details.str().find(",3,00:00.000\n")!=std::string::npos,
            "26: failed follow-up samples retain every phase and the positioning command uses its own LBA");
    }
    const Ranges ranges{{0,499},{1000,1499}};
    const auto grid=BalanceGrid(ranges);
    check(grid.size()==50 && grid.front()==0 && grid.back()==1499 &&
        std::all_of(grid.begin(),grid.end(),[&](DWORD at){return InAudio(ranges,at);}),
        "26: fixed grid spans the audio rather than discarding samples in data gaps");
    check(BalanceGrid({{4,6}})==std::vector<DWORD>{4,5,6},"26: tiny ranges never inflate coverage with repeated addresses");
    check(Approach(1001,ranges)==1151UL && Approach(490,ranges)==340UL && !Approach(20,{{0,70}}),
        "26: preposition within the same contiguous audio extent or withhold timing");
    auto stop=[] {return false;};
    auto clear=[](DWORD){return true;};
    const Ranges plextor{{0,299109}};
    const auto fullGrid=BalanceGrid(plextor);
    check(fullGrid.size()==50 && fullGrid.front()==0 && fullGrid.back()==299109 &&
        std::is_sorted(fullGrid.begin(),fullGrid.end()),"26: Full sweeps from inner to outer audio in order");
    std::array<int,3> radialCounts{};
    bool even=true;
    const double outerRadius=BalanceRadius(299109);
    for (size_t i=0;i<fullGrid.size();++i) {
        ++radialCounts[BalanceRegion(fullGrid[i],plextor)];
        even&=std::abs(BalanceRadius(fullGrid[i])-(25+(outerRadius-25)*i/49))<0.001;
    }
    check(even && radialCounts==std::array<int,3>{17,16,17} &&
        std::adjacent_find(grid.begin(),grid.end())==grid.end(),
        "26: 50 unique audio sites span equal radial intervals and all three thirds");
    std::vector<BalanceTimingPoint> clv,cav,flat,step,noisy;
    for (DWORD at:fullGrid) {
        const double fraction=BalanceRadius(at)/outerRadius;
        clv.push_back({at,2+6*fraction});
        cav.push_back({at,2+6/fraction});
        flat.push_back({at,8});
        step.push_back({at,at<100000 ? 6.0 : 8.0});
        noisy.push_back({at,2+6/fraction+(noisy.size()%2 ? 0.15 : -0.15)});
    }
    const auto rising=AnalyzeBalanceTiming(clv,plextor),falling=AnalyzeBalanceTiming(cav,plextor);
    check(rising.rawCV>0.1 && falling.rawCV>0.1 && rising.jitterCV<1e-8 && falling.jitterCV<1e-8 &&
        std::abs(rising.scoredMs-8)<1e-8 && std::abs(falling.scoredMs-8)<1e-8,
        "26: smooth CLV rotation and CAV transfer curves with fixed overhead compare at the same radius");
    const auto jitter=AnalyzeBalanceTiming(noisy,plextor),abrupt=AnalyzeBalanceTiming(step,plextor);
    check(jitter.jitterCV>0.01 && jitter.jitterCV<jitter.rawCV && abrupt.jitterCV==abrupt.rawCV &&
        abrupt.rawCV>0.1 && AnalyzeBalanceTiming(flat,plextor).scoredMs==8 &&
        !AnalyzeBalanceTiming(clv,plextor,true).explained,
        "26: residual noise, steps and contradictory timing trends survive the rotation correction");
    auto nearThreshold=[&](double noise) {
        std::vector<BalanceTimingPoint> sample;
        for (DWORD at:fullGrid) {
            const double ms=2*(0.6+0.4*outerRadius/BalanceRadius(at)+(at%2 ? -noise : noise));
            sample.push_back({at,std::round(ms*10000)/10000});
        }
        return AnalyzeBalanceTiming(sample,plextor,true);
    };
    const auto before=nearThreshold(0.04294),after=nearThreshold(0.04295);
    check(before.explained>0.85 && after.explained<0.85 && after.correction>0.99 &&
        std::abs(before.jitterCV-after.jitterCV)<0.0001 && std::abs(before.scoredMs-after.scoredMs)<0.0001,
        "26: a one-tick difference near 85 percent cannot flip both scaling and jitter");
    const auto partialFit=nearThreshold(0.046);
    check(partialFit.correction>0 && partialFit.correction<1 &&
        partialFit.jitterCV<partialFit.rawCV && partialFit.jitterCV>after.jitterCV,
        "26: partial timing corrections retain measured residual variation");
    cav.resize(30);
    check(!AnalyzeBalanceTiming(cav,plextor).explained,
        "26: no timing fit without outer audio support");
    bool local=true;
    for (DWORD at:fullGrid) {
        std::set<DWORD> discarded;
        const bool ok=PrepareBalanceCache(at,at,plextor,512,[&](DWORD first,DWORD count,BYTE*) {
            if (!count || count>24) return false;
            for (DWORD i=first;i<first+count;++i) {
                const auto distance=i>at ? i-at : at-i;
                if (i>299109 || distance<=225 || distance>448 || !discarded.insert(i).second) return false;
            }
            return true;
        },stop);
        local&=ok && discarded.size()==223;
    }
    check(local,"26: every 512 KiB preparation reads 223 unique nearby sectors without returning to the hub");
    int blocks=0;
    auto countBlocks=[&](DWORD,DWORD,BYTE*) {++blocks;return true;};
    check(!PrepareBalanceCache(1000,1000,ranges,0,countBlocks,stop) &&
        !PrepareBalanceCache(499,1000,ranges,1,countBlocks,stop) &&
        !PrepareBalanceCache(1000,1000,ranges,4096,countBlocks,stop) && !blocks,
        "26: unknown capacity, intervening data and insufficient local audio cannot qualify a read");
    check(!PrepareBalanceCache(250000,250000,plextor,512,countBlocks,[&]{return blocks==2;}) && blocks==2 &&
        !PrepareBalanceCache(250000,250000,plextor,512,[](DWORD,DWORD,BYTE*){return false;},stop),
        "26: cancelled and failed local reads cannot establish independent preparations");
    std::set<DWORD> shortExtent;
    check(PrepareBalanceCache(1300,1300,ranges,384,[&](DWORD first,DWORD n,BYTE*) {
        for(DWORD at=first;at<first+n;++at) {
            if(at<1000 || at>1499 || (at>=1075 && at<=1375) || !shortExtent.insert(at).second) return false;
        }
        return true;
    },stop) && shortExtent.size()==168,"26: split discard reads protect the approach sector even on short audio extents");
    const Ranges fragmented{{0,499},{2000,2299},{2400,2799},{6000,6799}};
    const auto nearby=PlanBalanceCache(2080,2080,fragmented,512);
    check(nearby && !nearby.local && nearby.runs.size()==1 && nearby.runs[0].start==2400 &&
        nearby.runs[0].count==223,"26: short regions use the nearest sufficient alternative audio extent");
    std::set<DWORD> scattered;
    const Ranges narrow{{0,129},{1000,1299},{1302,1451}};
    check(PrepareBalanceCache(1299,1299,narrow,512,[&](DWORD a,DWORD n,BYTE*) {
        for(DWORD at=a;at<a+n;++at)
            if(!InAudio(narrow,at) || (at>=1074 && at<=1374) || !scattered.insert(at).second) return false;
        return true;
    },stop) && scattered.size()==223,"26: split alternative reads stay outside guards across data gaps");
    check(!PlanBalanceCache(1020,1020,{{0,999},{1010,1040}},512) &&
        !PlanBalanceCache(0,0,{{0,299}},512),"26: skip positions with no approach or insufficient total cache space");
    DWORD consumed=0;
    check(PrepareBalanceCache(223575,225449,plextor,512,[&](DWORD first,DWORD n,BYTE*) {
        consumed+=n;
        return first>=223127 && first+n<=223350;
    },stop) && consumed==223,"26: local hardware preparation protects both startup and target");
    Simulated quiet;
    quiet.dissent=0;
    BalanceMeasurements followUp;
    History followUpHistory;
    BalancePoint slow;
    slow.raw.successfulReads=slow.timed.successfulReads=3;
    slow.timed.bestMs=22.03;
    slow.timed.worstMs=75.20;
    followUp.Record(slow,200,ranges,4,"primary",followUpHistory,true,true);
    followUp.Record(slow,0,ranges,4,"retest",followUpHistory,false,true,true);
    followUp.Record(slow,100,ranges,16,"confirm",followUpHistory,false,true);
    check(followUp.followUpOutliers==2 && followUp.firstFollowUpOutlier==0UL && followUp.mismatchSites.empty(),
        "26: follow-up timing outliers retain LBA zero independently of primary faults and audio mismatches");
    check((followUpHistory.sites.at(0)&FollowUpTiming) && !(followUpHistory.sites.at(0)&Timing) &&
        (followUpHistory.sites.at(200)&Timing) && !(followUpHistory.sites.at(200)&FollowUpTiming),
        "26: retest timing variations do not contaminate primary timing evidence");
    std::ostringstream followUpText;
    followUp.FollowUpSummary(followUpText);
    check(followUpText.str().find("timing variations: 2")!=std::string::npos &&
        followUpText.str().find("No read errors or audio differences")!=std::string::npos,
        "26: timing alone is distinct from audio errors");
    {
        BalanceMeasurements settlingReads;
        Simulated transition;
        transition.dissent=0;
        TransitionClock::durationUs={22090,75332,75085,75367};
        TransitionClock::tick=0;
        int polls=0,prepared=0;
        const auto settled=settlingReads.Measure<TransitionClock>(transition,0,ranges,true,
            [&](DWORD){++prepared;return true;},stop,[]{},[&]{++polls;return transition.calls==1;});
        History captured;
        settlingReads.Record(settled,0,ranges,4,"retest",captured,false,true,true);
        check(settled.FullyTimed() && !settled.Unstable() && settled.warmupRead && polls==1 &&
            settled.raw.bestMs<23 && settled.timed.bestMs>74 && settled.timed.worstMs<76 &&
            settled.timed.successfulReads==3 && prepared==settled.timed.successfulReads+1 &&
            !settlingReads.extraProblems && captured.sites.empty() && settlingReads.suspects.empty(),
            "26: Full excludes the 22 ms transition and keeps all three retest timings");
    }
    Simulated stableReads;
    stableReads.dissent=0;
    BalanceMeasurements genuine;
    TransitionClock::durationUs={22000,75000,22000,75000};
    TransitionClock::tick=0;
    auto unstable=genuine.Measure<TransitionClock>(stableReads,0,ranges,true,clear,stop,[]{},[]{return true;});
    check(unstable.Unstable() && unstable.timed.successfulReads==3,
        "26: a 22 ms outlier after warm-up still counts as unstable timing");
    Simulated badWarmup;
    badWarmup.dissent=1;
    BalanceMeasurements retained;
    auto bad=retained.Measure<ReadClock>(badWarmup,0,ranges,true,clear,stop,[]{},[]{return true;});
    bad.raw.failedReads=1; // A separate failed transfer at this location also needs a label.
    History faults;
    retained.Record(bad,0,ranges,4,"retest",faults,false,true,true);
    retained.Record(slow,0,ranges,4,"confirm",faults,false,true);
    std::ostringstream mixedSummary;
    retained.FollowUpSummary(mixedSummary);
    check(bad.raw.c2Total==7 && bad.different && !bad.preparedDifferent && bad.timed.c2Total==0 && bad.timed.successfulReads==3 &&
        faults.sites.at(0)==(FollowUpIssue|FollowUpC2|FollowUpDifferent|FollowUpFailure|FollowUpTiming) &&
        mixedSummary.str().find("Failed follow-up reads: 1")!=std::string::npos &&
        mixedSummary.str().find("with C2 pointers: 1")!=std::string::npos &&
        mixedSummary.str().find("audio differences: 1")!=std::string::npos && mixedSummary.str().find("No read errors")==std::string::npos,
        "26: warm-up C2 and dissent survive alongside follow-up timing and failed reads");
    BalanceMeasurements aborted;
    auto refused=aborted.Measure<ReadClock>(stableReads,0,ranges,true,clear,stop,[]{},[]{return false;});
    check(refused.warmupRead && refused.raw.successfulReads==1 && !refused.FullyTimed() &&
        !refused.timed.successfulReads && aborted.references.empty(),
        "26: failed speed recheck prevents any timed read or consensus");
    BalanceMeasurements adaptive;
    auto triple=adaptive.Measure<ReadClock>(quiet,200,ranges,true,clear,stop,[]{});
    check(triple.FullyTimed() && triple.raw.successfulReads==3 && adaptive.references.count(200) &&
        adaptive.comparisons==2,"26: all three agreeing reads contribute to the reference");
    quiet.dissent=4;
    auto issue=adaptive.Measure<ReadClock>(quiet,200,ranges,true,clear,stop,[]{});
    check(issue.different && issue.raw.c2Total==7 && issue.raw.successfulReads==3,
        "26: disagreement and C2 retain all three reads in Full mode");
    int attempts=0;
    auto partialPair=adaptive.Measure<ReadClock>(quiet,300,ranges,true,[&](DWORD){return ++attempts!=1;},stop,[]{});
    check(!partialPair.FullyTimed() && partialPair.raw.successfulReads==3 && partialPair.timed.successfulReads==2,
        "26: two timings after a failed preparation are incomplete");
    Simulated d;
    BalanceMeasurements m;
    auto p=m.Measure(d,200,ranges,true,clear,stop,[]{});
    check(p.different && m.comparisons==2 && m.differences==1 && p.raw.c2Total==7,
        "26: retain last-byte disagreement and C2 from a non-winning repeat");
    History history;
    m.Record(p,200,ranges,4,"primary",history,true,true);
    const auto routine=BalanceGrid(ranges,8,true);
    auto extra=m.Extras(ranges,routine);
    check(extra.count(199) && extra.count(201) && routine.size()==8 && routine.front()<100 &&
        routine.back()>1400 && std::all_of(routine.begin(),routine.end(),[&](DWORD at){return extra.count(at);}) &&
        m.zones[0].unstable==1,
        "26: adaptive confirmation includes suspect neighbors and routine samples across both audio extents");
    auto unprepared=m.Measure(d,400,ranges,true,[](DWORD){return false;},stop,[]{});
    check(!unprepared.timed.successfulReads && unprepared.raw.successfulReads==3 && m.evictionFailures==3 &&
        m.comparisons==2,"26: unconfirmed cache eviction never supplies a timing or a matching audio vote");
    d.approach=false;
    auto failed=m.Measure(d,450,ranges,true,clear,stop,[]{});
    check(!failed.timed.successfulReads && m.approachFailures==3,"26: failed prepositioning excludes the timing");
    d.approach=true;
    auto speedPair=[](WORD kb) {
        HardwareSpeedEvidence s;
        s.Record(true,kb);s.Record(true,kb);
        return s;
    };
    const auto four=speedPair(4*CD_SPEED_1X), eight=speedPair(8*CD_SPEED_1X);
    check(!Drift({1,1,1,1},four,four) && !Drift({1,1,1,1,1},four,eight) &&
        Drift({1,1,1,1,500},four,four)==1,"26: drift needs paired samples and matching readbacks and resists outliers");
    auto settling=speedPair(32*CD_SPEED_1X);
    for(int i=0;i<24;++i) settling.Record(true,31*CD_SPEED_1X);
    check(settling.ActualSpeed()==31 && Drift({1,1,1,1,1},settling,speedPair(32*CD_SPEED_1X))==1 &&
        !Drift({1,1,1,1,1},settling,speedPair(30*CD_SPEED_1X)),
        "26: drift uses the combined 5% range even across rounded speed boundaries");
    auto missingReading=four;
    missingReading.Record(false,0);
    check(BalanceSpeedsMatch(speedPair(1000),speedPair(1050)) &&
        !BalanceSpeedsMatch(speedPair(1000),speedPair(1051)) &&
        !BalanceSpeedsMatch(speedPair(680),speedPair(730)) && !BalanceSpeedsMatch(four,missingReading),
        "26: accept the exact 5% boundary but reject missing and out-of-tolerance same-rounded speeds");
    HardwareSweepPass joint;
    joint.speed=speedPair(1025);
    joint.timingReadbacks=speedPair(1000);
    joint.allReadbacks=joint.speed;
    joint.allReadbacks->Record(true,1050);
    const bool atBoundary=joint.MatchesTiming(6);
    joint.allReadbacks->Record(true,1051);
    check(atBoundary && joint.allReadbacks->Stable() && !joint.MatchesTiming(6),
        "26: combined timing and hardware ranges accept exactly 5% but reject one more kB/s");
    auto high=d;
    high.speed=40;
    auto changed=m.Measure(high,200,ranges,true,clear,stop,[]{});
    check(changed.different && !changed.raw.c2Total && m.differences==4,
        "26: three identical high-speed reads can still disagree with the baseline audio");
    m.Record(changed,200,ranges,40,"confirm",history,false,true);
    m.FinishConfirmation(history,false);
    check(!(history.sites[200]&Persistent),"26: a clamped confirmation cannot prove a recurring fault");
    m.FinishConfirmation(history,true);
    check((history.sites[200]&Persistent)!=0,"26: confirmed disagreement remains in the address history");
    Simulated firstBad;
    firstBad.dissent=1;
    BalanceMeasurements consensus;
    History firstHistory;
    auto firstPoint=consensus.Measure(firstBad,200,ranges,true,clear,stop,[]{});
    consensus.Record(firstPoint,200,ranges,4,"primary",firstHistory,true,true);
    auto retry=consensus.Measure(firstBad,200,ranges,true,clear,stop,[]{});
    consensus.Record(retry,200,ranges,16,"confirm",firstHistory,false,true);
    consensus.FinishConfirmation(firstHistory,true);
    check(firstPoint.different && !retry.different && consensus.differences==1 && consensus.comparisons==5 &&
        (firstHistory.sites[200]&Different) && !(firstHistory.sites[200]&Persistent),
        "26: an initial outlier survives as a warning without contaminating clean confirmations");
    for (int valid:{0,1}) {
        BalanceMeasurements pending;
        Simulated early;
        early.dissent=0;
        int preparations=0;
        auto initial=pending.Measure<ReadClock>(early,200,ranges,true,[&](DWORD){return ++preparations<=valid;},stop,[]{});
        check(!initial.different && pending.references.empty() && pending.pendingAudio.count(200) &&
            !pending.comparisons,"26: an unconfirmed successful read is retained without a prepared vote");
        early.speed=40;
        auto next=pending.Measure<ReadClock>(early,200,ranges,true,clear,stop,[]{});
        History h;
        pending.Record(next,200,ranges,40,"primary",h,true,true);
        auto clean=pending.Measure<ReadClock>(early,200,ranges,true,clear,stop,[]{});
        check(next.different && !next.preparedDifferent && !clean.different && pending.pendingAudio.empty() &&
            pending.references.count(200) && pending.mismatchSites.count(200) && pending.preparedMismatchSites.empty() &&
            pending.comparisons==5 && !pending.differences,
            "26: cross-speed raw dissent survives while a later clean consensus can still be established");
    }
    Simulated split;
    BalanceMeasurements undecided;
    int count=0;
    const auto single=undecided.Measure(split,200,ranges,true,[&](DWORD){return ++count==1;},stop,[]{});
    check(single.different && undecided.references.empty() && !undecided.comparisons,
        "26: one prepared read cannot establish a reference even when cached bytes agree");
    count=0;split.calls=0;
    const auto tie=undecided.Measure(split,200,ranges,true,[&](DWORD){return ++count<=2;},stop,[]{});
    check(tie.different && undecided.references.empty() && undecided.differences==1,
        "26: conflicting qualified reads cannot be decided by an unprepared third read");
    DiscInfo disc;
    TrackInfo t;
    t.isAudio=true;t.trackNumber=1;t.endLBA=499;
    disc.tracks.push_back(t);
    t.trackNumber=2;t.pregapLBA=t.startLBA=1000;t.endLBA=1499;
    disc.tracks.push_back(t);
    {
        check(DiscRot::AdaptiveSites(disc,{{1000,1499}},{})==std::vector<DWORD>{1000,1200,1400},
            "10: adaptive follow-up stays inside the session selected for the quality scan");
        auto sites=DiscRot::AdaptiveSites(disc,ranges,{});
        check(sites==std::vector<DWORD>{0,200,400,1000,1200,1400} &&
            DiscRot::SampleInterval(0.1)==200 && DiscRot::SampleInterval(0.5)==100 &&
            DiscRot::SampleInterval(2.0)==50 && DiscRot::SampleInterval(2.01)==20,
            "10: adaptive spacing preserves track origins, thresholds and data gaps");
        AdaptiveDrive drive;
        HardwareSpeedEvidence speed;
        drive.speed=10;
        drive.inject=true;
        drive.badQ=400;
        DiscRotAnalysis observed;
        int cacheBlocks=0;
        bool safe=true;
        auto cache=[&](DWORD at,DWORD count,BYTE*) {
            ++cacheBlocks;
            for (DWORD i=0;i<count;++i) {
                safe &= InAudio(ranges,at+i);
                for (DWORD target:sites) safe &= at+i+75<target || at+i>target+75;
            }
            return true;
        };
        check(DiscRot::AdaptiveCheck(drive,observed,ranges,sites,8,speed,cache,stop,[](size_t){}) &&
            safe && cacheBlocks==2 && observed.totalRereadTests==6 && !observed.consistencyUnverifiedSamples &&
            observed.inconsistentSectors==1 && observed.consistencyReadFailures==1 &&
            observed.rawQChecked==6 && observed.rawQErrors==1 && drive.visits[400]==3 &&
            observed.history.sites[400]==(Sampled|SampleFailure|Different|QChecked|QError),
            "10: retain a read failure, later audio disagreement and Q anomaly at a single address");
        drive={};drive.speed=10;drive.rejectQ=true;
        observed={};
        cacheBlocks=0;
        check(DiscRot::AdaptiveCheck(drive,observed,ranges,sites,8,speed,
            [&](DWORD,DWORD,BYTE*){return ++cacheBlocks!=1;},stop,[](size_t){}) &&
            cacheBlocks==2 && observed.consistencyUnverifiedSamples==6 && !observed.inconsistentSectors &&
            observed.rawQMissing==6 && drive.visits[400]==3 && drive.qRequests==6 &&
            !DiscRot::HasRecoveredReadFailure(observed) && DiscRot::Targets(observed,ranges).empty() &&
            std::string(DiscRot::InstabilityStatus(observed))=="UNKNOWN",
            "10: one failed flush limits the whole group and rejected raw Q falls back to audio alone");
        for (bool failRetry:{false,true}) {
            observed={};drive={};drive.speed=10;drive.rejectQ=true;
            drive.rejectionKey=4;drive.failRetry=failRetry;
            bool ran=DiscRot::AdaptiveCheck(drive,observed,ranges,{400},8,speed,cache,stop,[](size_t){});
            DiscRot::Finalize(observed);
            check(ran && observed.rawQMissing==1 && drive.visits[400]==3 &&
                observed.history.sites[400]==(Sampled|(failRetry ? SampleFailure : Recovered)) &&
                observed.consistencyReadFailures==int(failRetry) &&
                observed.consistencyRecoveredReadFailures==int(!failRetry) &&
                observed.rotRiskLevel==(failRetry ? "HIGH" : "LOW"),
                "10: hardware errors on combined reads distinguish a recovered retry from a failed retry");
        }
        bool cancelled=false;
        observed={};drive={};drive.speed=10;
        check(!DiscRot::AdaptiveCheck(drive,observed,ranges,sites,8,speed,
            [&](DWORD,DWORD,BYTE*){cancelled=true;return true;},[&]{return cancelled;},[](size_t){}) &&
            drive.visits.size()==6 && drive.visits[0]==1 && !drive.qRequests && !observed.totalRereadTests,
            "10: cancellation during the final cache block prevents subsequent reads and completion");

        for (const auto [length,bufferKB,dense] : {std::tuple{299110UL,512,false},
                std::tuple{360000UL,2048,false},std::tuple{360000UL,2048,true}}) {
            DiscInfo album;
            TrackInfo audio;
            audio.isAudio=true;audio.trackNumber=1;audio.endLBA=length-1;
            album.tracks.push_back(audio);
            const Ranges extent{{0,length-1}};
            DiscZoneStats zones;
            zones.innerSectors=zones.middleSectors=zones.outerSectors=100;
            if (dense) zones.innerErrors=zones.middleErrors=zones.outerErrors=3;
            sites=DiscRot::AdaptiveSites(album,extent,zones);
            drive={};drive.speed=10;observed={};speed={};
            size_t completed=0;
            std::uint64_t sectors=0;
            const auto needed=std::uint64_t(bufferKB)*1024/AUDIO_SECTOR_SIZE+1;
            const auto groups=(sites.size()+255)/256;
            const bool ran=DiscRot::AdaptiveCheck(drive,observed,extent,sites,bufferKB,speed,
                [&](DWORD at,DWORD count,BYTE*){sectors+=count;return at+count<=length && count<=24;},
                stop,[&](size_t n){completed=n;});
            check(ran && sites.size()==(dense ? 18000u : length==360000 ? 1800u : 1496u) &&
                drive.visits.size()==sites.size() && completed==3*sites.size() &&
                std::all_of(drive.visits.begin(),drive.visits.end(),[](auto& p){return p.second==3;}) &&
                observed.rawQChecked==int(sites.size()) && !observed.rawQErrors && !observed.inconsistentSectors &&
                observed.totalRereadTests==int(sites.size()) && !observed.consistencyUnverifiedSamples &&
                sectors==2*groups*needed && speed.ActualSpeed()==10,
                "10: full-disc adaptive sweeps compare all PCM three times with bounded cache reads");
            std::cout<<"  Adaptive samples "<<sites.size()<<", buffer "<<bufferKB
                     <<" KiB, cache sectors "<<2*sites.size()*needed<<" -> "<<sectors<<'\n';
        }
    }
    DiscRotAnalysis r;
    r.history.sites[497]=C2;
    r.history.sites[499]=Failure;
    r.history.sites[1001]=Recovered;
    r.history.sites[1101]=Different;
    r.history.sites[1201]=QError;
    QCheckSample q{};
    q.lba=1400;q.c2=1;q.measuredSectors=3;
    r.qualitySamples.push_back(q);
    const auto plan=DiscRot::Targets(r,ranges);
    auto includes=[&](DWORD at){return std::binary_search(plan.begin(),plan.end(),at);};
    check(includes(495)&&includes(497)&&includes(499)&&includes(1000)&&includes(1003)&&includes(1101)&&
        includes(1404)&&!includes(500)&&!includes(999)&&!includes(1201)&&
        std::adjacent_find(plan.begin(),plan.end())==plan.end(),
        "10: target every suspect, vendor interval and immediate neighbors once without crossing data gaps");
    std::map<DWORD,int> seen;
    auto read=[&](DWORD at,BYTE* data,int& c2){
        ++seen[at];
        if (at==497) c2=4;
        if (at==1101 && d.speed==8) data[33]=1;
        return at!=499;
    };
    const auto settings=FollowUpSpeeds(8,{16*CD_SPEED_1X,8*CD_SPEED_1X,8*CD_SPEED_1X,
        12*CD_SPEED_1X,0,CD_SPEED_MAX});
    check(settings==std::array<int,3>{8,12,16} &&
        FollowUpSpeeds(8,{8*CD_SPEED_1X,16*CD_SPEED_1X})==std::array<int,3>{8,16,8} &&
        FollowUpSpeeds(8,{})==settings,
        "10: select distinct speeds above the floor, deduplicate and handle sparse speed tables");
    {
        // With 892 sectors needed and a 75-sector guard either side,
        // most sites on this disc require individual cache preparations.
        constexpr DWORD length=1043;
        DiscInfo shortDisc;
        TrackInfo track;
        track.trackNumber=1;track.isAudio=true;track.endLBA=length-1;
        shortDisc.tracks.push_back(track);
        std::vector<DWORD> targets;
        for (DWORD i=0;i<length;++i) targets.push_back(i);
        for (bool failedPreparation:{false,true}) {
            Simulated drive;
            DiscRotAnalysis result;
            std::array<int,length> visits{};
            size_t completed=0;
            bool valid=true, injectedFailure=false;
            std::uint64_t cacheSectors=0;
            auto confirm=[&](DWORD at,BYTE*,int&) {
                valid &= drive.speed==settings.at(visits.at(at)++);
                return true;
            };
            auto prepareCache=[&](DWORD at,DWORD count,BYTE*) {
                valid &= at+count<=length && count<=24;
                if (failedPreparation && completed==100 && !injectedFailure) {
                    injectedFailure=true;
                    return false;
                }
                cacheSectors+=count;
                return true;
            };
            const bool ran=DiscRot::FollowUp(drive,shortDisc,result,{{0,length-1}},targets,settings,
                confirm,2048,prepareCache,stop,[&](size_t n){completed=n;});
            check(ran && valid && injectedFailure==failedPreparation &&
                drive.speedCommands==15 && completed==3*length &&
                std::all_of(visits.begin(),visits.end(),[](int n){return n==3;}) &&
                cacheSectors>800*3*DiscRot::EvictionSectors(2048) &&
                result.targeted==int(length) && result.indeterminate==int(failedPreparation) &&
                result.confirmedAudio==int(length)-int(failedPreparation) &&
                result.followUpLimited==failedPreparation &&
                bool(result.history.sites[100]&Confirmed)==!failedPreparation,
                "10: 1043 targets use 15 speed commands and isolate an individual failed cache preparation");
        }
    }
    d.badQ=497;
    int preparations=0;
    auto prepare=[&](DWORD,DWORD,BYTE*){++preparations;return true;};
    {
        DiscRotAnalysis transient;
        transient.totalRereadTests=1500;
        const std::vector<DWORD> failedSites{200,300};
        for (DWORD at:failedSites) {
            DiscRot::RecordPhase1Evidence({},transient);
            transient.history.sites[at]=Failure;
        }
        const bool finished=DiscRot::FollowUp(d,disc,transient,ranges,failedSites,settings,read,8,
            [](DWORD,DWORD,BYTE*){return true;},stop,[](size_t){});
        DiscRot::Finalize(transient);
        DiscRot::Finalize(transient);
        check(finished && transient.totalReadFailures==2 && transient.transient==2 &&
            transient.confirmedAudio==2 && !transient.recurringFailures &&
            transient.advice.action==DiscAdvice::Action::Test,
            "10: two first-pass failures followed by six clean reads need testing only");
        transient.recurringFailures=1;
        DiscRot::Finalize(transient);
        check(transient.advice.action==DiscAdvice::Action::Replace,
            "10: a failure repeated on independent reads still warrants replacement");
    }
    bool ok=DiscRot::FollowUp(d,disc,r,ranges,plan,settings,read,8,prepare,stop,[](size_t){});
    check(preparations==3,"10: a whole confirmation group shares one cache preparation per speed pass");
    check(ok && r.targeted==int(plan.size()) && seen[497]==3 && seen[1001]==3 &&
        r.persistent==3 && r.transient==1 && r.targetFailures==1 && r.targetC2==1,
        "10: independent confirmations separate recurring failures and C2 from non-reproduced faults");
    check(r.targetMismatches==1 && r.confirmedAudio==r.targeted-1 &&
        r.sectorMap.find("1101,2,outer")!=std::string::npos && r.sectorMap.find("consensus with disagreement")!=std::string::npos,
        "10: two equal rereads preserve the dissenting observation and track coordinates");
    check(r.recurringAudio==1 && r.recurringC2==1 && r.recurringFailures==1 &&
        (r.history.sites[1101]&Persistent) && r.sectorMap.find("persistent audio disagreement")!=std::string::npos,
        "10: recurring audio instability is tracked independently of the majority and C2");
    DiscRotAnalysis mixed;
    mixed.history.sites[1101]=C2|Different;
    auto overlap=[&](DWORD at,BYTE* data,int& c2){c2=3;return read(at,data,c2);};
    ok=DiscRot::FollowUp(d,disc,mixed,ranges,{1101},settings,overlap,8,prepare,stop,[](size_t){});
    check(ok && mixed.recurringAudio==1 && mixed.recurringC2==1 && mixed.persistent==1 &&
        mixed.confirmedAudio==1,"10: overlapping repeated symptoms count one persistent address");
    check(r.correlatedQ==1 && r.rawQErrors==1 && r.rawQChecked==int(plan.size()),
        "10: report Q and audio faults at the same address separately");
    DiscRotAnalysis limited;
    limited.c2Unavailable=true;limited.totalRereadTests=10;
    d.clamp=true;d.missingQ=true;
    ok=DiscRot::FollowUp(d,disc,limited,ranges,{1001},settings,read,8,prepare,stop,[](size_t){});
    DiscRot::Finalize(limited);
    check(ok && limited.rawQMissing==1 && !limited.rawQErrors && limited.indeterminate==1 &&
        limited.followUpLimited && DiscRot::HasLimitedReadConfidence(limited),
        "10: unavailable C2 and Q and clamped speeds never establish clean coverage");
    DiscRotAnalysis missingSpeed;
    d.noSpeed=true;
    missingSpeed.history.sites[497]=C2|Sampled;
    ok=DiscRot::FollowUp(d,disc,missingSpeed,ranges,{497},settings,read,8,prepare,stop,[](size_t){});
    check(ok && missingSpeed.targetC2==1 && !missingSpeed.persistent && missingSpeed.indeterminate==1 &&
        !missingSpeed.rawQMissing,"10: missing speed evidence preserves C2 and avoids counting a sampled Q address twice");
    d.noSpeed=false;
    DiscRotAnalysis cached;
    cached.history.sites[1001]=Failure;
    ok=DiscRot::FollowUp(d,disc,cached,ranges,{1001},settings,read,8,[](DWORD,DWORD,BYTE*){return false;},stop,[](size_t){});
    check(ok && cached.confirmedAudio==0 && cached.transient==0 && cached.indeterminate==1,
        "10: cached agreement cannot establish recovery");
    bool cancel=false;
    ok=DiscRot::FollowUp(d,disc,cached,ranges,{1001},settings,read,8,prepare,[&]{return cancel;},[&](size_t){cancel=true;});
    check(!ok,"10: interrupt confirmation before another speed pass");
    DiscRotAnalysis qOnly;
    qOnly.totalRereadTests=1;
    d.missingQ=false;
    DiscRot::CheckQ(d,497,qOnly);
    DiscRot::Finalize(qOnly);
    check(qOnly.rawQErrors==1 && qOnly.rotRiskLevel=="NONE" && DiscRot::Targets(qOnly,ranges).empty(),
        "10: Q anomalies alone cannot establish audio damage or raise the risk level");
    int reads=0;
    const auto fingerprint=Fingerprint(ranges,[&](DWORD at,BYTE* data){return d.ReadSectorAudioOnly(at,data);},stop);
    check(!fingerprint.empty() && Fingerprint(ranges,[](DWORD,BYTE*){return true;},stop).empty() &&
        Fingerprint(ranges,[&](DWORD,BYTE* b){b[2351]=BYTE(++reads);return true;},stop).empty() &&
        Fingerprint(ranges,[](DWORD,BYTE*){return false;},stop).empty(),
        "10/26: silent, inconsistent and unreadable samples cannot identify an earlier disc");
    FingerprintResult silent;
    Fingerprint(ranges,[](DWORD,BYTE*){return true;},stop,&silent);
    check(silent.status==FingerprintStatus::Silent && !silent.ReadProblem(),
        "26: silent fingerprint samples do not fabricate an extraction fault");
    History h;
    h.fingerprint=fingerprint;h.layout="layout A";h.drive="model firmware serial";
    h.method=ReadMethod(C2Mode::ErrorPointers);h.coverage=1000;h.speeds="8x";h.comparable=true;
    h.confirmation="8 4 2";
    h.sites[12]=C2|Confirmed|Persistent;
    h.sites[13]=Failure;
    h.sites[14]=Sampled|Different|QChecked|QError|SampleFailure;
    std::set<std::string> keys;
    for (auto mode:{C2Mode::NotSupported,C2Mode::ErrorBlock,C2Mode::ErrorPointers,C2Mode::PlextorD8}) {
        auto other=h;
        other.method=ReadMethod(mode);
        keys.insert(HistoryKey(other));
    }
    check(keys.size()==4 && !keys.count(""),"10/26: history separates MMC layouts, Plextor D8 and audio-only");
    auto d8=h;
    d8.method=ReadMethod(C2Mode::PlextorD8);
    check(CompareHistory(h,d8).find("incompatible")!=std::string::npos &&
        CompareHistory(d8,d8).find("C2 sectors: 1 -> 1")!=std::string::npos,
        "10/26: compare C2 counts only across identical acquisition modes");
    {
        using DiscAdvice::Action;
        auto advice = [](const History& before, const History& after) {
            auto result = DiscAdvice::CheckC2;
            CompareHistory(before, after, &result);
            return result.action;
        };
        auto a = d8;
        a.sites = {{12,C2}};
        auto b = a;
        check(advice(a,b)==Action::Replace, "Repeated C2 at the same sector in compatible history");
        b.sites = {{13,C2}};
        check(advice(a,b)==Action::Test, "One C2 hit moving to a new sector is not persistent");
        b.sites[14]=C2;
        check(advice(a,b)==Action::Test, "Disjoint growth calls for confirmation before replacement");
        auto growing=DiscAdvice::CheckC2;
        CompareHistory(a,b,&growing);
        check(growing.detail.find("1 -> 2")!=std::string::npos &&
            growing.detail.find("shared affected addresses 0")!=std::string::npos &&
            growing.detail.find("Earlier LBAs 12")!=std::string::npos &&
            growing.detail.find("Current LBAs 13 14")!=std::string::npos,
            "Disjoint counts include both recheck ranges and overlap");
        a.sites.clear();
        check(advice(a,b)==Action::Test, "A clean baseline cannot corroborate new C2 activity");
        a.sites=b.sites;
        b.fingerprint+="different";
        check(advice(a,b)==Action::Test, "Incompatible history cannot escalate a recommendation");
        a.sites={{14,Sampled|SampleFailure}};
        b=a;
        check(advice(a,b)==Action::Replace, "10: the same adaptive read failed in compatible scans");
        b.sites={{15,Sampled|SampleFailure}};
        check(advice(a,b)==Action::Test, "10: adaptive failures at different addresses are not repeats");
        b.sites={{14,SampleFailure}};
        check(advice(a,b)==Action::Test, "10: both scans must have sampled the failed address");
        a.method="MultiPass Quick / 3 passes / READ-CD-C2";
        check(advice(a,a)==Action::Test, "12: unresolved votes alone are not failed reads");
        a.sites={{14,Sampled|Confirmed|ConfirmationFailure}};
        b=a;
        check(advice(a,b)==Action::Replace, "12: confirmation reads failed at the same address and speeds");
        b.confirmation="4 2 1";
        check(advice(a,b)==Action::Test, "12: different confirmation speeds cannot establish recurrence");
        b=a;
        b.sites[14]=Sampled|ConfirmationFailure;
        check(advice(a,b)==Action::Test, "12: a limited confirmation cannot establish recurrence");
        b.sites[14]=Confirmed|ConfirmationFailure;
        check(advice(a,b)==Action::Test, "12: confirmation history requires a shared sample");
        a.sites={{12,Sampled},{13,Sampled|C2}};
        b=a;
        b.sites={{12,Sampled},{15,Sampled|C2},{16,Sampled|C2}};
        check(advice(a,b)==Action::Test, "Extra adaptive samples cannot inflate the C2 trend");
        a.sites={{14,Sampled|Confirmed|ConfirmationDifference}}; b=a;
        auto differ=DiscAdvice::CheckAudio;
        differ.consistentAudio=true;
        CompareHistory(a,b,&differ);
        check(differ.action==Action::Replace && differ.audioConflict && !differ.consistentAudio,
            "12: matching confirmation differences override earlier audio agreement");
        b.sites={{14,Sampled|ConfirmationDifference}};
        check(advice(a,b)==Action::Test,"12: unconfirmed addresses do not qualify");
        b=a; b.confirmation="1 1 1";
        check(advice(a,b)==Action::Test,"12: different confirmation conditions cannot confirm disagreements");
        a.sites={{14,Sampled|C2}}; b=a;
        auto c2only=DiscAdvice::CheckC2;
        c2only.consistentAudio=true; c2only.timingWarning=true;
        CompareHistory(a,b,&c2only);
        check(c2only.action==Action::Replace && c2only.consistentAudio && c2only.timingWarning,
            "12: recurring C2 preserves the measured audio and Q results");
    }
    const auto key=HistoryKey(h);
    auto incompatible=[&](auto modify){auto changed=h;modify(changed);return HistoryKey(changed)!=key;};
    check(!key.empty() && incompatible([](History& x){x.drive+=" new firmware";}) &&
        incompatible([](History& x){x.method="audio-only";}) && incompatible([](History& x){x.coverage--;}) &&
        incompatible([](History& x){x.speeds="4x";}) && incompatible([](History& x){x.layout+="B";}) &&
        incompatible([](History& x){x.fingerprint+="a";}) && incompatible([](History& x){x.comparable=false;}),
        "10/26: comparison requires matching layout, audio, drive, method, speed and coverage");
    const auto root=(temp/L"diagnostics").wstring();
    auto save=[](const auto& p){std::ofstream report(p);report<<"read-only scan\n";return bool(report);};
    std::filesystem::path first,second,third;
    std::string summary;
    check(SaveDiagnostic(root,false,h,save,first,summary) && summary.find("first compatible")!=std::string::npos,
        "10: first timestamped report establishes a baseline");
    h.sites.erase(13);
    h.sites[12]=C2|Confirmed;
    h.sites[15]=Failure;
    h.sites[14]=Sampled|QChecked;
    check(SaveDiagnostic(root,false,h,save,second,summary) && first!=second &&
        summary.find("1 new, 1 repeated, 1 no longer seen")!=std::string::npos &&
        summary.find("Sample read failures: 1 -> 0")!=std::string::npos &&
        summary.find("Raw Q anomalies: 1 -> 0")!=std::string::npos &&
        summary.find("Repeated faults: 1 -> 0")!=std::string::npos,
        "10: reload retained history and compare faults on matching addresses");
    std::ofstream(second,std::ios::trunc)<<"damaged";
    h.confirmation="4 2 1";
    check(SaveDiagnostic(root,false,h,save,third,summary) &&
        summary.find(first.filename().string())!=std::string::npos &&
        summary.find("no matching confirmation speeds")!=std::string::npos,
        "10: skip truncated reports and withhold incompatible confirmation trends");
    h.score=97;
    h.sites.clear();
    for (DWORD n=0;n<24;++n) h.sites[n]=Sampled|(n<10 ? Confirmed : 0u);
    h.sites[0]|=FollowUpIssue|FollowUpTiming;
    const bool firstBalance=SaveDiagnostic(root,true,h,save,first,summary) &&
        summary.find("first compatible")!=std::string::npos && summary.find("Previous scan")==std::string::npos;
    check(firstBalance,"26: first balance scan is independent of disc rot history");
    if (firstBalance) {
        SYSTEMTIME previousLocal{2026,12,0,16,20,27,50,337},utc{};
        const bool converted=TzSpecificLocalTimeToSystemTimeEx(nullptr,&previousLocal,&utc);
        char stamp[48]{};
        std::snprintf(stamp,sizeof stamp,"%04d%02d%02d_%02d%02d%02d_337Z_1000.txt",
            utc.wYear,utc.wMonth,utc.wDay,utc.wHour,utc.wMinute,utc.wSecond);
        const auto prefix="Balance_"+HistoryKey(h)+"_";
        const auto dated=first.parent_path()/(prefix+stamp);
        std::filesystem::rename(first,dated);
        std::ofstream(first.parent_path()/(prefix+"20990101_000000_000Z_1000.txt"))<<"damaged";
        h.score=99;
        const bool saved=SaveDiagnostic(root,true,h,save,second,summary);
        check(converted && saved && summary.find("Previous scan - Dec 16, 2026 at 8:27:50 PM (local)")!=std::string::npos &&
            summary.find("Balance_")==std::string::npos && summary.find("97 previously, 99 now (+2 points)")!=std::string::npos,
            "26: show the intact baseline's local date and time and signed score change");
        check(summary.find("24 primary, 10 confirmation")!=std::string::npos &&
            summary.find("[OK] Shared primary locations: no failed reads, C2 pointers, unstable timing or audio differences.")!=std::string::npos &&
            summary.find("Repeated faults at shared locations: none in either scan")!=std::string::npos &&
            summary.find("[WARN] Follow-up checks: same location flagged in both scans.")!=std::string::npos &&
            summary.find("LBA 0 (first sector): timing variation in both scans")!=std::string::npos &&
            summary.find("0 -> 0")==std::string::npos && summary.find("LBAs")==std::string::npos,
            "26: group clean shared checks and separate follow-up observations from repeated faults");
        std::ifstream savedReport(second,std::ios::binary);
        std::string contents((std::istreambuf_iterator<char>(savedReport)),{});
        check(contents.find("Baseline: "+dated.filename().string())!=std::string::npos &&
            contents.find(summary)!=std::string::npos,"26: saved report retains baseline filename and readable comparison");
        h.score=97;
        std::filesystem::rename(dated,dated.parent_path()/(prefix+"20990230_120000_000Z_1000.txt"));
        check(SaveDiagnostic(root,true,h,save,third,summary) && summary.find("date and time unavailable")!=std::string::npos &&
            summary.find("(unchanged)")!=std::string::npos,"26: malformed date never displays a fabricated scan time");
    }
    auto prior=h;
    prior.sites[0]=Sampled|FollowUpIssue;
    summary=CompareHistory(prior,h);
    check(summary.find("same location flagged in both scans")!=std::string::npos &&
        summary.find("previously flagged (type unknown), now timing variation")!=std::string::npos,
        "26: legacy flags identify the same location without guessing the original cause");
    const auto legacyRoot=(temp/L"legacy-balance").wstring();
    auto oldReport=[](const auto& path) {
        std::ofstream out(path,std::ios::binary);
        out<<"Old report\nPhase,RequestX,LBA,Region,Successful,QualifiedTimings,BestMs,WorstMs,C2,PCMDisagreement,TimingOutlier\n"
           <<"primary,4,0,inner,3,3,25,76,12,1,1\n"
           <<"retest,4,0,inner,3,3,22.2342,74.8052,0,0,1\n"
           <<"confirm,4,0,inner,2,2,75.3378,75.8458,0,0,0\n"
           <<"confirm,4,1,inner,2,2,75,75,2,1,1\n"
           <<"confirm,4,0x,inner,2,2,75,75,2,1,1\n"
           <<"retest,4,0,inner,2,2,75,75,2,1,1,1\n";
        return bool(out);
    };
    check(SaveDiagnostic(legacyRoot,true,prior,oldReport,first,summary) &&
        SaveDiagnostic(legacyRoot,true,h,save,second,summary) &&
        summary.find("LBA 0 (first sector): timing variation in both scans")!=std::string::npos &&
        summary.find("LBA 1:")==std::string::npos && summary.find("audio mismatch")==std::string::npos,
        "26: recover old LBA 0 timing labels only from matching well-formed follow-up rows");
    prior.sites[0]|=FollowUpFailure|FollowUpC2;
    summary=CompareHistory(prior,h);
    check(summary.find("previously failed read, C2 pointers, now timing variation")!=std::string::npos,
        "26: same location can change from a read issue to timing only");
    prior.sites[0]=Sampled;
    prior.sites[7]|=FollowUpIssue|FollowUpDifferent;
    summary=CompareHistory(prior,h);
    check(summary.find("different locations flagged")!=std::string::npos &&
        summary.find("LBA 7: audio mismatch (previous scan only)")!=std::string::npos &&
        summary.find("timing variation (current scan only)")!=std::string::npos,
        "26: equal totals at different locations are not recurring flags");
    prior.sites[0]|=FollowUpIssue|FollowUpTiming;
    summary=CompareHistory(prior,h);
    check(summary.find("2 flagged previously, 1 now, 1 in both")!=std::string::npos &&
        summary.find("LBA 0")<summary.find("LBA 7"),"26: report partial overlap with recurring locations first");
    prior.score=-1;
    check(CompareHistory(prior,h).find("missing or invalid balance score")!=std::string::npos,
        "26: incomplete baseline cannot produce a score change");
    prior.score=99;h.score=98;
    prior.sites[1]|=Failure;
    prior.sites[35]=Sampled|Different;
    h.sites[2]|=Failure|Persistent;
    h.sites[3]|=C2|Timing;
    h.sites[36]=Sampled|Different;
    summary=CompareHistory(prior,h);
    check(summary.find("(-1 point)")!=std::string::npos && summary.find("[ERROR]")!=std::string::npos &&
        summary.find("Failed reads: 1 previously, 1 now (1 new)")!=std::string::npos &&
        summary.find("Locations with C2 pointers: 0 previously, 1 now")!=std::string::npos &&
        summary.find("Unstable timing: 0 previously, 1 now")!=std::string::npos &&
        summary.find("Faults repeated during confirmation: 0 previously, 1 now")!=std::string::npos &&
        summary.find("Audio differences:")==std::string::npos,
        "26: distinguish moved faults and new faults while excluding unshared locations");
    prior.sites={{1,Sampled|Confirmed},{2,Sampled|Failure|Confirmed|Persistent}};
    h.sites={{1,Sampled|Confirmed},{3,Sampled|Different|Confirmed|Persistent}};
    summary=CompareHistory(prior,h);
    check(summary.find("1 primary, 1 confirmation")!=std::string::npos &&
        summary.find("[OK] Shared primary locations: no failed reads")!=std::string::npos &&
        summary.find("Repeated faults at shared locations: none")!=std::string::npos,
        "26: partial overlap limits clean comparisons to locations tested in both scans");
    prior.method=h.method=ReadMethod(C2Mode::NotSupported);
    h.sites={{123,Sampled}};
    summary=CompareHistory(prior,h);
    check(summary.find("No shared primary")!=std::string::npos && summary.find("no shared confirmation")!=std::string::npos &&
        summary.find("C2 pointers: not measured")!=std::string::npos && summary.find("[OK]")==std::string::npos,
        "26: do not describe missing coverage or unavailable C2 as clean");
    check(ExcessiveDrift(2.0) && ExcessiveDrift(0.69) && !ExcessiveDrift(1.30) &&
        !ExcessiveDrift(0.70),"26: large drift limits timing confidence and disables history");
    check(m.repeatedAtSetting.empty() && (history.sites[200]&Persistent),
        "26: a repeated fault at a different speed remains address-level evidence");
    m.Record(changed,200,ranges,4,"confirm",history,false,true);
    check(m.repeatedAtSetting.count(200),"26: the same fault at a matching request has separate evidence");
    History measured=h;
    measured.method="Full / raw readbacks";
    measured.speeds="8/8";
    measured.score=90;
    measured.RecordSpeed("primary",8,speedPair(1408));
    auto other=measured;
    other.score=95;
    other.speedRanges={{WORD{1321},WORD{1321}}};
    check(HistoryKey(measured)!=HistoryKey(other) && CompareHistory(measured,other).find("incompatible")!=std::string::npos &&
        SaveDiagnostic(root,true,measured,save,first,summary) &&
        SaveDiagnostic(root,true,other,save,second,summary) &&
        summary.find("90 previously")==std::string::npos,
        "26: identical rounded speeds cannot override incompatible stored raw ranges");
    auto compatible=measured;
    compatible.speedRanges={{WORD{1410},WORD{1410}}};
    compatible.score=96;
    compatible.speeds="8/8 adjusted";
    check(SaveDiagnostic(root,true,compatible,save,third,summary) &&
        summary.find("90 previously, 96 now")!=std::string::npos,
        "26: history skips the latest incompatible raw speed and uses the matching baseline");
    {
        auto driftScan=[&](WORD primary,WORD retest) {
            auto scan=h;
            scan.method="Full / combined";
            scan.RecordSpeed("primary",4,speedPair(primary));
            scan.RecordSpeed("retest",4,speedPair(retest));
            scan.RecordSpeed("confirm",4,speedPair(retest));
            return scan;
        };
        const auto left=driftScan(704,675),right=driftScan(737,704);
        check(CompareHistory(left,right).find("incompatible")!=std::string::npos &&
            SaveDiagnostic(root,true,left,save,first,summary) &&
            SaveDiagnostic(root,true,right,save,second,summary) &&
            summary.find("previously")==std::string::npos,
            "26: history compares the combined speed span across all phases at a request");
        check(CompareHistory(left,driftScan(705,700)).find("incompatible")==std::string::npos,
            "26: the combined history rule still accepts small drift across phases");
    }
    auto boundary=[&](WORD readback) {
        History scan=h;
        scan.method="Full / boundary";
        std::vector<BalanceSpeedSample> rows;
        for (int x:{4,8,16}) {
            auto& row=rows.emplace_back();
            row.requestedSpeed=x;
            row.timing=speedPair(x==16 ? readback : WORD(x*CD_SPEED_1X));
            row.actualSpeed=row.timing.ActualSpeed();
            row.validReads=50;
            row.readTimeMs=160.0/x;
            row.stabilityMeasured=true;
            row.stabilityRatio=1;
            row.readErrorSignal=x==16 ? 100 : 0;
            scan.RecordSpeed("primary",x,row.timing);
        }
        const auto result=AssessBalance(rows,50,25,false,false);
        scan.score=result.score;
        scan.balancePlan+=result.PrimaryErrorPlan(true);
        return scan;
    };
    const auto atLimit=boundary(2823),above=boundary(2824);
    check(atLimit.score==35 && above.score==100 &&
        CompareHistory(atLimit,above).find("incompatible")!=std::string::npos &&
        SaveDiagnostic(root,true,atLimit,save,first,summary) &&
        SaveDiagnostic(root,true,above,save,second,summary) &&
        summary.find("first compatible")!=std::string::npos,
        "26: crossing the raw 16x limit changes scored rows and starts a separate saved baseline");
    auto adjacent=boundary(2825);
    check(SaveDiagnostic(root,true,adjacent,save,third,summary) &&
        summary.find("100 previously, 100 now")!=std::string::npos,
        "26: small readback differences still compare when the scoring range is unchanged");
    const auto lower=boundary(2903),upper=boundary(2904);
    check(lower.score==100 && upper.score==lower.score && lower.balancePlan==upper.balancePlan &&
        CompareHistory(lower,upper).find("100 previously, 100 now")!=std::string::npos,
        "26: crossing a display rounding boundary cannot change the primary range or create a score gain");
    h.drive.clear();
    check(SaveDiagnostic(root,true,h,save,third,summary) && summary.find("unavailable")!=std::string::npos &&
        HistoryKey(h).empty(),"10/26: retain reports with missing identity without comparing them");
    return failures;
}
