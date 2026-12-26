// Menu 31. Experimental raw observations only.
#define NOMINMAX
#include "LiteOnMeasurementWorkflow.h"
#include "Cl9pJitter.h"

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

    static bool ScanCl9p(ScsiDrive& drive,const DiscInfo& disc,const DiscRot::AudioRanges& ranges,
                         Result& r,const std::function<bool()>& unchanged,
                         const Cl9pBetaPrompt& requestBeta) {
        return Cl9pJitter::Reader(drive,r,unchanged).Scan(disc,ranges,requestBeta);
    }

    static bool SaveCl9p(const Result& r,const std::wstring& filename,
                         const std::function<bool()>& mayPublish,OpticalDrive::MeasurementReplace replace) {
        if (r.samples.empty() || r.cleanupFailed || r.mediumChanged || !r.totalSeconds || !r.identity ||
            r.samples.size()>Cl9pJitter::maxSeconds ||
            r.totalSeconds!=r.totalSectors/75 || r.samples.size()>r.totalSeconds ||
            r.covered!=r.samples.size()*75 ||
            (r.BetaPerSecond() && r.cl9pBlocks.size()!=r.samples.size()) ||
            (r.completed && (r.samples.size()!=r.totalSeconds || g_interrupt.IsInterrupted()))) return false;
        ArtifactTransaction stage(filename);
        const auto temp=stage.Stage(filename);
        if (temp.empty()) return false;
        std::ofstream file(temp);
        if (!file) return false;
        file << "# completed=" << (r.completed ? "true" : "false")
             << "\n# experimental=true\n# drive=ATAPI iHAS124 F CL9P\n# format=" << Format(r)
             << "\n# units=uncalibrated jitter candidate, "
             << (r.BetaEnabled() ? "experimental beta estimate in percent" : "beta unavailable")
             << "\n# lba=nominal window start, marker=firmware end timestamp in absolute binary MSF"
             << "\n# whole_seconds_planned=" << r.totalSeconds << "\n# samples=" << r.samples.size()
             << "\n# trailing_sectors_excluded=" << r.totalSectors-r.covered
             << "\n# initial_read_speed_KB_s=" << r.measuredSpeedKB << "\n";
        if (!r.reason.empty()) file << "# reason=" << r.reason << '\n';
        if (r.BetaEnabled())
            file << "# beta_cadence=" << (r.BetaPerSecond() ? "per_cd_second" : "per_minute_interval") << '\n'
                 << "# beta=separate snapshot after the primary interval, no exact LBA or time alignment\n"
                    "# beta_after_second=exclusive end in absolute CD seconds. Blank values mean no verified estimate.\n";
        file << "lba,raw_jitter_candidate,marker_minute,marker_second,marker_frame,"
                "block_id,block_first_second,block_seconds,block_count,block_mean_code,block_peak_code,raw_packet_hex";
        if (r.BetaEnabled())
            file << ",beta_after_second,beta_code,beta_high,beta_reference,beta_low,beta_estimate_pct";
        file << '\n';
        std::vector<std::vector<Sample>> blocks(r.cl9pBlocks.size());
        DWORD index=0;
        for (const auto& row:r.samples) {
            if (row.lba!=index*75 || row.blockIndex>=blocks.size()) return false;
            const auto& block=r.cl9pBlocks[row.blockIndex];
            if (r.BetaPerSecond() && (row.blockIndex!=index || block.seconds!=1 ||
                block.first!=index+Cl9pJitter::offset || block.Count()!=1)) return false;
            blocks[row.blockIndex].push_back(row);
            file << row.lba << ',' << row.jitter << ',' << (index+Cl9pJitter::offset+1)/60
                 << ',' << int(row.packet[0]) << ',' << int(row.packet[1]) << ',' << row.blockIndex
                 << ',' << block.first << ',' << block.seconds << ',' << block.Count()
                 << ',' << int(block.summary[2]) << ',' << int(block.summary[3]) << ','
                 << std::hex << std::setfill('0');
            if (row.bytes!=10) return false;
            for (DWORD i=0;i<row.bytes;++i) file << std::setw(2) << int(row.packet[i]);
            file << std::dec;
            if (block.beta && (!r.BetaEnabled() || !block.beta->Valid())) return false;
            if (r.BetaEnabled()) {
                if (block.beta && blocks[row.blockIndex].size()==block.Count()) {
                    const auto& b=*block.beta;
                    file << ',' << block.first+block.seconds << ',' << b.code << ',' << b.high << ','
                         << b.reference << ',' << b.low << ',' << std::fixed << std::setprecision(4)
                         << b.Percent();
                } else file << ",,,,,,";
            }
            file << '\n';
            ++index;
        }
        for (size_t i=0;i<blocks.size();++i)
            if (!Cl9pJitter::ValidBlock(r.cl9pBlocks[i],blocks[i])) return false;
        file.close();
        if (!file.good() || index!=r.samples.size() || (mayPublish && !mayPublish()) ||
            (r.completed && g_interrupt.IsInterrupted())) return false;
        return replace && replace(temp.c_str(),filename.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)!=0;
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
                                  MeasurementReplace replace,const Cl9pBetaPrompt& requestBeta) {
    return LiteOnMeasurement::Run<JitterMode>(*this,disc,hasTOC,workDir,replace,requestBeta);
}

void OpticalDrive::PrintJitterReport(const JitterResult& r) {
    std::ostringstream report;
    if (r.format==JitterFormat::Cl9pRaw) {
        report << "\n--- CL9P experimental jitter candidate ---\n"
               << "  One-second samples  " << r.samples.size() << "/" << r.totalSeconds
               << " in " << r.cl9pBlocks.size() << " verified intervals\n"
               << "  Raw mean           " << std::fixed << std::setprecision(1) << r.avgJitter
               << "\n  Raw maximum        " << r.maxJitter;
        if (r.maxJitterSampleIndex>=0)
            report << " near LBA " << r.samples[r.maxJitterSampleIndex].lba;
        report << "\n  Excluded tail      " << r.totalSectors%75 << " sectors\n";
        if (r.BetaEnabled()) {
            size_t count=0;
            double sum=0,lowest=100,highest=-100;
            for (const auto& block:r.cl9pBlocks) {
                if (!block.beta) continue;
                const double pct=block.beta->Percent();
                lowest=(std::min)(lowest,pct);
                highest=(std::max)(highest,pct);
                sum+=pct;
                ++count;
            }
            const DWORD expected=r.BetaPerSecond() ? r.totalSeconds : (r.totalSeconds+Cl9pJitter::offset+59)/60;
            report << "  Beta snapshots     " << count << '/' << expected
                   << (r.BetaPerSecond() ? " verified after individual CD seconds\n" :
                                           " verified after minute intervals\n");
            if (count<expected)
                report << "  Missing estimates  " << expected-count << " (blank in CSV)\n";
            if (count)
                report << "  Beta estimate      " << std::setprecision(2) << sum/count
                       << "% mean, range " << lowest << "% to " << highest << "%\n";
            else report << "  Beta unavailable. No fresh, consistent readings.\n";
        } else report << "  Beta unavailable in jitter-only mode.\n";
        report << "  Uncalibrated. No disc quality grade.\n";
        std::cout << report.str();
        return;
    }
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
