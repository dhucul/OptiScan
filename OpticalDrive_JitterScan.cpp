// Menu 31. Raw jitter readings and beta estimates.
#define NOMINMAX
#include "LiteOnMeasurementWorkflow.h"
#include "BuildInfo.h"
#include "Cl9pJitter.h"
#include "Cl9pCheckReport.h"
#include "Cl9pRawCompare.h"
#include "ConsoleGraph.h"

namespace {
// Use the scan itself as a reference. Neither CL9P series is calibrated.
struct Reading {
    double value;
    DWORD lba;
};

void PrintScanRange(const std::vector<Reading>& readings,bool beta) {
    if (readings.size()<20) return;
    std::vector<double> sorted;
    for (const auto& reading:readings) sorted.push_back(reading.value);
    std::sort(sorted.begin(),sorted.end());
    const size_t n=sorted.size(), trim=n/20;
    const double median=(sorted[(n-1)/2]+sorted[n/2])/2;
    const char* unit=beta ? "%" : "";
    std::ostringstream line;
    line << std::fixed << std::setprecision(beta ? 2 : 0)
         << "  Typical here (middle ~90%)  " << sorted[trim] << unit
         << " to " << sorted[n-1-trim] << unit;
    if (sorted.front()!=sorted.back()) {
        auto score=[&](double v) { return beta ? std::abs(v-median) : v; };
        const auto extreme=std::max_element(readings.begin(),readings.end(),
            [&](const Reading& a,const Reading& b) { return score(a.value)<score(b.value); });
        line << '\n' << (beta ? "  Furthest from median  " : "  Highest jitter  ")
             << extreme->value << unit << " near " << Console::detail::FormatDiscTime(extreme->lba);
    }
    std::cout << line.str() << '\n';
}

using Cl9pReport::PeakName;

void WriteRetryTotal(std::ostream& out,const JitterResult& r) {
    const auto& counts=r.retries;
    out << "  Total retries      " << counts.Total();
    if (counts.Total()!=counts.jitter) {
        out << " (" << counts.jitter << " jitter";
        if (counts.beta) out << ", " << counts.beta << " beta";
        if (counts.audio) out << ", " << counts.audio << " CD-R audio";
        if (counts.rawQ) out << ", " << counts.rawQ << " raw Q";
        if (counts.formattedQ) out << ", " << counts.formattedQ << " formatted Q";
        if (counts.position) out << ", " << counts.position << " positioning";
        out << ')';
    }
    out << '\n';
}

void PrintTrackChecks(const JitterResult& r) {
    if (r.trackChecks.empty()) {
        if (r.completed) std::cout << "  AccurateRip unavailable. Could not validate the original track boundaries.\n";
        return;
    }
    if (r.completed) {
        const auto matches=std::count_if(r.trackChecks.begin(),r.trackChecks.end(),
            [](const auto& t){return t.Matched();});
        std::cout << "  AccurateRip matched " << matches << '/' << r.trackChecks.size() << " tracks.\n";
    }
    std::cout << "  Full tracks    C2 counts flagged sectors. AR = AccurateRip confidence.\n";
    for (const auto& t:r.trackChecks) {
        std::ostringstream line;
        line << "  Track " << t.number << "  ";
        size_t n=0;
        for (const auto& row:r.samples)
            if (Cl9pJitter::ReviewTrack(r,row) && Cl9pJitter::Intersects(t,row) && ++n<=3)
                line << Console::detail::FormatDiscTime(row.lba) << ' ';
        if (n>3) line << "+" << n-3 << " more ";
        if (Cl9pJitter::DisturbanceIn(r,t.first,t.end)) line << "D ";
        if (t.NeedsRead()) Cl9pReport::TrackEvidence(line,t);
        else line << " AR unavailable  C2 not requested";
        std::cout << line.str() << '\n';
    }
}

void OpticalOverview(const JitterResult& r,const Console::GraphOptions& opts) {
    if (!r.completed || r.optical.empty() || Accessibility::IsEnabled()) return;
    std::string marks(opts.width,' '),q(opts.width,' ');
    constexpr std::string_view priority=" .?+D";
    for (const auto& group:r.optical) for (const auto& sec:group.seconds) {
        const auto col=(std::uint64_t{sec.lba}+37-opts.firstLba)*marks.size()/opts.sectorCount;
        if (col>=marks.size()) continue;
        const auto mark=sec.optical.Mark();
        if (priority.find(mark)>priority.find(marks[col])) marks[col]=mark;
        const int count=sec.optical.RepeatedQ();
        if (count<0) q[col]='?';
        else if (q[col]!='?') q[col]=std::max(q[col],char('0'+std::min(9,count)));
    }
    std::cout << "\n     Optic  ";
    Console::SetColor(Console::Color::Yellow);
    std::cout << marks;
    Console::Reset();
    std::cout << "\n     Q CRC  " << q;
    const auto raw=Cl9pReport::RawOverview(r.optical,opts.firstLba,opts.sectorCount,opts.width,37);
    if (!raw.empty()) {
        std::cout << "\n     Raw    " << raw;
        Cl9pReport::MatchOverview(r.optical,opts.firstLba,opts.sectorCount,opts.width,37,"\n     Match  ");
        std::cout << Cl9pReport::RawLegend;
    }
    std::cout << "\n  D sustained 0x6C rise   + repeated high   . no repeat   ? incomplete   blank unchecked"
              << "\n  Q CRC = most sectors per second failing at the same address on all 3 visits (9 = 9+).";
}

// Only print close-ups for sustained events. Thousands of individual
// one-second readings on a full CD would obscure the two main plots.
void OpticalDetails(const JitterResult& r) {
    using namespace Cl99Servo;
    if (!r.completed || r.optical.empty()) return;
    using namespace Console::Sym;
    constexpr const char* bars[]={Bar1,Bar2,Bar3,Bar4,Bar5,Bar6,Bar7,Bar8};
    constexpr double edges[]={0.60,0.80,0.95,1.05,1.25,1.5,4.0};
    constexpr double steps[]={-15,-10,-5,5,10,15,Cl9pJitter::peakRise};
    auto time=[](const RescanSecond& s){return Console::detail::FormatDiscTime(s.lba);};
    size_t checked=0,qSeconds=0,qFailures=0,events=0;
    for (const auto& group:r.optical) for (const auto& sec:group.seconds) {
        checked+=sec.optical.Mark()!='?';
        const int count=sec.optical.RepeatedQ();
        if (count>=0) { ++qSeconds; qFailures+=count; }
    }
    std::cout << "\n  Optical coverage  " << checked << "/" << r.totalSeconds << " seconds with usable 0x6C evidence.\n"
              << "  Q CRC coverage    " << qSeconds << "/" << r.totalSeconds << " seconds with three matched visits.\n";
    if (qSeconds) std::cout << "  Repeatable Q failures  " << qFailures << " addresses in checked seconds.\n";
    std::cout << "  D requires the same 2+ high passes for 3+ consecutive seconds, independent of jitter.\n"
              << "  Subchannel warnings alone do not establish audio damage.\n";
    const auto& rotation=r.rotation;
    if (rotation.planned) std::cout << "  Rotation checks   " << rotation.checked << "/" << rotation.planned
                                  << " candidate seconds verified with four raw P-W passes.\n";
    if (!rotation.note.empty()) std::cout << "  Rotation check incomplete. " << rotation.note << '\n';
    if (rotation.patterns.empty() && rotation.note.empty() && qSeconds)
        std::cout << "  No rotation pattern confirmed in checked subchannel data.\n";
    for (const auto& pattern:rotation.patterns) {
        std::ostringstream line;
        line << "  Possible rotation-related subchannel defect  "
             << Console::detail::FormatDiscTime(pattern.sites.front().lba) << " - "
             << Console::detail::FormatDiscTime(pattern.sites.back().lba) << "  "
             << pattern.sites.size() << " sites, about " << std::fixed << std::setprecision(2)
             << pattern.sectorsPerTurn << " sectors per turn.\n";
        std::cout << line.str();
    }
    for (const auto& group:r.optical) {
        const auto& s=group.seconds;
        bool show=false;
        for (size_t i=0;i<s.size();) {
            if (!s[i].optical.repeated) { ++i; continue; }
            const size_t first=i;
            int failures=0;
            size_t complete=0;
            std::ostringstream silent;
            while (i<s.size() && s[i].optical.repeated) {
                const int count=s[i].optical.RepeatedQ();
                if (count>=0) { failures+=count; ++complete; }
                const auto& sample=r.samples.at(s[i].lba/75);
                if (sample.peak && sample.peak->Mark()==PeakMark::Silence) silent << ' ' << time(s[i]);
                ++i;
            }
            ++events;
            show=true;
            Console::SetColor(Console::Color::Yellow);
            std::cout << "  0x6C warning " << time(s[first]) << " - " << time(s[i-1])
                      << "  Repeatable optical disturbance (" << i-first << " s).\n";
            Console::Reset();
            if (!silent.str().empty()) std::cout << "    Silent-end peaks within warning" << silent.str() << '\n';
            std::cout << "    Repeated Q failures " << (complete ? std::to_string(failures) : "unknown")
                      << " (" << complete << "/" << i-first << " seconds checked).\n";
            Cl9pReport::RawSummary(group,s[first].lba);
        }
        if (!show || Accessibility::IsEnabled()) continue;
        for (size_t begin=0;begin<s.size();begin+=60) {
            const size_t end=std::min(begin+60,s.size());
            if (std::none_of(s.begin()+begin,s.begin()+end,[](const auto& v){return v.optical.repeated;})) continue;
            const auto first=time(s[begin]),last=time(s[end-1]);
            std::cout << "  Time   " << first;
            if (end-begin>first.size()+last.size())
                std::cout << std::string(end-begin-first.size()-last.size(),' ') << last;
            std::string span,jitter,optic,q;
            std::vector<PeakMark> peaks,audio;
            for (auto i=begin;i<end;++i) {
                const auto& sec=s[i];
                const auto at=sec.lba/75;
                const auto& row=r.samples.at(at);
                const auto rise=Cl9pJitter::LocalRise(r.samples,at);
                jitter+=rise ? bars[std::upper_bound(std::begin(steps),std::end(steps),*rise)-steps] : "?";
                std::vector<double> values;
                for (unsigned p=0;p<Visits;++p)
                    if (sec.optical.usable&(1u<<p))
                        values.push_back(sec.channels[SignalSpan][p].value/sec.optical.localReference[p]);
                const auto ratio=Median(values);
                span+=values.size()<2 ? "?" : bars[std::upper_bound(std::begin(edges),std::end(edges),ratio)-edges];
                optic+=sec.optical.Mark();
                int count=sec.optical.RepeatedQ();
                q+=count<0 ? '?' : char('0'+std::min(9,count));
                peaks.push_back(Cl9pJitter::ResultMark(r,row));
                audio.push_back(Cl9pJitter::TrackMark(r,row));
            }
            std::cout << "\n  Jitter ";
            Console::SetColor(Console::Color::Cyan);
            std::cout << jitter;
            Console::Reset();
            std::cout << "\n  Span   ";
            Console::SetColor(Console::Color::Yellow);
            std::cout << span << "\n  Optic  " << optic;
            Console::Reset();
            std::cout << "\n  Q CRC  " << q << "\n  Raw PW ";
            for (auto i=begin;i<end;++i) std::cout << s[i].rawMark;
            Cl9pReport::MatchDetails(group,begin,end);
            std::cout << "\n  Peaks  ";
            Cl9pReport::Markers(peaks);
            std::cout << "\n  Audio  ";
            Cl9pReport::Markers(audio);
            std::cout << '\n';
        }
    }
    if (!events && checked) std::cout << "  No sustained disturbance established in checked seconds.\n";
    else if (!Accessibility::IsEnabled())
        std::cout << "  One column per second. Full bars = jitter +20 raw or more, 0x6C span 4x baseline or more.\n"
                  << "  Raw PW = repeated Q/R-W sites per second (9 = 9+, ? unavailable, blank unchecked).\n"
                  << "  Match counts exact sites per second across both menus (9 = 9+, blank no comparison).\n"
                  << "  Peaks S silent end   Audio V verified track   ! read warning   X AR mismatch   ? incomplete\n";
}

void PrintPeakGuide(const JitterResult& r,const Console::GraphOptions& opts) {
    std::vector<PeakMark> marks(opts.width,PeakMark::None);
    std::vector<const JitterSample*> peaks;
    unsigned tails=0;
    for (const auto& row:r.samples) {
        if (!row.peak) continue;
        const auto col=(std::uint64_t{row.lba}+row.sectors/2-opts.firstLba)*marks.size()/opts.sectorCount;
        if (col>=marks.size()) continue;
        marks[col]=(std::max)(marks[col],Cl9pJitter::ResultMark(r,row));
        peaks.push_back(&row);
        tails+=row.peak->tail20;
    }
    if (r.completed && !r.opticalNote.empty()) std::cout << "  Optical checks unavailable. " << r.opticalNote << '\n';
    if (peaks.empty()) {
        if (r.completed && !r.optical.empty() && !Accessibility::IsEnabled()) {
            OpticalOverview(r,opts);
            std::cout << '\n';
        }
        if (r.completed) std::cout << (r.samples.size()<14 ?
            "  Too few seconds for a local peak comparison.\n" :
            "  No local rises reached the peak screening threshold.\n");
        return;
    }
    if (!Accessibility::IsEnabled()) {
        std::cout << "     Peaks  ";
        Cl9pReport::Markers(marks);
        OpticalOverview(r,opts);
        std::cout << "\n  S silent end   V clear C2 + AR match   R needs review   ? incomplete or disputed\n"
                  << "  ! C2 or audio difference   X no AR match   Priority  ! > X > ? > R > V > S\n";
    }
    std::cout << "  Checked local rises of " << Cl9pJitter::peakRise
              << "+ raw units. Times are disc minutes and seconds.\n";
    std::stable_sort(peaks.begin(),peaks.end(),[](const auto* a,const auto* b) {
        return a->jitter>b->jitter;
    });
    auto list=[&](PeakMark mark,const char* label) {
        size_t count=0;
        std::ostringstream times;
        for (const auto* row:peaks) if (Cl9pJitter::ResultMark(r,*row)==mark) {
            if (++count<=6) times << ' ' << Console::detail::FormatDiscTime(row->lba);
        }
        if (count) std::cout << "  " << label << " (" << count << ") " << times.str()
                             << (count>6 ? " ...\n" : "\n");
    };
    list(PeakMark::Warning,"C2 or audio mismatch");
    list(PeakMark::NoMatch,"No AccurateRip match");
    list(PeakMark::Unknown,"Unverified");
    list(PeakMark::Verified,"C2 clear and AccurateRip verified");
    list(PeakMark::Review,"Recheck outside silence");
    list(PeakMark::Silence,"Silent end");
    if (tails) std::cout << "  Unconfirmed 0x20 on " << tails << " sector reads. Compact C2 was clear there.\n";
    std::cout << "  Silence can raise this reading. No marker proves or rules out damage.\n";
}

void DrawJitterGraphs(const JitterResult& r,bool preview=false) {
    if (r.samples.empty() || r.cleanupFailed || r.mediumChanged) return;
    const bool cl9p=r.format==JitterFormat::Cl9pRaw;
    Console::GraphOptions opts;
    opts.height=6;
    opts.firstLba=r.samples.front().lba;
    const auto last=std::uint64_t{r.samples.back().lba}+r.samples.back().sectors;
    if (last<=opts.firstLba) return;
    opts.sectorCount=last-opts.firstLba;
    std::vector<Console::RangeColumn> jitter(opts.width),beta(opts.width);
    std::vector<Reading> timings,asymmetry;
    auto plot=[&](auto& columns,std::uint64_t lba,double value) {
        if (lba<opts.firstLba || lba>=last) return;
        columns[(lba-opts.firstLba)*columns.size()/opts.sectorCount].Add(value);
    };
    for (const auto& sample:r.samples) {
        plot(jitter,sample.lba+sample.sectors/2,sample.jitter);
        if (cl9p) timings.push_back({double(sample.jitter),sample.lba});
        else plot(beta,sample.lba+sample.sectors/2,sample.beta);
    }
    if (cl9p && r.BetaEnabled()) {
        for (const auto& block:r.cl9pBlocks) {
            if (!block.beta || !block.beta->Valid() || block.first<Cl9pJitter::offset || !block.seconds)
                continue;
            // Beta follows this jitter reading and has no independent address.
            const auto second=block.first-Cl9pJitter::offset;
            plot(beta,second*75u+37,block.beta->Percent());
            asymmetry.push_back({block.beta->Percent(),DWORD(second*75u)});
        }
    }
    std::cout << (preview ? "\n  Scan in progress" :
                  r.completed ? "\n  Disc time" : "\n  Partial scan - verified disc time")
              << "    " << Console::Sym::BlockFull << " mean    " << Console::Sym::Vertical
              << " min to max    blank = no samples\n";
    opts.title="Jitter - raw readings";
    opts.subtitle=cl9p ? "Lower suggests steadier timing. Look for repeated high spikes." :
                        "Uncalibrated controller values by disc time";
    Console::DrawRangeGraph(jitter,opts,Console::Color::Cyan,0);
    if (cl9p) {
        if (preview) std::cout << "  Silence, 0x6C, Q CRC, C2 and AccurateRip checks follow the last jitter interval.\n";
        else {
            PrintPeakGuide(r,opts);
            PrintTrackChecks(r);
        }
        PrintScanRange(timings,false);
    }
    if (cl9p && !r.BetaEnabled()) { OpticalDetails(r); return; }
    opts.title=cl9p ? "Beta - estimate (%)" : "Beta - signed raw readings";
    opts.subtitle=!cl9p ? "Uncalibrated controller values by disc time" :
        "Zero means balanced peaks. Look for sudden shifts either way.";
    opts.unitSuffix=cl9p ? "%" : "";
    Console::DrawRangeGraph(beta,opts,Console::Color::Magenta,cl9p ? 2 : 0);
    if (cl9p) {
        PrintScanRange(asymmetry,true);
        std::cout << "  Beta follows each CD second. Times are approximate.\n"
                  << "  These ranges describe this scan only. No pass/fail limits.\n"
                  << "  Track checks use C2 and an AccurateRip comparison when available.\n";
        OpticalDetails(r);
    }
}

struct JitterMode {
    static void PrintIncompleteSummary(const JitterResult& r) {
        if (r.format==JitterFormat::Cl9pRaw && (r.retries.Total() || !r.samples.empty()))
            WriteRetryTotal(std::cout,r);
    }
    static void PlotPartial(const JitterResult& r) { DrawJitterGraphs(r); }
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
        if (r.format==JitterFormat::Addressed80) return 16;
        if (r.format==JitterFormat::LegacyA2) return 12;
        return 0;
    }

