// Menu 33. Experimental raw observations only.
#define NOMINMAX
#include "LiteOnMeasurementWorkflow.h"

namespace {
struct ServoMode {
    using Result=FeTeResult;
    using Sample=FeTeSample;
    static constexpr auto probe=&ScsiDrive::SupportsLiteOnFeTe;
    static constexpr auto state=&ScsiDrive::FeTeState;
    static constexpr auto start=&ScsiDrive::LiteOnFeTeStart;
    static constexpr auto poll=&ScsiDrive::LiteOnFeTePoll;
    static constexpr auto stop=&ScsiDrive::LiteOnFeTeStop;
    static constexpr auto print=&OpticalDrive::PrintFeTeReport;
    static constexpr auto first=&Sample::fe;
    static constexpr auto second=&Sample::te;
    static constexpr auto firstName="FE";
    static constexpr auto secondName="TE";
    static constexpr auto title="Focus / Tracking-Error";
    static constexpr auto support="FE/TE";
    static constexpr auto fields="focus or tracking error";
    static constexpr auto columns="focus_error,tracking_error";
    static constexpr auto layout="4-5 unsigned BE16 FE, 6-7 unsigned BE16 TE";
    static constexpr auto log=L"fete_scan.csv";
    static constexpr auto partial=L"fete_scan_partial.csv";
    static constexpr auto saveFailure="Measurements complete. Could not replace the FE/TE log.\n";
    static constexpr auto saved="FE/TE log saved.\n";
    static constexpr auto partialFailure="Could not save the partial FE/TE log.\n";
    static constexpr auto cancelled="FE/TE scan cancelled.\n";

    static void SetFormat(Result&,ScsiDrive&) {}
    static const char* Format(const Result&) { return "DF 08 02 (16 bytes)"; }
    static DWORD PacketSize(const Result&) { return 16; }

    static void Record(Result& result,const Sample& sample) {
        const auto i=static_cast<int>(result.samples.size());
        if (!i || sample.fe>result.maxFe) {
            result.maxFe=sample.fe;
            result.maxFeSampleIndex=i;
        }
        if (!i || sample.te>result.maxTe) {
            result.maxTe=sample.te;
            result.maxTeSampleIndex=i;
        }
        result.totalFe+=sample.fe;
        result.totalTe+=sample.te;
    }
    static void Finalize(Result& result) {
        result.avgFe=double(result.totalFe)/result.samples.size();
        result.avgTe=double(result.totalTe)/result.samples.size();
    }
};
}

bool OpticalDrive::RunFeTeScan(const DiscInfo& disc, FeTeResult& result, int scanSpeed) {
    return LiteOnMeasurement::Scan<ServoMode>(m_drive,disc,result,scanSpeed);
}

bool OpticalDrive::SaveFeTeLog(const FeTeResult& result, const std::wstring& filename,
                               const std::function<bool()>& mayPublish, MeasurementReplace replace) {
    return LiteOnMeasurement::Save<ServoMode>(result,filename,mayPublish,replace);
}

int OpticalDrive::RunFeTeWorkflow(DiscInfo& disc, bool& hasTOC, const std::wstring& workDir,
                                  MeasurementReplace replace) {
    return LiteOnMeasurement::Run<ServoMode>(*this,disc,hasTOC,workDir,replace);
}

void OpticalDrive::PrintFeTeReport(const FeTeResult& r) {
    std::ostringstream report;
    report << "\n--- FE/TE Report (experimental raw values) ---\n"
           << "  Audio coverage  " << r.covered << "/" << r.totalSectors << " sectors\n"
           << "  Samples         " << r.samples.size() << "\n"
           << "  Average FE      " << std::fixed << std::setprecision(1) << r.avgFe << "\n"
           << "  Maximum FE      " << r.maxFe;
    if (r.maxFeSampleIndex>=0) report << " at LBA " << r.samples[r.maxFeSampleIndex].lba;
    report << "\n  Average TE      " << r.avgTe << "\n"
           << "  Maximum TE      " << r.maxTe;
    if (r.maxTeSampleIndex>=0) report << " at LBA " << r.samples[r.maxTeSampleIndex].lba;
    report << "\n  Fields and units are unverified. These values cannot diagnose disc or drive faults.\n";
    std::cout << report.str();
}
