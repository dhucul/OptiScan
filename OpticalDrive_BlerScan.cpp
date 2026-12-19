#define NOMINMAX
#include "OpticalDrive.h"
#include "InterruptHandler.h"
#include <algorithm>

bool OpticalDrive::RunBlerScan(const DiscInfo& disc, BlerResult& result, int scanSpeed) {
    if (!RunC2Sweep(disc,result,scanSpeed,true)) return false;
    if (result.blerScan) {
        const auto& scan=*result.blerScan;
        result.hasC1Data=!result.c1Samples.empty();
        for (const auto& interval : result.c1Samples)
            result.perSecondC1.emplace_back(interval.lba,interval.errors);

        // The sweep already grouped sectors within each continuous audio range.
        AnalyzeBlerResults(result,{},scan.speed.ActualSpeed());
        for (const auto& e : scan.events) {
            if (e.readable && e.pointers) result.topWorstC2Sectors.emplace_back(e.lba,e.pointers);
        }
        auto& worst=result.topWorstC2Sectors;
        const size_t keep=(std::min)(worst.size(),size_t{10});
        std::partial_sort(worst.begin(),worst.begin()+keep,worst.end(),[](const auto& a,const auto& b) {
            return a.second!=b.second ? a.second>b.second : a.first<b.first;
        });
        worst.resize(keep);
        if (!g_interrupt.IsInterrupted()) PrintBlerReport(disc,result);
    }
    // The Pioneer fallback presents its own hardware report.
    if (!g_interrupt.IsInterrupted()) return true;
    result.aborted=true;
    result.qualityRating.clear();
    if (result.blerScan) result.blerScan->completed=false;
    return false;
}