    static bool ScanCl9p(ScsiDrive& drive,const DriveCapabilities& caps,const DiscInfo& disc,const DiscRot::AudioRanges& ranges,
                         Result& r,const std::function<bool()>& unchanged,
                         const Cl9pBetaPrompt& requestBeta) {
        return Cl9pJitter::Reader(drive,r,unchanged).Scan(caps,disc,ranges,requestBeta,
            [](const JitterResult& current) {
                if (!Accessibility::IsEnabled()) DrawJitterGraphs(current,true);
            });
    }

    static void CompareRaw(Result& r,const DiscInfo& disc,const std::filesystem::path& folder) {
        if (r.format==JitterFormat::Cl9pRaw)
            Cl9pCompare::Prepare(disc,r,r.optical,r.trackChecks,folder,true);
    }

    static bool SaveCl9p(const Result& r,const std::wstring& filename,
                         const std::function<bool()>& mayPublish,OpticalDrive::MeasurementReplace replace) {
        if (r.samples.empty() || r.cleanupFailed || r.mediumChanged || !r.totalSeconds || !r.identity ||
            r.samples.size()>Cl9pJitter::maxSeconds ||
            r.totalSeconds!=r.totalSectors/75 || r.samples.size()>r.totalSeconds ||
            r.covered!=r.samples.size()*75 ||
            r.cl9pBlocks.size()!=r.samples.size() ||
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
        file << BuildInfo::Current().csv;
        if (!r.reason.empty()) file << "# reason=" << r.reason << '\n';
        if (r.BetaEnabled()) {
            file << "# beta_cadence=per_cd_second\n"
                    "# beta=separate snapshot after each CD second, no exact LBA or time alignment\n"
                    "# beta_after_second=exclusive end in absolute CD seconds. Blank values mean no verified estimate.\n";
            bool any=false;
            for (size_t i=0;i<r.cl9pBlocks.size();++i) {
                if (!r.cl9pBlocks[i].betaRechecked) continue;
                file << (any ? " " : "# beta_recheck_lbas=") << r.samples[i].lba;
                any=true;
            }
            if (any) file << '\n';
        }
        file << "# peak_check=CL9P local rise >= " << Cl9pJitter::peakRise
             << " raw. Median of available seconds 6-30 away on either side. Blank means unchecked.\n"
                "# peak_audio=paired 296/294 READ CD over 75 sectors plus one for +6 stereo frames. "
                "Silent end requires 588 consecutive zero frames spanning the nominal last frame.\n";
        file << "# peak_result=local plus full track checks. AR v1/v2 at +6 stereo frames plus shared verification_offset (default 0). Zero confidence means no match for that version.\n";
        if (r.completed && !r.rawToc.empty()) file << "# raw_toc=" << r.rawToc << '\n';
        Cl9pReport::WriteTracks(file,r.trackChecks);
        if (r.completed && !r.opticalNote.empty()) file << "# optical_unavailable=" << r.opticalNote << '\n';
        if (r.completed && !r.optical.empty()) {
            file << "# rotation_coverage=" << r.rotation.checked << ' ' << r.rotation.planned
                 << " verified and planned candidate seconds\n"
                 << "# rotation_format=initial_sectors_per_turn site_count lba:slot:raw_pass_mask:formatted_failures ...\n";
            if (!r.rotation.note.empty()) file << "# rotation_incomplete=" << r.rotation.note << '\n';
            for (const auto& pattern:r.rotation.patterns) {
                std::ostringstream row;
                row << "# rotation=" << std::fixed << std::setprecision(6) << pattern.sectorsPerTurn
                    << ' ' << pattern.sites.size();
                for (const auto& s:pattern.sites) {
                    const auto& q=r.optical.front().seconds.at(s.lba/75).optical;
                    row << ' ' << s.lba << ':' << unsigned(s.slot) << ':' << unsigned(s.passes)
                        << ':' << unsigned(q.qFailures[s.lba%75]);
                }
                file << row.str() << '\n';
            }
            file << "# optical_format=first_lba mark usable_pass_mask high_pass_mask valid_Q_visits repeated_Q_count repeated_Q_LBAs\n"
                 << "# span_format=area first_lba jitter_peak 6C_span (three value:before:after visits, - missing)\n";
            unsigned id=0;
            for (const auto& group:r.optical) {
                ++id;
                Cl9pReport::WriteRaw(file,group);
                for (const auto& sec:group.seconds) {
                    file << "# span=" << id << ' ' << sec.lba << ' ' << int(sec.flagged);
                    char sep=' ';
                    for (const auto& v:sec.channels[Cl99Servo::SignalSpan]) {
                        file << sep;
                        if (v.value<0) file << '-';
                        else file << v.value << ':' << v.before << ':' << v.after;
                        sep='|';
                    }
                    file << '\n';
                    Cl99Servo::WriteOptical(file,sec);
                }
            }
        }
        file << "lba,raw_jitter_candidate,marker_minute,marker_second,marker_frame,"
                "block_id,block_first_second,block_seconds,block_count,block_mean_code,block_peak_code,raw_packet_hex";
        if (r.BetaEnabled())
            file << ",beta_after_second,beta_code,beta_high,beta_reference,beta_low,beta_estimate_pct";
        file << ",peak_class,local_rise,paired_sectors,silent_end,c2_flag,pcm_diff,disputed_c2,tail20_unconfirmed,peak_result,checked_tracks\n";
        DWORD index=0;
        for (const auto& row:r.samples) {
            if (row.lba!=index*75 || row.blockIndex!=index) return false;
            const auto& block=r.cl9pBlocks[index];
            if (block.seconds!=1 || block.first!=index+Cl9pJitter::offset ||
                !Cl9pJitter::ValidBlock(block,std::span(&row,1))) return false;
            file << row.lba << ',' << row.jitter << ',' << (index+Cl9pJitter::offset+1)/60
                 << ',' << int(row.packet[0]) << ',' << int(row.packet[1]) << ',' << row.blockIndex
                 << ',' << block.first << ',' << block.seconds << ',' << block.Count()
                 << ',' << int(block.summary[2]) << ',' << int(block.summary[3]) << ','
                 << std::hex << std::setfill('0');
            for (DWORD i=0;i<row.bytes;++i) file << std::setw(2) << int(row.packet[i]);
            file << std::dec;
            if (block.beta && (!r.BetaEnabled() || !block.beta->Valid())) return false;
            if (r.BetaEnabled()) {
                if (block.beta) {
                    const auto& b=*block.beta;
                    file << ',' << block.first+block.seconds << ',' << b.code << ',' << b.high << ','
                         << b.reference << ',' << b.low << ',' << std::fixed << std::setprecision(4)
                         << b.Percent();
                } else file << ",,,,,,";
            }
            if (row.peak) {
                const auto& p=*row.peak;
                file << ',' << PeakName(p.Mark()) << ',' << std::fixed << std::setprecision(1)
                     << p.rise << ',' << p.pairedSectors << ',';
                if (p.pairedSectors==76 && !p.different) file << p.silentEnd;
                file << ',' << p.c2 << ',' << p.different << ',' << p.disputed << ',' << p.tail20;
                file << ',' << PeakName(Cl9pJitter::ResultMark(r,row)) << ',';
                if (Cl9pJitter::ReviewTrack(r,row)) {
                    bool printed=false;
                    for (const auto& t:r.trackChecks) if (Cl9pJitter::Intersects(t,row)) {
                        if (printed) file << '|';
                        file << t.number;
                        printed=true;
                    }
                }
            } else file << ",,,,,,,,,,";
            file << '\n';
            ++index;
        }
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
    if (r.completed && !r.mediumChanged && !r.cleanupFailed) {
        auto advice=r.retries.audio ? DiscAdvice::Test("A sampled audio read required a retry.",
            "Verify the audio with Full Multi-Pass (12, option 3).") : DiscAdvice::Recommendation{};
        advice.detail="Jitter and beta readings alone do not establish audio damage.";
        advice.Print(std::cout);
    }
    std::ostringstream report;
    const bool havePeak=r.maxJitterSampleIndex>=0 &&
        static_cast<size_t>(r.maxJitterSampleIndex)<r.samples.size();
    if (r.format==JitterFormat::Cl9pRaw) {
        report << "\n--- CL9P jitter (raw readings) ---\n"
               << "  One-second samples  " << r.samples.size() << "/" << r.totalSeconds
               << " in " << r.cl9pBlocks.size() << " verified intervals\n"
               << "  Jitter requests    " << r.samples.size()+r.retries.jitter << '\n';
        WriteRetryTotal(report,r);
        report << "  Raw mean           " << std::fixed << std::setprecision(1) << r.avgJitter
               << "\n  Raw maximum        " << r.maxJitter;
        if (havePeak)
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
            const DWORD expected=r.totalSeconds;
            report << "  Beta snapshots     " << count << '/' << expected
                   << " verified after individual CD seconds\n";
            if (count<expected)
                report << "  Missing estimates  " << expected-count << " (blank in CSV)\n";
            if (count)
                report << "  Beta estimate      " << std::setprecision(2) << sum/count
                       << "% mean, range " << lowest << "% to " << highest << "%\n";
            else report << "  Beta unavailable. No fresh, consistent readings.\n";
        } else report << "  Beta unavailable in jitter-only mode.\n";
        report << "  Uncalibrated. No disc quality grade.\n";
        std::cout << report.str();
        DrawJitterGraphs(r);
        return;
    }
    report << "\n--- Jitter / Beta Report (raw values) ---\n"
           << "  Audio coverage  " << r.covered << "/" << r.totalSectors << " sectors\n"
           << "  Samples         " << r.samples.size() << "\n"
           << "  Average jitter  " << std::fixed << std::setprecision(1) << r.avgJitter << "\n"
           << "  Maximum jitter  " << r.maxJitter;
    if (havePeak) report << " at LBA " << r.samples[r.maxJitterSampleIndex].lba;
    report << "\n  Beta range      " << r.minBeta << " to " << r.maxBeta
           << " (average magnitude " << r.avgAbsBeta << ")\n"
           << "  Field interpretation is provisional. No disc quality grade is assigned.\n";
    std::cout << report.str();
    DrawJitterGraphs(r);
}
