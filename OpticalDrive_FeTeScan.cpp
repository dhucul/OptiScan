// Menu 33. Experimental servo observations and CL9P span screening.
#define NOMINMAX
#include "LiteOnMeasurementWorkflow.h"
#include "ConsoleGraph.h"
#include "Cl9pCheckReport.h"

namespace {
// Use the host sectors that triggered the warning, not servo timestamps
// or a Q track number that may refer to the next track's pregap.
bool Overlaps(const ServoRegion& region,const Cl9pTrackCheck& t) {
    return region.first<t.end && region.end>t.first;
}

PeakMark RegionMark(const FeTeResult& r,const ServoRegion& region) {
    PeakMark mark=PeakMark::None;
    for (const auto& t:r.trackChecks)
        if (Overlaps(region,t)) mark=std::max(mark,t.Mark());
    if (mark==PeakMark::None) return PeakMark::Review;
    if (region.c2 || region.changed) return PeakMark::Warning;
    if (region.disputed || region.paired!=region.end-region.first)
        mark=std::max(mark,PeakMark::Unknown);
    return mark;
}

bool VerifySpans(ScsiDrive& drive,const DiscInfo& disc,FeTeResult& r,
                 const std::function<bool()>& current) {
    const auto& sweep=*r.servoSweep;
    for (const auto& row:sweep.windows) {
        for (const auto& point:row.points) {
            if (!point.flagged) continue;
            if (point.startsRun || r.regions.empty() || r.regions.back().end!=point.start)
                r.regions.push_back({point.start,point.start+point.sectors});
            else r.regions.back().end+=point.sectors;
        }
    }
    if (r.regions.empty()) return true;
    if (disc.mediaIdentity && disc.mediaIdentity==r.identity && disc.sessionCount==1 &&
        sweep.ranges.size()==1 && sweep.ranges.front().first==0 &&
        sweep.ranges.front().second+1==disc.leadOutLBA) {
        Cl9pJitter::SelectAudioTracks(disc,r.totalSectors,r.trackChecks,[&](const auto& t) {
            return std::any_of(r.regions.begin(),r.regions.end(),
                [&](const auto& region){ return Overlaps(region,t); });
        });
    }
    if (r.trackChecks.empty()) {
        std::cout << "  Audio checks skipped. A stable single-session audio TOC is required.\n";
        return true;
    }
    // Tracks, sectors and regions are all in increasing LBA order.
    size_t index=0;
    return Cl9pJitter::CheckSelectedTracks(drive,disc,r.trackChecks,current,
        [&](DWORD lba,const Cl9pPeakReview& sector) {
            while (index<r.regions.size() && r.regions[index].end<=lba) ++index;
            if (index>=r.regions.size() || lba<r.regions[index].first) return;
            auto& region=r.regions[index];
            ++region.paired;
            region.c2+=sector.c2;
            region.changed+=sector.different;
            region.disputed+=sector.disputed;
            region.tail20+=sector.tail20;
        });
}

void WriteChecks(std::ostream& file,const FeTeResult& r) {
    if (!r.completed) return;
    Cl9pReport::WriteTracks(file,r.trackChecks);
    for (const auto& region:r.regions) {
        file << "# region_" << region.first << "=end_exclusive " << region.end
             << " paired " << region.paired << " c2 " << region.c2 << " pcm_diff " << region.changed
             << " disputed " << region.disputed << " tail20 " << region.tail20
             << " result " << Cl9pReport::PeakName(RegionMark(r,region)) << " tracks ";
        bool printed=false;
        for (const auto& t:r.trackChecks) if (Overlaps(region,t)) {
            if (printed) file << '|';
            file << t.number;
            printed=true;
        }
        if (!printed) file << "none";
        file << '\n';
    }
}

void PrintChecks(const FeTeResult& r,const Console::GraphOptions& opts,int maximum) {
    if (!r.completed) return;
    if (r.regions.empty()) {
        std::cout << "  No flagged regions. No C2 or AccurateRip checks requested.\n";
        return;
    }
    if (!Accessibility::IsEnabled()) {
        std::vector<PeakMark> marks(opts.width,PeakMark::None);
        // Mark the same sample-start columns used by the 0x6C span bars.
        size_t index=0;
        for (const auto& row:r.servoSweep->windows) for (const auto& p:row.points) {
            if (!p.flagged) continue;
            while (index<r.regions.size() && r.regions[index].end<=p.start) ++index;
            if (index==r.regions.size() || p.start<r.regions[index].first) continue;
            const auto col=(std::uint64_t{p.start}-opts.firstLba)*marks.size()/opts.sectorCount;
            if (col<marks.size()) marks[col]=std::max(marks[col],RegionMark(r,r.regions[index]));
        }
        // Match DrawBarGraph's minimum three-digit vertical scale.
        std::cout << " Check " << (maximum>=1000 ? " " : "");
        Cl9pReport::Markers(marks);
        std::cout << "\n  V clear C2 + AR match   ! C2 or audio difference   X no AR match\n"
                  << "  ? incomplete or disputed   R review only   Priority  ! > X > ? > R > V\n";
    }
    if (r.trackChecks.empty()) {
        std::cout << "  Review only. No whole-track audio verification available.\n";
        return;
    }
    std::cout << "  Whole tracks    C2 flagged / checked sectors    AR = AccurateRip confidence at +6\n";
    for (const auto& t:r.trackChecks) {
        std::ostringstream line;
        line << "  Track " << t.number << "  ";
        size_t count=0;
        for (const auto& region:r.regions) if (Overlaps(region,t)) {
            if (++count<=3) line << Console::detail::FormatDiscTime(region.first) << ' ';
        }
        if (count>3) line << "+" << count-3 << " more ";
        Cl9pReport::TrackEvidence(line,t);
        std::cout << line.str() << '\n';
    }
    std::cout << "  Times mark region starts. A track warning may come from outside the region.\n";
}

// All four charts share the requested disc-time axis. Keep the largest
// observation in each column and leave unobserved columns empty.
enum class Chart { Focus, Tracking, Level, Span };
void DrawSweepGraph(const FeTeResult& r,const char* title,Chart chart) {
    const auto& sweep=*r.servoSweep;
    if (sweep.windows.empty() || sweep.ranges.empty()) return;
    Console::GraphOptions opts;
    opts.title=title;
    opts.subtitle="Highest sample per column by host position";
    opts.height=chart==Chart::Span ? 7 : 5;
    opts.colorize=false;
    opts.timedIntervals=true;
    opts.firstLba=sweep.ranges.front().first;
    opts.sectorCount=std::uint64_t{sweep.ranges.back().second}+1-opts.firstLba;
    std::vector<int> columns(opts.width,-1);
    int peak=-1;
    auto plot=[&](std::uint32_t start,int v) {
        const auto relative=std::uint64_t{start}-opts.firstLba;
        if (relative>=opts.sectorCount) return;
        const auto column=relative*columns.size()/opts.sectorCount;
        columns[column]=std::max(columns[column],v);
        if (v>peak) { peak=v; opts.peakLba=start; }
    };
    for (const auto& row:sweep.windows) {
        switch (chart) {
        case Chart::Focus: plot(row.start,row.reply.reading.s24); break;
        case Chart::Tracking: plot(row.start,row.reply.reading.s75); break;
        case Chart::Level: plot(row.start,row.signal.level); break;
        case Chart::Span:
            for (const auto& point:row.points)
                if (point.positioned) plot(point.start,point.span);
            break;
        }
    }
    if (peak>=0) Console::DrawBarGraph(columns,std::max(1,peak),opts);
    if (chart==Chart::Span) PrintChecks(r,opts,peak);
}

void PrintSpanIndicators(const FeTeResult& r) {
    const auto& sweep=*r.servoSweep;
    using Point=Cl99Servo::SpanPoint;
    const Point *first=nullptr,*peak=nullptr;
    unsigned end=0,failures=0,count=0,assessed=0,regions=0;
    std::cout << "\n  0x6C span - possible disc defects (experimental)\n"
              << "  Flags need 3 consecutive elevated samples. Q checks are separate.\n";
    auto finish=[&] {
        if (!first) return;
        ++regions;
        std::cout << "  Inspect track " << unsigned(first->track) << " at host LBAs "
                  << first->start << "-" << end-1 << ". Peak span " << peak->span
                  << " at " << peak->start << ", local median " << peak->baseline
                  << ", threshold " << peak->threshold << ". Q CRC failures "
                  << failures << "/" << end-first->start << ".";
        if (regions<=r.regions.size()) {
            const auto& region=r.regions[regions-1];
            if (!r.trackChecks.empty()) std::cout << " Region C2 " << region.c2 << '/' << region.paired
                << ", audio differences " << region.changed
                << (region.paired!=region.end-region.first ? " (incomplete)" : "");
            std::cout << "  " << Cl9pReport::PeakName(RegionMark(r,region));
        }
        std::cout << '\n';
        first=nullptr;
        failures=0;
    };
    for (const auto& row:sweep.windows) {
        for (const auto& p:row.points) {
            ++count;
            if (p.threshold>0) ++assessed;
            if (first && (!p.flagged || p.startsRun)) finish();
            if (!p.flagged) continue;
            if (!first) first=peak=&p;
            if (p.span>peak->span) peak=&p;
            end=p.start+p.sectors;
            failures+=p.badCrc;
        }
    }
    finish();
    std::cout << "  Span samples assessed " << assessed << "/" << count
              << ". Regions to inspect " << regions << ".\n";
    if (!assessed) std::cout << "  Insufficient positioned samples or local baseline.\n";
    else if (!regions) std::cout << "  No sustained span increase in the assessed samples.\n";
    std::cout << "  A flag cannot establish audio damage or identify a drive fault.\n";
}

// Keep one CSV row per FE/TE measurement. Store the additional samples in
// that row so a cancelled or failed publication cannot leave two files out of sync.
bool WriteSpanProfile(std::ostream& file,const Cl99Servo::Window& row,bool completed) {
    if (row.points.empty() || row.points.front().span!=row.signal.span) return false;
    unsigned at=row.start,failures=0,assessed=0,flags=0;
    int peak=-1;
    for (const auto& p:row.points) {
        if (p.start!=at || !p.sectors || p.sectors>224 || p.badCrc>p.sectors ||
            p.span<0 || p.span>1023 || (p.flagged && (!p.positioned || !p.Elevated()))) return false;
        if (p.positioned) peak=std::max(peak,p.span);
        if (p.threshold>0) ++assessed;
        if (p.flagged) ++flags;
        failures+=p.badCrc;
        at+=p.sectors;
    }
    if (at!=row.start+row.sectors) return false;
    file << ',' << failures << ',' << row.points.size() << ',';
    if (peak>=0) file << peak;
    file << ',' << (completed ? assessed : 0) << ',' << (completed ? flags : 0)
         << ',' << (!completed || !assessed ? "unassessed" : flags ? "inspect" : "no_flag") << ',';
    for (const auto& p:row.points) {
        if (p.start!=row.start) file << '|';
        file << p.start << ':' << p.sectors << ':' << p.span << ':' << p.badCrc << ':'
             << p.before << ':' << p.after << ':' << unsigned(p.track) << ':' << unsigned(p.endTrack)
             << ':' << p.gains[0] << ':' << p.gains[1] << ':' << p.gains[2] << ':' << int(p.positioned)
             << ':' << (completed ? p.baseline : -1) << ':' << (completed ? p.threshold : -1)
             << ':' << int(completed && p.flagged);
    }
    return true;
}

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

