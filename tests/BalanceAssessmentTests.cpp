#define NOMINMAX
#include "../DiscBalanceAssessment.h"
#include <iostream>
#include <limits>
#include <sstream>

int RunBalanceAssessmentTests() {
    int failed=0;
    auto check=[&](bool ok,const char* label) { std::cout<<(ok?"[PASS] ":"[FAIL] ")<<label<<'\n'; if(!ok) ++failed; };
    Diagnostics::BalanceReadRepeats repeats;
    repeats.Record(true,90,12);
    repeats.Record(true,10,0);
    repeats.Record(true,30,6);
    check(repeats.bestMs==10 && repeats.worstMs==90 && repeats.c2Total==18 &&
        repeats.c2PositiveReads==2 && repeats.successfulReads==3 && repeats.AverageC2()==6,
        "26: a faster clean repeat cannot erase C2 from slower successful reads");
    repeats.Record(false,1,999);
    check(repeats.successfulReads==3 && repeats.failedReads==1 && repeats.c2Total==18 && repeats.AverageC2()==6 && repeats.bestMs==10,
        "26: failed transfers do not dilute C2 averages or supply valid counters/timing");
    Diagnostics::BalanceReadRepeats reversed;
    reversed.Record(true,30,6);reversed.Record(true,10,0);reversed.Record(true,90,12);
    check(reversed.c2Total==repeats.c2Total && reversed.AverageC2()==repeats.AverageC2() &&
        reversed.bestMs==repeats.bestMs,
        "26: repeat ordering affects neither retained C2 observations nor fastest timing");
    auto clean=[] {
        std::vector<Diagnostics::BalanceSpeedSample> rows;
        for (int speed : {4,8,16,24,32,40}) {
            Diagnostics::BalanceSpeedSample r;
            r.requestedSpeed=r.actualSpeed=speed;
            r.validReads=50;
            r.readTimeMs=160.0/speed;
            r.stabilityRatio=1;
            r.stabilityMeasured=true;
            rows.push_back(r);
        }
        return rows;
    };
    auto assess=[](const auto& rows) {return Diagnostics::AssessBalance(rows,50,25,false,false);};
    auto rows=clean();
    auto full=assess(rows);
    {
        // PX-891SAF PLUS report, 345426 sectors. Only the 10x and 16x
        // timings qualify, although all three high-speed drops were observed.
        auto sample=clean();
        sample[0].actualSpeed=10;
        sample[0].readTimeMs=68.7241;
        sample[0].jitterCV=0.1328;
        sample[0].stabilityRatio=1.02;
        sample[1].redundant=true;
        sample[2].readTimeMs=39.4951;
        sample[2].jitterCV=0.1248;
        sample[2].stabilityRatio=1.04;
        sample[2].sustainedDelay=0.052;
        for (int i=3;i<6;++i) sample[i].actualSpeed=0;
        Diagnostics::BalanceReadEvidence evidence;
        auto replay=[&] {return Diagnostics::AssessBalance(sample,50,25,false,false,evidence);};
        evidence.RecordSpeedDrop(24,1,2,4200,4000); // exactly 5%
        evidence.RecordSpeedDrop(32,1,2,5645,0);
        evidence.RecordSpeedDrop(32,1,2,CD_SPEED_MAX,2823);
        evidence.RecordSpeedDrop(40,1,2,2823,7057);
        evidence.RecordSpeedDrop(40,2,1,7057,2823);
        check(evidence.speedDrops.empty() && replay().score==96,
            "26: no slowdown inferred from jitter, absent polls, rising rates or an inward seek");
        evidence.RecordSpeedDrop(24,297446,306810,4234,2823);
        const int once=replay().score;
        evidence.RecordSpeedDrop(32,316290,325886,5645,2823);
        const int twice=replay().score;
        evidence.RecordSpeedDrop(40,316290,325886,7057,5645);
        auto adjusted=replay();
        check(once<96 && twice<once && twice>adjusted.score && adjusted.score==64 &&
            adjusted.fullScore==64 && adjusted.timingBase==96 && adjusted.partial &&
            !adjusted.compared[4],"26: successive outer-edge drops lower both scores without qualifying excluded timings");
        evidence.RecordPass("primary",24,{50,150,0});
        check(replay().score==12 && replay().fullScore==12,
            "26: a third of sample reads failing retains 18 percent of the 64 remaining points");

        // A later scan dropped to 10x on the 32x pass. The 24x mismatch
        // and the failed cache read are independent of the three slowdowns.
        evidence={};
        sample[2].sustainedDelay=0.0720815;
        evidence.RecordSpeedDrop(24,297446,306810,4234,2823);
        evidence.RecordSpeedDrop(32,316290,325886,5645,1764);
        evidence.RecordSpeedDrop(40,316290,325886,7057,5645);
        const int timingOnly=replay().score;
        evidence.failedReads=1;
        const int withCacheFailure=replay().score;
        evidence.mismatchSites=1;
        const auto last=replay();
        check(timingOnly==54 && withCacheFailure==49 && last.score==44 && last.fullScore==44 &&
            !last.recommendationAvailable,"26: a cache failure and a mismatch lower 54 to 49 and then 44");
    }
    {
        // A clean fastest read at every address must not hide slower repeats.
        auto repeated=[&](int slowSites,double ratio) {
            Diagnostics::BalanceStability stability;
            for (int i=0;i<50;++i) {
                Diagnostics::BalanceReadRepeats timed;
                timed.Record(true,5,0);
                timed.Record(true,i<slowSites ? 5*ratio : 5,0);
                stability.Record(timed);
            }
            auto sweep=clean();
            sweep[4].stabilityRatio=stability.MeanRatio();
            sweep[4].sustainedDelay=stability.SustainedDelay();
            return assess(sweep);
        };
        const auto isolated=repeated(1,3.4), scattered=repeated(8,1.5);
        const auto sustained=repeated(50,1.5), doubled=repeated(50,2.0);
        check(isolated.score>=98 && isolated.stabilityScore<100 &&
            scattered.score<isolated.score && sustained.score<scattered.score &&
            doubled.score<sustained.score && doubled.score==60 && doubled.fullScore==60,
            "26: an isolated stall stays visible while repeated delays progressively lower both scores");
        auto sweep=clean();
        for (auto& r:sweep) {r.stabilityRatio=1.5;r.sustainedDelay=1.0/3;}
        check(assess(sweep).score==sustained.score,
            "26: a similarly unstable baseline cannot conceal sustained repeat delays");
        sweep=clean();
        sweep[0].jitterCV=0.15;
        sweep[1].jitterCV=0.25;
        check(assess(sweep).jitterScore==90 && assess(sweep).score<100,
            "26: a ten-point CV rise is visible even when baseline jitter has not doubled");
        sweep=clean();
        sweep.resize(2);
        sweep[1].readTimeMs=21;
        const auto nearIdeal=assess(sweep);
        sweep[1].readTimeMs=25;
        const auto shortfall=assess(sweep);
        check(nearIdeal.score==100 && shortfall.scalingScore==84 && shortfall.score<nearIdeal.score &&
            shortfall.timingPenalty[1]==0,
            "26: partial speed gains lower scaling before a plateau without inventing a regression");
        sweep=clean();
        sweep[2].validReads=45;
        const auto reduced=assess(sweep);
        sweep[2].validReads=46;
        const auto better=assess(sweep);
        check(reduced.errorScore==60 && reduced.score==60 && better.score>reduced.score &&
            better.score==better.errorScore && better.score<75,
            "26: ten percent missing coverage no longer jumps from a 60 sub-score to a perfect verdict");
        std::ostringstream math;
        Diagnostics::PrintBalanceCalculation(math,reduced,true);
        check(math.str().find("coverage limit 60  |  applied limit 60")!=std::string::npos &&
            math.str().find("Primary score = max(0, min(100, 60) - 0) = 60")!=std::string::npos,
            "26: the audit trail shows the measured coverage cap even with perfect timing");
        sweep=clean();
        sweep[3].readErrorSignal=6;
        const auto wider=assess(sweep);
        check(wider.score==100 && wider.fullScore==80 && wider.fullErrorScore==80,
            "26: moderate errors above 16x limit only the wider result");
    }
    Diagnostics::BalanceReadRepeats recovered;
    recovered.Record(false,1000,999);recovered.Record(true,10,0);recovered.Record(true,10,0);
    Diagnostics::BalanceReadEvidence failures;
    failures.RecordPass("primary",4,{recovered.failedReads,recovered.successfulReads+recovered.failedReads});
    const auto failedRepeat=Diagnostics::AssessBalance(rows,50,25,false,false,failures);
    std::ostringstream failedReport;
    Diagnostics::PrintBalanceRipRecommendation(failedReport,failedRepeat);
    check(recovered.c2Total==0 && recovered.failedReads==1 &&
        failedRepeat.available && failedRepeat.score==18 && failedRepeat.fullScore==18 &&
        !failedRepeat.recommendationAvailable && failedRepeat.suggestedSpeed==0 &&
        failedReport.str().find("Failed read attempts: 1")!=std::string::npos &&
        Diagnostics::BalanceExtractionGuidance(failedRepeat).find("failed read attempts")!=std::string::npos,
        "26: successful retries preserve failure evidence without inventing C2 and withhold rip advice");
    {
        Diagnostics::BalanceReadEvidence mixed;
        mixed.RecordPass("primary",4,{1,150});
        mixed.RecordPass("retest",4,{3,30});
        mixed.RecordPass("confirmation",40,{0,600});
        const auto failedRetest=Diagnostics::AssessBalance(rows,50,25,false,false,mixed);
        check(failedRetest.score==55 && failedRetest.cumulativeKeep==92 && failedRetest.readEvidence.failedReads==4 &&
            failedRetest.readEvidence.worstPass.attempted==30 && !failedRetest.recommendationAvailable,
            "26: later good confirmations do not dilute a failing retest");
        mixed.RecordPass("confirmation",16,{6,24});
        const auto failedConfirm=Diagnostics::AssessBalance(rows,50,25,false,false,mixed);
        check(failedConfirm.score==27 && failedConfirm.fullScore==27 &&
            failedConfirm.readEvidence.worstRequest==16 && failedConfirm.readEvidence.failedReads==10,
            "26: command failures can drive the score below the relative score floor");
        Diagnostics::BalanceReadEvidence equal;
        std::vector<int> scores;
        for (const auto& row:rows) {
            equal.RecordPass("primary",row.requestedSpeed,{50,scores.empty() ? 150 : 151});
            const auto result=Diagnostics::AssessBalance(rows,50,25,false,false,equal);
            scores.push_back(result.score);
            check(result.score==result.fullScore && result.readEvidence.targetFailures==int(scores.size())*50,
                "26: both ranges retain the cumulative failures from every pass");
        }
        check(scores==std::vector<int>{18,12,9,7,5,3},
            "26: 50 through 300 failures at a constant worst-pass rate strictly lower the score");
        Diagnostics::BalanceReadEvidence reversePasses;
        reversePasses.RecordConfirmation(16,{6,24},8);
        reversePasses.RecordPass("retest",4,{3,30});
        reversePasses.RecordPass("primary",4,{1,150});
        mixed={};
        mixed.RecordPass("primary",4,{1,150});
        mixed.RecordPass("retest",4,{3,30});
        mixed.RecordConfirmation(16,{6,249},8);
        auto evaluate=[&](const auto& e){return Diagnostics::AssessBalance(rows,50,25,false,false,e);};
        check(evaluate(mixed).score==evaluate(reversePasses).score &&
            evaluate(mixed).cumulativeKeep==evaluate(reversePasses).cumulativeKeep &&
            mixed.worstPass.attempted==249 && mixed.worstPass.failureBasis==25,
            "26: pass order and extra successful confirmations cannot change the penalty");
        for (int failedCount:{4,13}) {
            Diagnostics::BalanceReadEvidence normal,expanded;
            normal.RecordConfirmation(24,{failedCount,25},8);
            expanded.RecordConfirmation(24,{failedCount,34},8);
            const int prior=evaluate(normal).score;
            check(prior==(failedCount==4 ? 45 : 0) && evaluate(expanded).score==prior,
                "26: confirmation rates keep their original scale when the suspect list expands");
            expanded.mismatchSites=1;
            const auto mismatch=evaluate(expanded);
            expanded.mismatchSites=0;
            expanded.RecordPass("primary",24,{1,151});
            const auto extraFailure=evaluate(expanded);
            check(mismatch.score==(prior ? 41 : 0) && extraFailure.score==(prior ? 41 : 0),
                "26: neither a mismatch nor an additional failed sample can improve the score");
        }
    }
    {
        Diagnostics::BalanceReadEvidence evidence;
        auto score=[&] {return Diagnostics::AssessBalance(rows,50,25,false,false,evidence);};
        evidence.mismatchSites=1;
        const auto mismatch=score();
        check(mismatch.score==90 && mismatch.fullScore==90 && !mismatch.recommendationAvailable &&
            Diagnostics::BalanceExtractionGuidance(mismatch).find("audio bytes differed")!=std::string::npos,
            "26: a single mismatching LBA reduces both scores and blocks extraction advice");
        evidence.readCdC2Total=62000;
        check(score().score==32,"26: disagreement lowers the 35-point C2 floor");
        evidence.failedReads=1;
        check(score().score==29,"26: a preparation failure and mismatch both cost points after C2");
        evidence.RecordPass("retest",4,{1,50});
        const auto combined=score();
        check(combined.score==26 && combined.fullScore==26 &&
            combined.ApplyReadDeductions(2).finalScore==0 && combined.ApplyReadDeductions(0).finalScore==0,
            "26: target, setup and audio deductions each cost at least one remaining point and stop at zero");
        bool monotone=true;
        int previous=combined.score;
        for (int sites=2;sites<=50;++sites) {
            evidence.mismatchSites=sites;
            const auto next=score();
            monotone &= next.score<=previous && next.score>=0 && next.fullScore==next.score;
            previous=next.score;
        }
        check(monotone && previous==0,"26: more affected audio addresses cannot improve the score");
    }
    failures.hardwareCuTotal=2;
    const auto both=Diagnostics::AssessBalance(rows,50,25,false,false,failures);
    check(Diagnostics::BalanceExtractionGuidance(both).find("Uncorrectable")!=std::string::npos,
        "26: uncorrectable evidence retains priority over recovered read failures");
    Diagnostics::BalanceReadEvidence c2Evidence;
    c2Evidence.readCdC2Total=repeats.c2Total;
    auto observedC2=Diagnostics::AssessBalance(rows,50,25,false,false,c2Evidence);
    std::ostringstream c2Report;
    Diagnostics::PrintBalanceRipRecommendation(c2Report,observedC2);
    check(observedC2.available && observedC2.score==90 && observedC2.fullScore==90 && !observedC2.recommendationAvailable &&
        observedC2.suggestedSpeed==0 &&
        Diagnostics::BalanceExtractionGuidance(observedC2).find("READ CD C2 pointers reported")!=std::string::npos &&
        c2Report.str().find("successful reads: 18")!=std::string::npos,
        "26: positive sample C2 limits otherwise perfect timing and blocks advice");
    {
        Diagnostics::BalanceReadEvidence aggregate;
        aggregate.readCdC2Total=62000;
        const auto bounded=Diagnostics::AssessBalance(rows,50,25,false,false,aggregate);
        check(bounded.minimumPositiveReads==27 && bounded.score==35 && bounded.fullScore==35 &&
            !bounded.recommendationAvailable,"26: a total of 62000 pointers alone cannot be scored as a single positive read");
        Diagnostics::BalanceReadEvidence concentrated;
        concentrated.pointerSites=1;
        concentrated.RecordPass("confirmation",40,{0,620,62000});
        concentrated.RecordPass("primary",4,{0,150,0});
        auto severe=Diagnostics::AssessBalance(rows,50,25,false,false,concentrated);
        check(severe.pointerSiteCap==90 && severe.pointerRateCap==35 &&
            severe.score==35 && severe.fullScore==35 && !severe.recommendationAvailable &&
            severe.readEvidence.readCdC2Total==62000,
            "26: high C2 per successful read in confirmation constrains both scores despite other clean passes");
        Diagnostics::BalanceReadEvidence scattered;
        scattered.RecordPass("primary",40,{0,150,5});
        scattered.pointerSites=5;
        auto widespread=Diagnostics::AssessBalance(rows,50,25,false,false,scattered);
        check(widespread.pointerSiteCap==60 && widespread.pointerRateCap==100 &&
            widespread.score==60 && widespread.fullScore==60,
            "26: five distinct C2 addresses cost more than a single affected address");
        scattered.pointerSites=1;
        check(Diagnostics::AssessBalance(rows,50,25,false,false,scattered).score==90,
            "26: repeats at one address do not manufacture additional damaged sites");
        Diagnostics::BalanceReadEvidence weak;
        weak.pointerSites=1;
        weak.RecordPass("primary",40,{1,101,600});
        check(Diagnostics::AssessBalance(rows,50,25,false,false,weak).pointerRateCap==80,
            "26: failed commands cannot dilute the observed pointer count per successful read");
    }
    check(full.available && !full.partial && full.score==100 && full.haveFullScore && full.suggestedSpeed==40,
        "26: a complete verified sweep retains its full range and recommendation");
    for (size_t i=2;i<rows.size();++i) rows[i].actualSpeed=0;
    auto limited=assess(rows);
    check(limited.available && limited.partial && limited.maximumMeasuredSpeed==8 && limited.suggestedSpeed==8 && !limited.haveFullScore,
        "26: only verified 4x/8x produces an 8x limit and no high-speed assessment");
    check(limited.compared==std::vector<bool>({true,true,false,false,false,false}),
        "26: unknown-speed rows are excluded from every scoring input");
    for (size_t i=2;i<rows.size();++i) {
        rows[i].readTimeMs=1000000;
        rows[i].jitterCV=10000;
        rows[i].sustainedDelay=1;
        rows[i].stabilityRatio=10000;
        rows[i].readErrorSignal=1000000;
        rows[i].validReads=0;
        rows[i].c1Rate=100000;
        rows[i].secondStageRate=100000;
        rows[i].hardwareSamples=15;
    }
    auto polluted=assess(rows);
    check(polluted.score==limited.score && polluted.errorScore==limited.errorScore &&
        polluted.jitterScore==limited.jitterScore && polluted.scalingScore==limited.scalingScore &&
        polluted.stabilityScore==limited.stabilityScore && polluted.suggestedSpeed==limited.suggestedSpeed,
        "26: extreme or failed unknown-speed rows cannot change qualified scores");
    auto noQualifiedHardware=Diagnostics::AssessBalance(rows,50,25,true,false);
    check(!noQualifiedHardware.usingHwEcc && noQualifiedHardware.score==limited.score,
        "26: hardware observations at unknown speeds cannot choose the scoring backend");
    rows=clean();
    rows[2].actualSpeed=0;
    rows[4].actualSpeed=0;
    rows[5].actualSpeed=0;
    auto gap=assess(rows);
    std::vector<Diagnostics::BalanceSpeedSample> compact{rows[0],rows[1],rows[3]};
    auto compactResult=assess(compact);
    check(gap.available && gap.suggestedSpeed==24 && gap.previousRow[3]==1 &&
        gap.score==compactResult.score && gap.scalingScore==compactResult.scalingScore,
        "26: internal unverified gaps are excluded rather than used as adjacent comparisons");
    rows=clean();
    double ms=10;
    for(auto& r:rows) {r.readTimeMs=ms;ms*=2;}
    auto worsening=assess(rows);
    check(worsening.available && worsening.scalingScore==0 && worsening.score<50 && worsening.suggestedSpeed==4 && worsening.timingPenalty.back()==2,
        "26: verified 10-to-320ms regression is retained and limits recommendation to 4x");
    rows=clean();
    for(auto& r:rows) r.readTimeMs=10;
    auto plateau=assess(rows);
    check(plateau.available && plateau.scalingScore<100 && plateau.suggestedSpeed==4,
        "26: a plateau across distinct verified speeds is evidence, not a clamping shortcut");
    rows=clean();
    rows.resize(2); rows[0].readTimeMs=40; rows[1].readTimeMs=39;
    auto nearEqual=assess(rows);
    check(nearEqual.available && nearEqual.scalingScore<100 && nearEqual.suggestedSpeed==4,
        "26: near-equal times at genuinely different speeds do not erase the baseline");
    rows=clean();
    const int clamped[]={4,4,8,8,16,16};
    for(size_t i=0;i<rows.size();++i) { rows[i].actualSpeed=clamped[i];rows[i].readTimeMs=160.0/clamped[i]; }
    auto speedRepeats=assess(rows);
    check(speedRepeats.available && speedRepeats.score==100 && speedRepeats.suggestedSpeed==16 && !speedRepeats.haveFullScore &&
        std::all_of(speedRepeats.timingPenalty.begin(),speedRepeats.timingPenalty.end(),[](int p){return p==0;}) &&
        std::all_of(speedRepeats.primaryCompared.begin(),speedRepeats.primaryCompared.end(),[](bool b){return b;}),
        "26: equivalent same-speed repeats do not invent extra steps or higher recommendations");
    check(speedRepeats.suggestedRow==5 && speedRepeats.testedRequest==40 &&
        speedRepeats.suggestedActualSpeed==16 && speedRepeats.StableRow(speedRepeats.suggestedRow,false) &&
        !speedRepeats.StableRow(speedRepeats.suggestedRow,true),
        "26: repeated clamped speeds retain the selected original row for stability checks");
    for(auto& r:rows) r.actualSpeed=16;
    check(!assess(rows).available, "26: repeated requests at one actual speed stay unmeasured");
    rows=clean();
    for(size_t i=1;i<rows.size()-1;++i) rows[i].actualSpeed=0;
    rows.back().actualSpeed=8; rows.back().readTimeMs=20;
    auto lowerThanRequest=assess(rows);
    check(lowerThanRequest.available && lowerThanRequest.suggestedSpeed==8,
        "26: requesting 40x but measuring 8x cannot produce a 40x recommendation");
    rows.back().actualSpeed=20;rows.back().readTimeMs=8;
    std::swap(rows[2],rows[5]);
    const auto clampedRow=assess(rows);
    std::ostringstream cappedReport;
    Diagnostics::PrintBalanceRipRecommendation(cappedReport,clampedRow);
    check(clampedRow.recommendationAvailable && clampedRow.suggestedRow==2 && clampedRow.suggestedSpeed==20 &&
        clampedRow.testedRequest==40 && cappedReport.str().find("Tested request 40x ran at ~20x")!=std::string::npos,
        "26: a measured speed outside the request grid keeps its own row through sorting and filtering");
    rows=clean();
    rows[1].validReads=0;rows[1].readTimeMs=0;
    auto readFailure=assess(rows);
    check(readFailure.available && !readFailure.compared[1] && readFailure.errorScore==0 && readFailure.score<=35,
        "26: known-speed read failures still constrain coverage when their timings are unavailable");
    check(readFailure.firstInsufficientReadSpeed==8 && readFailure.suggestedSpeed==4,
        "26: an excluded failed 8x measurement limits the recommendation to the measured 4x baseline");
    std::ostringstream coverageReport;
    Diagnostics::PrintBalanceRipRecommendation(coverageReport,readFailure);
    check(coverageReport.str().find("Insufficient readable samples at ~8x")!=std::string::npos,
        "26: the rip recommendation explains the excluded read-coverage limit");
    rows[1].validReads=24;rows[1].readTimeMs=20;
    check(assess(rows).suggestedSpeed==4, "26: insufficient partial coverage also blocks higher recommendations");
    rows[1].validReads=25;
    check(assess(rows).suggestedSpeed==40, "26: the minimum coverage boundary remains eligible");
    rows=clean();rows[0].validReads=0;rows[0].readTimeMs=0;
    const auto baselineFailure=assess(rows);
    check(baselineFailure.available && !baselineFailure.recommendationAvailable && baselineFailure.suggestedSpeed==0,
        "26: failure at the lowest measured speed leaves no recommendation despite faster usable rows");
    rows=clean();rows[1].actualSpeed=4;rows[1].validReads=0;
    check(!assess(rows).recommendationAvailable,
        "26: a failed repeat at the same actual speed cannot be hidden by another successful request");
    rows=clean();rows[0].actualSpeed=8;rows[0].validReads=0;rows[0].readTimeMs=0;
    rows[1].actualSpeed=4;rows[1].readTimeMs=40;
    check(assess(rows).suggestedActualSpeed==4,
        "26: the coverage limit follows actual speed rather than request order");
    rows=clean();for(auto& r:rows)r.validReads=25;
    check(assess(rows).score<=35, "26: half-readable coverage never becomes a perfect balance score");
    rows=clean();rows[0].readTimeMs=std::numeric_limits<double>::quiet_NaN();
    auto invalid=assess(rows);
    check(invalid.available && !invalid.compared[0] && invalid.score>=0 && invalid.score<=100,
        "26: invalid timing rows cannot contaminate numeric scores");
    rows=clean();rows[0].actualSpeed=8;rows[0].readTimeMs=20;rows[1].actualSpeed=4;rows[1].readTimeMs=40;
    auto reordered=assess(rows);
    check(reordered.available && reordered.score==100 && reordered.previousRow[0]==1,
        "26: actual speed order controls comparisons while report indices map to original rows");
    rows=clean();for(size_t i=2;i<rows.size();++i)rows[i].actualSpeed=0;
    rows[0].hardwareSamples=rows[1].hardwareSamples=15;rows[0].c1Rate=1;rows[1].c1Rate=2;
    for(size_t i=0;i<2;++i) {rows[i].hardwareActualSpeed=rows[i].actualSpeed;rows[i].hardwareVerified=true;}
    auto pioneer=Diagnostics::AssessBalance(rows,50,25,true,true);
    rows[0].secondStageRate=500;rows[1].secondStageRate=50000;
    auto pioneerE22=Diagnostics::AssessBalance(rows,50,25,true,true);
    check(pioneer.usingHwEcc && pioneerE22.score==pioneer.score && pioneerE22.suggestedSpeed==pioneer.suggestedSpeed,
        "26: extracting the scorer preserves Pioneer E22 as diagnostic-only");
    check(pioneerE22.firstC2WarningSpeed==0,
        "26: Pioneer E22 never activates the independent C2 recommendation limit");
    auto warningSweep=[&] {
        auto data=clean();
        const double c1[]={4.53,4.53,6.33,9.2,0,0};
        const double c2[]={0,0,5.0/15,53.0/15,0,0};
        for(size_t i=0;i<data.size();++i) {
            data[i].c1Rate=c1[i];data[i].secondStageRate=c2[i];data[i].hardwareSamples=15;
            data[i].hardwareActualSpeed=data[i].actualSpeed;data[i].hardwareVerified=i<4;
        }
        return data;
    };
    {
        auto samples=warningSweep();
        auto coverageFor=[&]() {
            auto result=Diagnostics::AssessBalance(samples,50,25,true,false);
            return Diagnostics::ScoreCoverage(result,samples,true,true);
        };
        auto partial=coverageFor();
        check(partial.WiderVerified() && *partial.primaryErrors.rbegin()==16 &&
            *partial.allErrors.rbegin()==24 && partial.missingHardware==std::set<int>{32,40},
            "26: hardware errors through 24x do not extend to the 40x timing ceiling");
        samples[3].hardwareVerified=false;
        auto lowerOnly=coverageFor();
        check(!lowerOnly.WiderVerified() && lowerOnly.primaryErrors==lowerOnly.allErrors &&
            lowerOnly.missingHardware==std::set<int>{24,32,40},
            "26: no higher hardware measurements cannot support a wider score");
        samples[4].hardwareVerified=true;
        samples[4].hardwareActualSpeed=31;
        samples[4].hardwareMatchesTiming=true;
        samples[5].hardwareVerified=true;
        samples[5].hardwareMatchesTiming=false;
        auto gapCoverage=coverageFor();
        check(gapCoverage.WiderVerified() && gapCoverage.allErrors==std::set<int>{4,8,16,31} &&
            gapCoverage.missingHardware==std::set<int>{24,40},
            "26: report the measured hardware speed, flag interior gaps and exclude mismatches");
        samples[4].hardwareSamples=0;
        check(!coverageFor().WiderVerified(),"26: a matching speed without hardware samples adds no coverage");
        samples[0].hardwareVerified=false;
        auto read=Diagnostics::AssessBalance(samples,50,25,true,false);
        const auto c2=Diagnostics::ScoreCoverage(read,samples,true,true);
        const auto timing=Diagnostics::ScoreCoverage(read,samples,true,false);
        check(!read.usingHwEcc && c2.WiderVerified() && *c2.allErrors.rbegin()==40 &&
            !timing.WiderVerified() && timing.allErrors.empty(),
            "26: READ CD C2 has its own coverage and timing alone cannot claim error measurements");
    }
    {
        auto samples=warningSweep();
        samples.resize(4);
        samples[2].readErrorSignal=100;
        samples[3].readTimeMs=samples[1].readTimeMs;
        for (auto& row:samples) {row.c1Rate=4;row.secondStageRate=0;}
        auto flat=Diagnostics::AssessBalance(samples,50,25,true,false);
        samples[3].c1Rate=80;
        auto excluded=Diagnostics::AssessBalance(samples,50,25,true,false);
        check(excluded.speedFellBack[3] && !excluded.usingHwEcc && !excluded.fullUsingHwEcc &&
            !flat.usingHwEcc && excluded.errorScore==0 && flat.score==excluded.score &&
            excluded.PrimaryErrorPlan(true)==flat.PrimaryErrorPlan(true),
            "26: excluded 24x counters cannot select a different source or change the primary score");
        samples[3].readTimeMs=160.0/24;
        samples[1].hardwareVerified=samples[2].hardwareVerified=false;
        auto sparse=Diagnostics::AssessBalance(samples,50,25,true,false);
        auto ranges=Diagnostics::ScoreCoverage(sparse,samples,true,true);
        auto noBitmap=Diagnostics::ScoreCoverage(sparse,samples,true,false);
        check(!sparse.usingHwEcc && !sparse.fullUsingHwEcc && sparse.widerHardwareScore.has_value() && sparse.errorScore==0 &&
            sparse.score==35 && ranges.primaryErrors==std::set<int>{4,8,16} &&
            ranges.allErrors==std::set<int>{4,8,16,24} && noBitmap.primaryErrors.empty(),
            "26: one primary hardware speed cannot displace READ CD or claim unavailable error coverage");
        samples[1].hardwareVerified=samples[2].hardwareVerified=true;
        auto quiet=Diagnostics::AssessBalance(samples,50,25,true,false);
        check(!quiet.usingHwEcc && !quiet.fullUsingHwEcc && quiet.widerHardwareScore.has_value() && quiet.score==35,
            "26: variation confined to the wider range qualifies only the wider hardware score");
        samples[1].c1Rate=6;
        auto varied=Diagnostics::AssessBalance(samples,50,25,true,false);
        check(!varied.usingHwEcc && varied.primaryHardwareScore.has_value() &&
            varied.PrimaryErrorPlan(true)==quiet.PrimaryErrorPlan(true) && varied.score==35,
            "26: a newly eligible C1 trend cannot displace a stronger read penalty");
        samples[2].readErrorSignal=0;
        auto hardware=Diagnostics::AssessBalance(samples,50,25,true,false);
        check(hardware.usingHwEcc && hardware.PrimaryErrorPlan(true)!=varied.PrimaryErrorPlan(true),
            "26: history distinguishes hardware from pointer scores at the same requests");
    }
    {
        auto samples=warningSweep();
        for (auto& r:samples) {r.c1Rate=4;r.secondStageRate=0;r.hardwareVerified=true;}
        auto score=[&]{return Diagnostics::AssessBalance(samples,50,25,true,false);};
        for (double signal:{6.0,100.0}) {
            samples[2].readErrorSignal=signal;
            samples[2].c1Rate=67.0/15;
            const auto before=score();
            samples[2].c1Rate=68.0/15;
            const auto after=score();
            check(!before.primaryHardwareScore && after.primaryHardwareScore==100 &&
                !after.usingHwEcc && after.score==(signal==6 ? 80 : 35) &&
                before.score==after.score && before.fullScore==after.fullScore && after.fullScore==after.score,
                "26: a single extra C1 count across the activation threshold cannot improve either score");
        }
        samples[2].readErrorSignal=0;
        for (auto& row:samples) row.c1Rate=219.99;
        check(score().score==100 && score().recommendationAvailable,
            "26: the POOR C1 cutoff does not round up an in-band rate");
        samples[5].c1Rate=220;
        check(score().score==49 && score().fullScore==49 && !score().recommendationAvailable &&
            score().poorC1Speed==40 && !score().suggestedSpeed,
            "26: a verified POOR target at the boundary constrains both scores and blocks speed advice");
        samples[5].hardwareVerified=false;
        check(score().score==100 && score().recommendationAvailable,
            "26: unverified counters cannot create an absolute C1 warning");
        for (auto& row:samples) {row.c1Rate=4;row.hardwareVerified=true;}
        samples[2].c1Rate=256;
        for (int count:{74,75,76}) {
            samples[2].secondStageRate=count/15.0;
            const auto result=score();
            check(result.errorScore==0 && result.fullErrorScore==0 && result.score==35 &&
                result.fullScore==35 && !result.recommendationAvailable && !result.suggestedSpeed,
                "26: crossing five C2 per second cannot hide severe C1 degradation");
        }
        samples[2].c1Rate=4;
        // A small C2 change cannot displace a stronger READ CD penalty.
        samples[2].readErrorSignal=100;
        for (int c1:{59,60}) for (int c2:{7,8,74,75}) {
            samples[2].c1Rate=c1/15.0;
            samples[2].secondStageRate=c2/15.0;
            const auto result=score();
            check(!result.usingHwEcc && !result.fullUsingHwEcc && result.score==35 && result.fullScore==35 &&
                result.firstC2WarningSpeed==(c2>7 ? 16 : 0),
                "26: quiet C1 and marginal hardware C2 preserve stronger READ CD evidence and independent warnings");
        }
        samples[2].readErrorSignal=0;
        samples[2].secondStageRate=8.0/15;
        check(!score().usingHwEcc && score().score==100,"26: sub-floor C2 alone cannot select hardware scoring");
        samples[2].secondStageRate=120;
        check(score().score==35 && score().errorScore==0 &&
            Diagnostics::AssessBalance(samples,50,25,true,true).score==100,
            "26: severe C2 still limits quiet C1 while Pioneer E22 remains diagnostic");
        samples[2].secondStageRate=0;
        samples[3].c1Rate=256;
        const auto wider=score();
        const auto coverage=Diagnostics::ScoreCoverage(wider,samples,true,false);
        check(!wider.usingHwEcc && wider.fullUsingHwEcc && wider.score==49 && wider.fullScore==35 && !wider.recommendationAvailable &&
            coverage.primaryErrors.empty() && coverage.WiderVerified() && !wider.widerLimitedByPrimary,
            "26: wider hardware qualifies independently of timing-only primary coverage");
        samples[3].c1Rate=7;
        samples[2].readErrorSignal=100;
        check(!score().fullUsingHwEcc && score().widerHardwareScore.has_value() && score().fullErrorScore==0,
            "26: wider read evidence remains the limiting source when hardware reports fewer problems");
        samples[2].readErrorSignal=0;
        samples[1].c1Rate=5;
        samples[2].c1Rate=256;
        samples[2].hardwareMaximumKB=2823;
        const auto atLimit=score();
        samples[2].hardwareMaximumKB=2824;
        const auto above=score();
        check(atLimit.score==35 && above.score==49 && above.fullScore==35 && above.errorScore==100 &&
            above.PrimaryErrorPlan(true)!=atLimit.PrimaryErrorPlan(true) &&
            Diagnostics::ScoreCoverage(above,samples,true,false).primaryErrors==std::set<int>{4,8},
            "26: a pass above the audio ceiling contributes only its absolute C1 limit to the primary result");
        samples.resize(3);
        const auto lastAbove=score();
        check(lastAbove.score==49 && lastAbove.fullScore==35 && lastAbove.haveFullScore &&
            Diagnostics::ScoreCoverage(lastAbove,samples,true,false).WiderVerified(),
            "26: a final hardware pass over the raw 16x ceiling extends coverage without another timing row");
        samples[2].hardwareMaximumKB=2823;
        check(!score().haveFullScore,"26: no redundant wider score at the exact hardware ceiling");
        auto pair=clean();
        pair.resize(2);
        for (auto& r:pair) r.actualSpeed=4;
        for (WORD kb:std::array<WORD,3>{700,735,719}) pair[0].timing.Record(true,kb);
        for (WORD kb:std::array<WORD,3>{701,736,717}) pair[1].timing.Record(true,kb);
        check(!Diagnostics::BalanceSpeedsMatch(pair[0].timing,pair[1].timing) &&
            pair[0].SpeedKB()==pair[1].SpeedKB() && !assess(pair).available,
            "26: overlapping equal-mean readbacks cannot establish two distinct speeds");
        pair=clean();
        pair[1].jitterCV=0.32;
        check(assess(pair).jitterScore==0 && assess(pair).suggestedSpeed==4,
            "26: severe between-address jitter limits advice below the affected speed");
    }
    rows=warningSweep();
    auto verifiedBaseline=Diagnostics::AssessBalance(rows,50,25,true,false);
    rows[0].hardwareVerified=false;
    auto missingBaseline=Diagnostics::AssessBalance(rows,50,25,true,false);
    check(verifiedBaseline.usingHwEcc && !missingBaseline.usingHwEcc &&
        verifiedBaseline.suggestedSpeed==16 && missingBaseline.suggestedSpeed==16 &&
        missingBaseline.firstC2WarningSpeed==24 && missingBaseline.recommendationAvailable,
        "26: removing baseline verification cannot lift a verified 24x C2 warning or raise the 16x recommendation");
    rows[0].hardwareSamples=0;rows[0].hardwareActualSpeed=0;
    check(Diagnostics::AssessBalance(rows,50,25,true,false).suggestedSpeed==16,
        "26: completely missing baseline counters still preserve other verified C2 limits");
    rows=warningSweep();rows[3].validReads=0;rows[3].readTimeMs=0;
    auto missingTiming=Diagnostics::AssessBalance(rows,50,25,true,false);
    check(!missingTiming.compared[3] && missingTiming.firstC2WarningSpeed==24 && missingTiming.suggestedSpeed<=16,
        "26: independent hardware C2 evidence survives insufficient timing coverage at its speed");
    rows=warningSweep();rows[3].hardwareActualSpeed=8;
    auto otherPhaseSpeed=Diagnostics::AssessBalance(rows,50,25,true,false);
    check(otherPhaseSpeed.firstC2WarningSpeed==8 && otherPhaseSpeed.suggestedSpeed==4,
        "26: the C2 limit follows the measured hardware speed rather than the requested or timing speed");
    rows=warningSweep();rows[0].secondStageRate=0.75;
    auto noLowerSpeed=Diagnostics::AssessBalance(rows,50,25,true,false);
    check(noLowerSpeed.available && !noLowerSpeed.recommendationAvailable && noLowerSpeed.suggestedSpeed==0 &&
        noLowerSpeed.firstC2WarningSpeed==4,
        "26: a C2 warning at the lowest measured speed leaves the recommendation unestablished");
    rows[0].validReads=0;rows[0].readTimeMs=0;
    auto lowerFailure=Diagnostics::AssessBalance(rows,50,25,true,false);
    check(lowerFailure.available && !lowerFailure.recommendationAvailable && lowerFailure.firstC2WarningSpeed==4,
        "26: excluding the lowest timing row cannot erase its separately verified hardware C2 warning");
    rows=warningSweep();rows[0].hardwareVerified=false;rows[3].hardwareVerified=false;
    auto unverifiedCounter=Diagnostics::AssessBalance(rows,50,25,true,false);
    check(unverifiedCounter.firstC2WarningSpeed==0 && unverifiedCounter.recommendationAvailable,
        "26: unverified counters do not invent a verified speed limit");
    rows=warningSweep();rows[0].hardwareVerified=false;rows[3].secondStageRate=0.5;
    auto boundary=Diagnostics::AssessBalance(rows,50,25,true,false);
    rows[3].secondStageRate=std::nextafter(0.5,1.0);
    auto aboveBoundary=Diagnostics::AssessBalance(rows,50,25,true,false);
    check(boundary.firstC2WarningSpeed==0 && aboveBoundary.firstC2WarningSpeed==24 && aboveBoundary.suggestedSpeed==16,
        "26: the existing C2 threshold remains strictly greater than 0.5 per measured second");
    rows=warningSweep();rows[3].secondStageRate=std::numeric_limits<double>::quiet_NaN();
    check(Diagnostics::AssessBalance(rows,50,25,true,false).firstC2WarningSpeed==0,
        "26: invalid rates cannot create an absolute C2 limit");
    auto clearedWarning=noLowerSpeed;
    clearedWarning=assess(clean());
    check(clearedWarning.firstC2WarningSpeed==0 && clearedWarning.recommendationAvailable && clearedWarning.suggestedSpeed==40,
        "26: a new measured sweep resets an old unavailable recommendation and old C2 limits");
    auto reused=limited;
    reused=assess(clean());
    check(reused.available && !reused.partial && reused.haveFullScore && reused.suggestedSpeed==40,
        "26: a new complete sweep clears previous limited-range state");
    rows=clean();for(auto& r:rows)r.actualSpeed=0;reused=assess(rows);
    check(!reused.available && reused.suggestedSpeed==0 && reused.score==0,
        "26: losing measurement coverage clears old scores and speed recommendations");
    rows=clean();
    rows.resize(4);
    rows[3].readTimeMs=rows[1].readTimeMs;
    rows[3].readErrorSignal=100;
    const auto regression=assess(rows);
    const auto covered=Diagnostics::ScoreCoverage(regression,rows,false,true);
    check(regression.speedFellBack[3] && !covered.WiderVerified() && !covered.allErrors.count(24),
        "26: an excluded 24x error row cannot advertise wider scoring coverage");
    std::ostringstream advice;
    Diagnostics::PrintBalanceRipRecommendation(advice,full);
    check(advice.str().find("OptiScan Copy and Rip Tracks automatically")!=std::string::npos,
        "26: manual speed advice distinguishes automatic extraction defaults");
    rows=clean();
    rows.resize(2);
    for (int i=0;i<2;++i) {
        rows[i].actualSpeed=7;
        for (int n=0;n<2;++n) rows[i].timing.Record(true,i ? 1168 : 1296);
    }
    const auto sortedRaw=assess(rows);
    check(sortedRaw.available && sortedRaw.previousRow[0]==1 && sortedRaw.timingPenalty[0]==2,
        "26: distinct raw rates sort independently of their identical rounded labels");
    return failed;
}

