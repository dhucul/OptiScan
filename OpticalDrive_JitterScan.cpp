// Menu 31. Experimental raw observations only.
#define NOMINMAX
#include "LiteOnMeasurementWorkflow.h"

namespace {
struct JitterMode {
    using Result=JitterResult;
    using Sample=JitterSample;
    static constexpr auto probe=&ScsiDrive::SupportsLiteOnJitter;
    static constexpr auto state=&ScsiDrive::JitterState;
    static constexpr auto start=&ScsiDrive::LiteOnJitterStart;
    static constexpr auto poll=&ScsiDrive::LiteOnJitterPoll;
    static constexpr auto stop=&ScsiDrive::LiteOnJitterStop;
    static constexpr auto print=&OpticalDrive::PrintJitterReport;
    static constexpr auto first=&Sample::jitter;
    static constexpr auto second=&Sample::beta;
    static constexpr auto firstName="jitter";
    static constexpr auto secondName="beta";
    static constexpr auto title="Jitter / Beta";
    static constexpr auto support="Jitter";
    static constexpr auto fields="jitter or beta";
    static constexpr auto columns="jitter,beta";
    static constexpr auto layout="4-5 unsigned BE16 jitter, 6-7 signed BE16 beta";
    static constexpr auto log=L"jitter_scan.csv";
    static constexpr auto partial=L"jitter_scan_partial.csv";
    static constexpr auto saveFailure="Measurements complete. Could not replace the jitter log.\n";
    static constexpr auto saved="Jitter log saved.\n";
    static constexpr auto partialFailure="Could not save the partial jitter log.\n";
    static constexpr auto cancelled="Jitter / beta scan cancelled.\n";

    static void SetFormat(Result& r,ScsiDrive& d) { r.format=d.JitterState().format; }
    static const char* Format(const Result& r) { return JitterFormatName(r.format); }
    static DWORD PacketSize(const Result& r) {
        if (r.format==JitterFormat::Unknown) return 0;
        return r.format==JitterFormat::Addressed80 ? 16 : 12;
    }

    static void Record(Result& result,const Sample& sample) {
        const int index=static_cast<int>(result.samples.size());
        if (!index || sample.jitter>result.maxJitter) {
            result.maxJitter=sample.jitter;
            result.maxJitterSampleIndex=index;
        }
        if (!index || sample.beta<result.minBeta) result.minBeta=sample.beta;
        if (!index || sample.beta>result.maxBeta) result.maxBeta=sample.beta;
        result.totalJitter+=sample.jitter;
    }
    static void Finalize(Result& result) {
        long long absBeta=0;
        for (const auto& sample:result.samples) absBeta+=std::abs(sample.beta);
        result.avgJitter=double(result.totalJitter)/result.samples.size();
        result.avgAbsBeta=double(absBeta)/result.samples.size();
    }
};
}

bool OpticalDrive::RunJitterScan(const DiscInfo& disc, JitterResult& result, int scanSpeed) {
    return LiteOnMeasurement::Scan<JitterMode>(m_drive,disc,result,scanSpeed);
}

bool OpticalDrive::SaveJitterLog(const JitterResult& result, const std::wstring& filename,
                               const std::function<bool()>& mayPublish, MeasurementReplace replace) {
    return LiteOnMeasurement::Save<JitterMode>(result,filename,mayPublish,replace);
}

int OpticalDrive::RunJitterWorkflow(DiscInfo& disc, bool& hasTOC, const std::wstring& workDir,
                                  MeasurementReplace replace) {
    return LiteOnMeasurement::Run<JitterMode>(*this,disc,hasTOC,workDir,replace);
}

void OpticalDrive::PrintJitterReport(const JitterResult& r) {
    std::ostringstream report;
    report << "\n--- Jitter / Beta Report (experimental raw values) ---\n"
           << "  Audio coverage  " << r.covered << "/" << r.totalSectors << " sectors\n"
           << "  Samples         " << r.samples.size() << "\n"
           << "  Average jitter  " << std::fixed << std::setprecision(1) << r.avgJitter << "\n"
           << "  Maximum jitter  " << r.maxJitter;
    if (r.maxJitterSampleIndex>=0) report << " at LBA " << r.samples[r.maxJitterSampleIndex].lba;
    report << "\n  Beta range      " << r.minBeta << " to " << r.maxBeta
           << " (average magnitude " << r.avgAbsBeta << ")\n"
           << "  Field interpretation is provisional. No disc quality grade is assigned.\n";
    std::cout << report.str();
}