    static bool ScanIhas(ScsiDrive& drive,const DriveCapabilities& caps,const DiscInfo& disc,
                         const DiscRot::AudioRanges& audio,
                         Result& r,const std::function<bool()>& current) {
        auto& sweep=r.servoSweep.emplace();
        sweep.ranges.assign(audio.begin(),audio.end());
        std::cout << "  CL9P disc-wide servo sampling. Reading Q positions across "
                  << r.totalSectors << " audio sectors.\n"
                  << "  FE, TE, signal level and span (0x6C) are sampled sequentially.\n"
                  << "  After servo cleanup, flagged regions trigger full-track C2 and AccurateRip checks.\n"
                  << "  Temporary PLDS mode may be used. Use Cancel to stop.\n";
        const auto status=drive.ReadIhasServo(caps,current,&sweep);
        std::cout << "\n";
        r.reason=status.detail;
        r.cleanupFailed=status.cleanupFailed;
        if (r.cleanupFailed) Console::Error((r.reason+"\n").c_str());
        r.covered=sweep.covered;
        r.supported=!sweep.windows.empty();
        if (!current() || !status.reply || r.cleanupFailed || !r.supported ||
            r.totalSectors!=r.covered || !VerifySpans(drive,disc,r,current) || !current()) return false;
        r.completed=true;
        std::cout << "\r  100.0%  " << r.covered << '/' << r.totalSectors << " Q sectors  Samples "
                  << sweep.windows.size() << "  Tracks checked " << r.trackChecks.size() << "\n";
        return true;
    }

