#define NOMINMAX
#include "../OpticalDrive.h"
#include "../DiscFollowUp.h"
#include "../BalanceMeasurements.h"
#include "../DiscRotQuality.h"
#include "../ComprehensiveQuality.h"
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
using namespace Diagnostics;
struct ReadClock {
    static inline int tick=0;
    static std::chrono::milliseconds now() {return std::chrono::milliseconds(++tick*20);}
};
struct Simulated {
    int speed=0;
    bool noSpeed=false;
    bool clamp=false, approach=true, missingQ=false;
    int calls=0, dissent=2;
    DWORD badQ=MAXDWORD;
    void SetSpeed(int x) {speed=x;}
    bool GetActualSpeed(WORD& x,WORD&) {x=WORD((clamp?8:speed)*CD_SPEED_1X);return !noSpeed;}
    bool ReadSectorAudioOnly(DWORD at,BYTE* data) {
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
}

int RunDiagnosticEvidenceTests(const std::filesystem::path& temp) {
    using namespace Diagnostics;
    int failures=0;
    auto check=[&](bool ok,const char* message) {
        std::cout<<(ok ? "[PASS] " : "[FAIL] ")<<message<<'\n';
        if (!ok) ++failures;
    };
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
    const auto gentleGrid=BalanceGrid(plextor,24);
    check(gentleGrid.size()==24 && gentleGrid.front()==0 && gentleGrid.back()==299109 &&
        std::is_sorted(gentleGrid.begin(),gentleGrid.end()),"26: Gentle sweeps from inner to outer audio in order");
    bool local=true;
    for (DWORD at:gentleGrid) {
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
    BalanceMeasurements adaptive;
    auto pair=adaptive.Measure<ReadClock>(quiet,200,ranges,true,clear,stop,[]{},true);
    check(pair.FullyTimed() && pair.raw.successfulReads==2 && adaptive.references.count(200) &&
        adaptive.comparisons==1,"26: Gentle completes a clean pair with two independent votes");
    quiet.dissent=4;
    auto issue=adaptive.Measure<ReadClock>(quiet,200,ranges,true,clear,stop,[]{},true);
    check(issue.different && issue.raw.c2Total==7 && issue.raw.successfulReads==3,
        "26: disagreement and C2 retain all three reads in Gentle mode");
    int attempts=0;
    auto partialPair=adaptive.Measure<ReadClock>(quiet,300,ranges,true,[&](DWORD){return ++attempts!=1;},stop,[]{},true);
    check(!partialPair.FullyTimed() && partialPair.raw.successfulReads==3 && partialPair.timed.successfulReads==2,
        "26: a failed preparation cannot trigger a gentle early exit");
    Simulated d;
    BalanceMeasurements m;
    auto p=m.Measure(d,200,ranges,true,clear,stop,[]{});
    check(p.different && m.comparisons==2 && m.differences==1 && p.raw.c2Total==7,
        "26: retain last-byte disagreement and C2 from a non-winning repeat");
    History history;
    m.Record(p,200,ranges,4,"primary",history,true,true);
    auto extra=m.Extras(ranges);
    check(extra.count(199) && extra.count(201) && extra.count(1469) && m.zones[0].unstable==1,
        "26: adaptive confirmation includes suspect neighbors and additional outer samples");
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
    d.badQ=497;
    bool ok=DiscRot::FollowUp(d,disc,r,ranges,plan,settings,read,clear,stop,[](size_t){});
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
    ok=DiscRot::FollowUp(d,disc,mixed,ranges,{1101},settings,overlap,clear,stop,[](size_t){});
    check(ok && mixed.recurringAudio==1 && mixed.recurringC2==1 && mixed.persistent==1 &&
        mixed.confirmedAudio==1,"10: overlapping repeated symptoms count one persistent address");
    check(r.correlatedQ==1 && r.rawQErrors==1 && r.rawQChecked==int(plan.size()),
        "10: report Q and audio faults at the same address separately");
    DiscRotAnalysis limited;
    limited.c2Unavailable=true;limited.totalRereadTests=10;
    d.clamp=true;d.missingQ=true;
    ok=DiscRot::FollowUp(d,disc,limited,ranges,{1001},settings,read,clear,stop,[](size_t){});
    DiscRot::Finalize(limited);
    check(ok && limited.rawQMissing==1 && !limited.rawQErrors && limited.indeterminate==1 &&
        limited.followUpLimited && DiscRot::HasLimitedReadConfidence(limited),
        "10: unavailable C2 and Q and clamped speeds never establish clean coverage");
    DiscRotAnalysis missingSpeed;
    d.noSpeed=true;
    missingSpeed.history.sites[497]=C2|Sampled;
    ok=DiscRot::FollowUp(d,disc,missingSpeed,ranges,{497},settings,read,clear,stop,[](size_t){});
    check(ok && missingSpeed.targetC2==1 && !missingSpeed.persistent && missingSpeed.indeterminate==1 &&
        !missingSpeed.rawQMissing,"10: missing speed evidence preserves C2 and avoids counting a sampled Q address twice");
    d.noSpeed=false;
    DiscRotAnalysis cached;
    cached.history.sites[1001]=Failure;
    ok=DiscRot::FollowUp(d,disc,cached,ranges,{1001},settings,read,[](DWORD){return false;},stop,[](size_t){});
    check(ok && cached.confirmedAudio==0 && cached.transient==0 && cached.indeterminate==1,
        "10: cached agreement cannot establish recovery");
    bool cancel=false;
    ok=DiscRot::FollowUp(d,disc,cached,ranges,{1001},settings,read,clear,[&]{return cancel;},[&](size_t){cancel=true;});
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
    h.score=80;
    const bool firstBalance=SaveDiagnostic(root,true,h,save,first,summary) &&
        summary.find("first compatible")!=std::string::npos;
    h.score=75;
    check(firstBalance && SaveDiagnostic(root,true,h,save,second,summary) &&
        summary.find("Balance score: 80 -> 75")!=std::string::npos,
        "26: compare timestamped scores independently of disc rot history");
    h.drive.clear();
    check(SaveDiagnostic(root,true,h,save,third,summary) && summary.find("unavailable")!=std::string::npos &&
        HistoryKey(h).empty(),"10/26: retain reports with missing identity without comparing them");
    return failures;
}
