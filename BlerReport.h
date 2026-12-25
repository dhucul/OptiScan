#pragma once
#include "QuickC2Report.h"
#include "ScanMeasurementReporting.h"

namespace BlerReport {
inline void Tracks(std::ostream& out,const BlerResult& result,const char* prefix) {
    const auto flags=out.flags();
    const auto precision=out.precision();
    out<<std::fixed<<std::setprecision(2)<<std::right;
    out<<prefix<<"Track  Audio read   C1 count   C1/sec   Pointers   Ptr/sec   Flagged   Status\n";
    for (const auto& t : result.tracks) {
        out<<prefix<<std::setw(5)<<t.number<<"  "<<std::setw(10)<<QuickC2::Position(t.readable);
        if (t.c1Sectors)
            out<<std::setw(11)<<t.c1<<std::setw(9)<<75.0*t.c1/t.c1Sectors;
        else out<<std::setw(11)<<"N/A"<<std::setw(9)<<"N/A";
        if (t.readable)
            out<<std::setw(11)<<t.pointers<<std::setw(10)<<75.0*t.pointers/t.readable<<std::setw(10)<<t.flagged;
        else out<<std::setw(11)<<"N/A"<<std::setw(10)<<"N/A"<<std::setw(10)<<"N/A";
        const char* status=t.mediaFailures ? "READ FAILURE" : t.otherFailures ? "INCOMPLETE" :
            t.warning ? "WARNING" : t.flagged ? "FLAGGED" : "READABLE";
        out<<"   "<<status<<'\n';
        if (t.unconfirmed)
            out<<prefix<<"       "<<t.unconfirmed<<" unconfirmed C2 "
               <<(t.unconfirmed==1 ? "pointer" : "pointers")<<" excluded from this track's count.\n";
        if (t.readable!=t.requested)
            out<<prefix<<"       Read "<<t.readable<<" of "<<t.requested<<" sectors. Medium failures "
               <<t.mediaFailures<<", other failures "<<t.otherFailures<<".\n";
        if (result.hasC1Data)
            out<<prefix<<"       C1 coverage "<<t.c1Sectors<<" of "<<t.requested<<" sectors ("
               <<100.0*t.c1Sectors/t.requested<<"%). C1 band "
               <<ScanQuality::C1RatingName(ScanQuality::RateC1(t.c1Sectors ? 75.0*t.c1/t.c1Sectors : 0,t.c1Sectors!=0))<<".\n";
    }
    out<<prefix<<"Flagged counts sectors with C2 pointers. Status describes the read.\n";
    out.flags(flags);
    out.precision(precision);
}

// The console and CSV must explain the same limitations, even if only one
// of the two counters is available or validation was inconclusive.
inline void Summary(std::ostream& out,const BlerResult& result,const char* prefix) {
    const auto& scan=*result.blerScan;
    QuickC2::Summary(out,result,prefix);
    out<<prefix<<'\n'<<prefix<<"Method: "<<result.measurementMethod<<'\n';
    if (scan.speedAccepted) out<<prefix<<"Speed request accepted by drive.\n";
    if (!scan.speed.Stable())
        out<<prefix<<"Speed unknown. Clusters use the default three-sector spacing.\n";
    ScanQuality::PrintConfidenceCaveat(out,result.peaks.PeakConfidence(),prefix);
    out<<prefix<<'\n'<<prefix<<"C1 reporting: "<<result.C1MeasurementLabel()<<'\n';
    PrintMethodC1Summary(out,result,prefix);
    out<<prefix<<'\n'<<prefix<<"C2 observations\n";
    if (scan.readable && !result.totalC2Errors && !scan.unconfirmedPointers)
        out<<prefix<<"Average: 0.00 pointers/sec of readable audio\n";
    QuickC2::Details(out,result,prefix);
    if (!result.observedC2Band.empty())
        out<<prefix<<"Observed C2 band: "<<result.observedC2Band<<" (pointer activity only)\n";
    if (scan.changedFormat) out<<prefix<<"A fallback changed the C2 format. Coverage is unverified.\n";
    out<<prefix<<"Quality rating: "<<result.qualityRating<<'\n';
    if (!result.CanAssessC2() && !result.HasConfirmedFailure()) {
        if (result.totalReadFailures)
            out<<prefix<<"Incomplete audio coverage prevents an overall grade.\n";
        else if (result.DriveC2Reporting()==QuickC2::Reporting::Confirmed)
            out<<prefix<<"Read warnings prevent an overall grade.\n";
        else
            out<<prefix<<"The scan lacks verified C2 coverage for an overall grade.\n";
    }
    else if (!result.hasC1Data && !result.HasConfirmedFailure())
        out<<prefix<<"C1 was unavailable. Only C2 observations can be assessed.\n";
    out<<prefix<<"Verify extracted audio independently.\n"<<prefix<<'\n';
    Tracks(out,result,prefix);
}
} // namespace BlerReport