    static bool SaveSweep(const Result& r,const std::wstring& filename,
                          const std::function<bool()>& mayPublish,OpticalDrive::MeasurementReplace replace) {
        const auto& sweep=*r.servoSweep;
        if (r.servoSnapshot || !r.samples.empty() || sweep.windows.empty() ||
            r.cleanupFailed || r.mediumChanged || !r.totalSectors || r.totalSectors!=sweep.total ||
            r.covered!=sweep.covered || r.covered>r.totalSectors ||
            (r.completed && (r.covered!=r.totalSectors || g_interrupt.IsInterrupted()))) return false;
        ArtifactTransaction stage(filename);
        const auto temp=stage.Stage(filename);
        if (temp.empty()) return false;
        std::ofstream file(temp);
        if (!file) return false;
        file << "# completed=" << (r.completed ? "true" : "false")
             << "\n# drive=ATAPI iHAS124 F CL9P\n# experimental=true\n"
             << "# source=DF 08 02 with matching AF F2 77 01 0C 00 trace\n"
             << "# units=unknown. Selector 75 likely tracking, selector 24 likely focus.\n"
             << "# selector_6c=route 22 midpoint in whole counts. span_6c is from a separate window.\n"
             << "# gain fields=packed controller settings in decimal. command_ms times DF 08 02 only.\n"
             << "# Positions bracket a moving measurement. No exact servo LBA or per-sector values.\n"
             << "# span_indicator=inspect for 3+ consecutive high spans. No confirmed defect or audio verdict.\n"
             << "# span_profile=pipe-separated start:sectors:span:bad_crc:before:after:track:end_track:"
                "gain_576a:gain_5733:gain_577b:positioned:median:threshold:flag. -1 means unavailable.\n"
             << "# q_sectors_traversed=" << r.covered << "\n# q_sectors_planned=" << r.totalSectors << "\n";
        if (!r.reason.empty()) file << "# reason=" << r.reason << '\n';
        WriteChecks(file,r);
        file << "host_start_lba,q_sectors,q_matches,first_q_lba,last_q_lba,position_before_lba,"
                "position_after_lba,track_before,track_after,boundary,command_ms,selector_75,selector_24,raw_packet_hex,"
                "selector_6c,span_6c,gain_576a,gain_5733,gain_577b,"
                "q_crc_failures,span_samples,span_peak,span_assessed,span_flags,span_indicator,span_profile\n";
        size_t index=0;
        DWORD planned=0,covered=0,next=0;
        for (const auto& [begin,last]:sweep.ranges) {
            if (begin<next || last<begin || last>=449850) return false;
            planned+=last-begin+1;
            next=last+1;
            DWORD at=begin;
            while (at<=last && index<sweep.windows.size()) {
                const auto& row=sweep.windows[index++];
                if (!row.signal.Valid() || row.start!=at || !row.sectors || row.sectors>last-at+1 ||
                    row.qMatches<=row.sectors/2 || row.qMatches>row.sectors ||
                    row.firstQ+4<at || row.firstQ>=at+row.sectors+4 ||
                    row.lastQ+4<at || row.lastQ>=at+row.sectors+4 ||
                    row.beforeTrack==0xaa || row.before<begin || !row.ForwardMotion() ||
                    row.points.front().after>last) return false;
                covered+=row.sectors;
                at+=row.sectors;
                file << row.start << ',' << row.sectors << ',' << row.qMatches << ','
                     << row.firstQ << ',' << row.lastQ << ',' << row.before << ',' << row.after << ','
                     << int(row.beforeTrack) << ',' << int(row.afterTrack) << ','
                     << (row.Boundary(last) ? "yes" : "no") << ',' << row.elapsedMs << ','
                     << int(row.reply.reading.s75) << ',' << int(row.reply.reading.s24) << ','
                     << row.reply.RawHex() << ',' << row.signal.level << ',' << row.signal.span << ','
                     << row.signal.gains[0] << ',' << row.signal.gains[1] << ',' << row.signal.gains[2];
                if (!WriteSpanProfile(file,row,r.completed)) return false;
                file << '\n';
            }
        }
        file.close();
        if (!file.good() || planned!=r.totalSectors || covered!=r.covered || index!=sweep.windows.size() ||
            (mayPublish && !mayPublish()) || (r.completed && g_interrupt.IsInterrupted())) return false;
        return replace && replace(temp.c_str(),filename.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)!=0;
    }

    static bool SaveSnapshot(const Result& r,const std::wstring& filename,
                             const std::function<bool()>& mayPublish,OpticalDrive::MeasurementReplace replace) {
        const auto& snapshot=*r.servoSnapshot;
        if (!snapshot.reply || snapshot.cleanupFailed || r.cleanupFailed || r.mediumChanged ||
            r.completed || r.covered || !r.samples.empty() || g_interrupt.IsInterrupted() ||
            (snapshot.firmware!="CL99" && snapshot.firmware!="CL9P")) return false;
        ArtifactTransaction stage(filename);
        const auto temp=stage.Stage(filename);
        if (temp.empty()) return false;
        std::ofstream file(temp);
        if (!file) return false;
        const auto& reading=snapshot.reply->reading;
        file << "# experimental=true\n# unpositioned=true\n# units=unknown\n"
             << "# source=DF 08 02 with matching AF F2 77 01 0C 00 trace\n"
             << "vendor,model,firmware,selector_75,selector_24,raw_packet_hex\n"
             << "ATAPI,iHAS124 F," << snapshot.firmware << ',' << int(reading.s75) << ','
             << int(reading.s24) << ',' << snapshot.RawHex() << '\n';
        file.close();
        if (!file.good() || (mayPublish && !mayPublish()) || g_interrupt.IsInterrupted()) return false;
        return replace && replace(temp.c_str(),filename.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)!=0;
    }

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
    if (r.servoSweep) {
        const auto& sweep=*r.servoSweep;
        size_t boundary=0,index=0;
        DWORD matches=0;
        int lo75=255,hi75=0,lo24=255,hi24=0,lo6c=1023,hi6c=0;
        for (const auto& row:sweep.windows) {
            while (index<sweep.ranges.size() && row.start>sweep.ranges[index].second) ++index;
            if (index<sweep.ranges.size() && row.Boundary(sweep.ranges[index].second)) ++boundary;
            matches+=row.qMatches;
            lo6c=std::min(lo6c,row.signal.level); hi6c=std::max(hi6c,row.signal.level);
            const auto reading=row.reply.reading;
            lo75=std::min(lo75,int(reading.s75)); hi75=std::max(hi75,int(reading.s75));
            lo24=std::min(lo24,int(reading.s24)); hi24=std::max(hi24,int(reading.s24));
        }
        std::cout << "\n--- iHAS124 F CL9P servo sweep (experimental) ---\n"
                  << "  Q sectors traversed   " << r.covered << "/" << r.totalSectors << "\n"
                  << "  Matching Q positions  " << matches << "\n"
                  << "  Trace-matched pairs   " << sweep.windows.size() << "\n"
                  << "  Boundary samples      " << boundary << "\n";
        if (!sweep.windows.empty())
            std::cout << "  0x75 (likely tracking) range " << lo75 << " to " << hi75 << "\n"
                      << "  0x24 (likely focus) range    " << lo24 << " to " << hi24 << "\n"
                      << "  0x6C signal level range      " << lo6c << " to " << hi6c << " counts\n";
        std::cout << "  Positions bracket each measurement. Exact servo locations and units are unknown.\n"
                  << "  No disc grade or hardware failure verdict.\n";
        if (r.completed) PrintSpanIndicators(r);
        DrawSweepGraph(r,"FE - Focus error (0x24, inferred)",Chart::Focus);
        DrawSweepGraph(r,"TE - Tracking error (0x75, inferred)",Chart::Tracking);
        DrawSweepGraph(r,"Signal level (0x6C) - midpoint in counts",Chart::Level);
        DrawSweepGraph(r,"Signal span (0x6C) - variation in counts",Chart::Span);
        return;
    }
    if (r.servoSnapshot) {
        std::cout << "\n  " << r.servoSnapshot->Describe() << "\n";
        return;
    }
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
