// Menu 33. Servo observations and CL9P span screening.
#define NOMINMAX
#include "LiteOnMeasurementWorkflow.h"
#include "BuildInfo.h"
#include "ConsoleGraph.h"
#include "Cl9pCheckReport.h"
#include "Cl9pRawCompare.h"
#include "Cl9pJitter.h"

namespace {
void PrintBlank(const Cl99Servo::BlankSweep& plan) {
    std::cout << "\n--- Blank CD FE/TE profile (experimental) ---\n"
              << "  " << plan.rows.size() << " trace-matched observations across "
              << plan.sectors << " writable sectors.\n"
              << "  FE and TE are inferred, in raw units. A sample spans a moving position.\n"
              << "  No burn speed or pass/fail rating can be inferred from this scan.\n";
    for (bool focus:{true,false}) {
        Console::GraphOptions opts;
        opts.title=focus ? "FE - Focus error (0x24, inferred)" : "TE - Tracking error (0x75, inferred)";
        opts.subtitle="Highest sample per column by requested position";
        opts.timedIntervals=true;
        opts.sectorCount=plan.sectors;
        opts.height=6;
        opts.colorize=false;
        std::vector<int> columns(opts.width,-1);
        int low=255,high=-1;
        unsigned sum=0;
        for (const auto& row:plan.rows) {
            const int value=focus ? row.reply.reading.s24 : row.reply.reading.s75;
            const auto column=row.target*columns.size()/plan.sectors;
            columns[column]=std::max(columns[column],value);
            sum+=value;
            low=std::min(low,value);
            if (value>high) { high=value; opts.peakLba=row.target; }
        }
        std::ostringstream summary;
        summary << "  " << (focus ? "FE" : "TE") << " range " << low << " to " << high
                << ", mean " << std::fixed << std::setprecision(1) << double(sum)/plan.rows.size()
                << ", first maximum near requested LBA " << *opts.peakLba << '\n';
        std::cout << summary.str();
        Console::DrawBarGraph(columns,std::max(1,high),opts);
    }
}

int RunBlank(ScsiDrive& drive,const std::wstring& folder,OpticalDrive::MeasurementReplace replace) {
    std::cout << "\n=== Blank CD FE/TE servo scan ===\n";
    BalanceProbeEvidence evidence;
    ScopedBalanceReads monitor(drive,&evidence);
    const auto id=drive.ReadMediaIdentity();
    auto unchanged=[&] {
        return id && !evidence.mediumChanged && drive.IsOpen() && drive.OpenSession()==id->openSession &&
               drive.ReadMediaIdentity()==id;
    };
    auto current=[&] { return !g_interrupt.IsInterrupted() && unchanged() && !g_interrupt.IsInterrupted(); };
    DriveCapabilities caps;
    if (!current() || !drive.ReadDriveIdentity(caps) || !current()) {
        Console::Error("Could not confirm the drive and a stable disc identity. Check the disc and retry.\n");
        return g_interrupt.IsInterrupted() ? 2 : 1;
    }
    if (caps.vendor!="ATAPI" || !Cl99Servo::IsIhas124F(caps.model) || caps.firmware!="CL9P") {
        Console::Error("Blank CD scanning is supported only on the ATAPI iHAS124 F with CL9P firmware.\n");
        return 1;
    }
    Cl99Servo::BlankSweep plan;
    const auto result=drive.ReadIhasServo(caps,current,nullptr,&plan);
    std::cout << '\n';
    if (result.cleanupFailed) {
        Console::Error((result.detail+"\n").c_str());
        return 1;
    }
    if (!unchanged()) {
        Console::Error("Drive or disc changed or became unavailable. Discarding the blank scan.\n");
        return 1;
    }
    const bool complete=result.reply && !g_interrupt.IsInterrupted() && plan.rows.size()==plan.Count();
    if (!complete) {
        if (g_interrupt.IsInterrupted()) Console::Warning("Blank FE/TE scan cancelled.\n");
        else Console::Error((result.detail+"\n").c_str());
        if (plan.rows.empty() || plan.rows.size()==plan.Count())
            return g_interrupt.IsInterrupted() ? 2 : 1;
    }
    const auto path=std::filesystem::path(folder)/(complete ? L"fete_blank.csv" : L"fete_blank_partial.csv");
    ArtifactTransaction stage(path);
    const auto tmp=stage.Stage(path);
    std::ofstream csv(tmp);
    csv << "# completed=" << (complete ? "true" : "false")
        << "\n# drive=ATAPI iHAS124 F CL9P\n# media=" << (plan.rewritable ? "CD-RW" : "CD-R")
        << "\n# writable_sectors=" << plan.sectors << "\n# planned_samples=" << plan.Count()
        << "\n# speed=drive controlled\n# units=raw, axis names inferred"
        << "\n# DF 02 09 brackets each trace-matched DF 08 02 observation. No exact sample LBA.\n"
        << BuildInfo::Current().csv
        << "target_lba,before_lba,after_lba,focus_24,tracking_75,raw_packet_hex\n";
    for (const auto& row:plan.rows)
        csv << row.target << ',' << row.before << ',' << row.after << ',' << int(row.reply.reading.s24)
            << ',' << int(row.reply.reading.s75) << ',' << row.reply.RawHex() << '\n';
    csv.close();
    if (!unchanged() || (complete && g_interrupt.IsInterrupted())) {
        Console::Warning("Blank scan stopped before publication. Previous results preserved.\n");
        return g_interrupt.IsInterrupted() ? 2 : 1;
    }
    const bool saved=csv.good() && replace && replace(tmp.c_str(),path.c_str(),
                                         MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH);
    if (complete) {
        std::cout << "\r  100.0%  Blank CD sampling complete.\n";
        PrintBlank(plan);
    }
    if (saved) Console::Info(complete ? "Blank FE/TE log saved.\n" : "Partial blank FE/TE log saved.\n");
    else Console::Warning("Could not save the blank FE/TE log.\n");
    std::wcout << L"  " << path.wstring() << L"\n";
    if (!complete) return g_interrupt.IsInterrupted() ? 2 : 1;
    return saved ? 0 : MenuOutcome::CompletedWithWarnings;
}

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
                 const std::function<bool()>& current,bool cdr) {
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
    // Reuse only paired reads, never the separate unpaired AR boundary
    // read. Adjacent seconds share a sector but use disjoint PCM frames.
    static_assert(Cl99Servo::SilenceWindow::perSector==Cl9pJitter::EndSilence::perSector);
    static_assert(4*Cl99Servo::SilenceWindow::shift==Cl9pJitter::TrackAudio::shift);
    std::vector<Cl99Servo::RescanSecond*> seconds;
    for (auto& group:r.servoSweep->rescans)
        for (auto& sec:group.seconds) seconds.push_back(&sec);
    if (!seconds.empty()) std::cout << "\n  Checking digital silence during paired C2 reads (+6 stereo frames).\n";
    // Tracks, sectors, close-ups and regions are all in increasing LBA order.
    size_t index=0,next=0;
    return Cl9pJitter::CheckSelectedTracks(drive,disc,r.trackChecks,current,cdr,
        [&](DWORD lba,const BYTE* pcm,const Cl9pPeakReview& sector) {
            while (next<seconds.size() && seconds[next]->lba+75<lba) ++next;
            for (size_t j=next;j<seconds.size() && seconds[j]->lba<=lba;++j)
                seconds[j]->silence.Add(lba-seconds[j]->lba,{pcm,AUDIO_SECTOR_SIZE});
            while (index<r.regions.size() && r.regions[index].end<=lba) ++index;
            if (index>=r.regions.size() || lba<r.regions[index].first) return;
            auto& region=r.regions[index];
            ++region.paired;
            region.c2+=sector.c2;
            region.changed+=sector.different;
            region.disputed+=sector.disputed;
            region.tail20+=sector.tail20;
        },sweep.rescans.empty() ? 999 : 970);
}

// Keep all original region marks. A clean run of zeros cannot overrule
// an adverse track check, including a warning outside the peak itself.
char SilenceMark(const FeTeResult& r,const Cl99Servo::RescanSecond& sec) {
    auto worst=PeakMark::None;
    for (const auto& track:r.trackChecks)
        if (track.first<sec.lba+76 && sec.lba<track.end) worst=std::max(worst,track.Mark());
    if (worst==PeakMark::Warning) return '!';
    if (worst==PeakMark::NoMatch) return 'X';
    const auto& s=sec.silence;
    if (worst==PeakMark::Unknown || worst==PeakMark::None || s.paired!=76) return '?';
    if (s.longest==s.perSecond) return 'S';
    return s.longest>=s.perSector ? 'P' : '.';
}

const char* SilenceName(char code) {
    switch (code) {
    case 'S': return "full digital silence";
    case 'P': return "partial digital silence";
    case '.': return "outside detected silence";
    case '!': return "track read warning";
    case 'X': return "track AR mismatch";
    default: return "silence unverified";
    }
}

void WriteChecks(std::ostream& file,const FeTeResult& r) {
    if (!r.completed) return;
    Cl9pReport::WriteTracks(file,r.trackChecks);
    if (!r.servoSweep->rescans.empty()) {
        file << "# silence_format=first_lba mark paired_prefix longest_start longest_frames"
                " (+6, stereo frames in second, S full, P partial >=588, . none, ? incomplete, ! read warning, X AR mismatch)\n";
        for (const auto& group:r.servoSweep->rescans) for (const auto& sec:group.seconds) {
            const char mark=SilenceMark(r,sec);
            file << "# silence=" << sec.lba << ' ' << mark << ' ' << sec.silence.paired;
            if (mark=='S' || mark=='P' || mark=='.') file << ' ' << sec.silence.start << ' ' << sec.silence.longest;
            else file << " - -";
            file << '\n';
        }
    }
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
        std::string optical(opts.width,' ');
        for (const auto& group:r.servoSweep->rescans) for (const auto& sec:group.seconds) {
            if (!sec.optical.repeated || sec.lba<opts.firstLba) continue;
            const auto col=(std::uint64_t{sec.lba}-opts.firstLba)*optical.size()/opts.sectorCount;
            if (col<optical.size()) optical[col]='D';
        }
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
        const auto raw=Cl9pReport::RawOverview(r.servoSweep->rescans,opts.firstLba,opts.sectorCount,opts.width,0);
        if (optical.find('D')!=std::string::npos) {
            std::cout << " Optic " << (maximum>=1000 ? " " : "");
            Console::SetColor(Console::Color::Yellow);
            std::cout << optical;
            Console::Reset();
            std::cout << "\n";
        }
        std::cout << " Check " << (maximum>=1000 ? " " : "");
        Cl9pReport::Markers(marks);
        if (!raw.empty()) {
            std::cout << "\n Raw   " << (maximum>=1000 ? " " : "") << raw;
            Cl9pReport::MatchOverview(r.servoSweep->rescans,opts.firstLba,opts.sectorCount,opts.width,0,
                                      maximum>=1000 ? "\n Match  " : "\n Match ");
            std::cout << Cl9pReport::RawLegend;
        }
        if (optical.find('D')!=std::string::npos)
            std::cout << "\n  D = repeatable 0x6C disturbance. Check shows audio results separately.";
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
    std::cout << "\n  0x6C span - areas to inspect\n"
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

// Preserve the existing one-row-per-sweep-interval CSV. Per-second
// observations travel in the same atomic file as the original flags.
void WriteRescans(std::ostream& file,const Cl99Servo::Sweep& sweep) {
    if (!sweep.rescanNote.empty()) file << "# rescan_note=" << sweep.rescanNote << '\n';
    if (sweep.rescans.empty()) return;
    file << "# optical_format=first_lba mark usable_pass_mask high_pass_mask valid_Q_visits repeated_Q_count"
            " repeated_Q_LBAs (D sustained, + repeated high, . no repeat, ? insufficient, -1 Q unknown)\n";
    file << "# rescan_format=group first_lba flagged FE_span TE_span 6C_span 6C_level"
            " (3 visits each, value:before:after separated by |, - for missing)\n"
         << "# rescan_source=CL9P window 5, route 23 slots 24/75, route 22 slot 6C."
            " Separate acquisitions in each CD second. Uncalibrated counts.\n";
    unsigned id=0;
    for (const auto& group:sweep.rescans) {
        ++id;
        Cl9pReport::WriteRaw(file,group);
        for (const auto& sec:group.seconds) {
            file << "# rescan=" << id << ' ' << sec.lba << ' ' << int(sec.flagged);
            for (const auto& channel:sec.channels) {
                char separator=' ';
                for (const auto& v:channel) {
                    file << separator;
                    if (v.value<0) file << '-';
                    else file << v.value << ':' << v.before << ':' << v.after;
                    separator='|';
                }
            }
            file << '\n';
            Cl99Servo::WriteOptical(file,sec);
        }
    }
}

bool WriteJitter(std::ostream& file,const JitterResult& jitter) {
    if (!jitter.completed) {
        if (!jitter.reason.empty()) file << "# jitter_unavailable=" << jitter.reason << '\n';
        return true;
    }
    file << "# jitter_format=first_lba raw reported_lba block packet_hex (includes local references)\n"
         << "# jitter_block_format=index absolute_first_second requested_seconds summary_hex\n"
         << "# jitter_source=CL9P FF separate pass. Raw candidate, uncalibrated. Read KB/s "
         << jitter.measuredSpeedKB << '\n';
    auto hex=[&](const auto& bytes,size_t count) {
        file << std::hex << std::setfill('0');
        for (size_t i=0;i<count;++i) file << std::setw(2) << int(bytes[i]);
        file << std::dec << std::setfill(' ') << '\n';
    };
    std::vector<std::vector<JitterSample>> blocks(jitter.cl9pBlocks.size());
    DWORD next=0;
    for (const auto& s:jitter.samples) {
        if (s.lba<next || s.bytes!=10 || s.blockIndex>=blocks.size()) return false;
        next=s.lba+75;
        blocks[s.blockIndex].push_back(s);
        file << "# jitter=" << s.lba << ' ' << s.jitter << ' ' << s.reportedLBA << ' ' << s.blockIndex << ' ';
        hex(s.packet,s.bytes);
    }
    for (size_t i=0;i<blocks.size();++i) {
        const auto& b=jitter.cl9pBlocks[i];
        if (!Cl9pJitter::ValidBlock(b,blocks[i])) return false;
        file << "# jitter_block=" << i << ' ' << b.first << ' ' << b.seconds << ' ';
        hex(b.summary,b.summary.size());
    }
    return !blocks.empty();
}

struct JitterPoint {
    int raw=0;
    std::optional<double> rise;
    std::string Text() const {
        if (!raw) return "?";
        std::ostringstream out;
        out << raw << " raw";
        if (rise) out << " (" << std::showpos << *rise << ')';
        return out.str();
    }
};

JitterPoint JitterAt(const JitterResult& jitter,DWORD lba) {
    if (!jitter.completed) return {};
    const auto& rows=jitter.samples;
    const auto at=std::lower_bound(rows.begin(),rows.end(),lba,
        [](const auto& row,DWORD address){return row.lba<address;});
    if (at==rows.end() || at->lba!=lba) return {};
    return {at->jitter,Cl9pJitter::LocalRise(rows,at-rows.begin())};
}

void DrawRescans(const FeTeResult& r) {
    using namespace Cl99Servo;
    const auto& sweep=*r.servoSweep;
    if (!sweep.rescanNote.empty()) std::cout << "  " << sweep.rescanNote << '\n';
    if (sweep.rescans.empty()) return;
    const auto& jitter=r.rescanJitter;
    std::cout << "\n  Per-second rescans | one column per CD second | three servo visits (median)\n"
              << "  FE and TE use short monitor spans. Level and span use 0x6C.\n"
              << "  Compare with nearby unflagged seconds. 1x = typical, taller = higher.\n"
              << "  Tallest servo bar = 4x or more. ? = missing reading or reference.\n"
              << "  Audio marks apply to the original flags. V = clear C2 and an AR match.\n"
              << "  PCM compares the audio in each second with exact digital zero in both channels.\n"
              << "  S = silent second, P = partial silence (at least 588 frames), . = no such run.\n"
              << "  ! = track read warning, X = AR mismatch, ? = missing or disputed evidence.\n"
              << "  Optic  D = repeatable 0x6C disturbance, even during silence or verified audio.\n"
              << "         + high on 2+ visits only, . no repeat, ? insufficient readings.\n"
              << "  Q CRC  Sectors failing at the same address on all 3 passes (9 = 9+, ? incomplete).\n"
              << "  Raw PW = repeated Q/R-W sites per second (9 = 9+, ? unavailable, blank unchecked).\n"
              << "  Match counts exact sites per second across both menus (9 = 9+, blank no comparison).\n"
              << "  Q failures concern position data. They do not establish audio damage.\n";
    if (jitter.completed)
        std::cout << "  Jitter (separate pass) is relative to the median 6-30 s away.\n"
                  << "  Middle = typical. Full bar = +" << Cl9pJitter::peakRise << " raw or more, as in menu 31.\n"
                  << "  Silence can raise jitter. Raw values are uncalibrated and do not prove damage.\n";
    else if (!jitter.reason.empty()) std::cout << "  Jitter unavailable. " << jitter.reason << '\n';
    constexpr const char* names[]={"FE","TE","Span","Level"};
    using namespace Console::Sym;
    constexpr const char* bars[]={Bar1,Bar2,Bar3,Bar4,Bar5,Bar6,Bar7,Bar8};
    constexpr double edges[]={0.60,0.80,0.95,1.05,1.25,1.5,4.0};
    auto time=[](std::uint32_t lba){return Console::detail::FormatDiscTime(lba);};
    size_t region=0;
    for (const auto& group:sweep.rescans) {
        const auto& seconds=group.seconds;
        size_t count=0,missing=0;
        // Compare like visits, since the drive can change speed by itself.
        // A missing bracket never contributes a zero or a positive verdict.
        double baseline[MonitorCount][Visits]{};
        bool relative=true;
        for (unsigned ch=0;ch<MonitorCount;++ch) {
            unsigned available=0;
            for (unsigned pass=0;pass<Visits;++pass) {
                std::vector<double> reference;
                for (const auto& sec:seconds) {
                    const auto v=sec.channels[ch][pass].value;
                    ++count;
                    if (v<0) ++missing;
                    else if (!sec.flagged) reference.push_back(v);
                }
                if (reference.size()>=4) baseline[ch][pass]=Median(reference);
                if (baseline[ch][pass]>0) ++available;
            }
            if (available<2) relative=false;
        }
        std::vector<std::array<double,MonitorCount>> values(seconds.size());
        std::vector<PeakMark> marks(seconds.size());
        std::vector<char> pcm(seconds.size());
        std::vector<JitterPoint> timing(seconds.size());
        double maximum[MonitorCount]{};
        for (size_t i=0;i<seconds.size();++i) {
            const auto& sec=seconds[i];
            timing[i]=JitterAt(jitter,sec.lba);
            pcm[i]=SilenceMark(r,sec);
            while (region<r.regions.size() && r.regions[region].end<=sec.lba) ++region;
            for (size_t j=region;j<r.regions.size() && r.regions[j].first<sec.lba+75;++j)
                marks[i]=std::max(marks[i],RegionMark(r,r.regions[j]));
            for (unsigned ch=0;ch<MonitorCount;++ch) {
                std::vector<double> visits;
                for (unsigned pass=0;pass<Visits;++pass) {
                    const int v=sec.channels[ch][pass].value;
                    const double ref=relative ? baseline[ch][pass] : 1;
                    if (v>=0 && ref>0) visits.push_back(v/ref);
                }
                values[i][ch]=visits.size()<2 ? -1 : Median(visits);
                maximum[ch]=std::max(maximum[ch],values[i][ch]);
            }
        }
        std::cout << "\n  " << time(seconds.front().lba) << " - " << time(seconds.back().lba)
                  << "   " << count-missing << "/" << count << " positioned readings\n";
        if (!relative) std::cout << "  Insufficient baseline. Raw counts scaled to each row's maximum.\n";
        for (size_t i=0;i<seconds.size();) {
            if (!seconds[i].optical.repeated) { ++i; continue; }
            const auto first=i;
            unsigned silent=0,partial=0,outside=0,checked=0,failures=0;
            while (i<seconds.size() && seconds[i].optical.repeated) {
                silent+=pcm[i]=='S';
                partial+=pcm[i]=='P';
                outside+=pcm[i]=='.';
                const int q=seconds[i].optical.RepeatedQ();
                if (q>=0) { ++checked; failures+=q; }
                ++i;
            }
            Console::SetColor(Console::Color::Yellow);
            std::cout << "  0x6C warning " << time(seconds[first].lba) << " - " << time(seconds[i-1].lba)
                      << "  Repeatable optical disturbance (" << i-first << " s).\n";
            Console::Reset();
            std::cout << "    Silent " << silent << " s, partly silent " << partial
                      << " s, outside silence " << outside << " s, unverified " << i-first-silent-partial-outside << " s.\n"
                      << "    Repeated Q failures ";
            if (checked) std::cout << failures << " sectors";
            else std::cout << "unknown";
            std::cout << " (" << checked << "/" << i-first << " seconds checked).\n";
            Cl9pReport::RawSummary(group,seconds[first].lba);
        }
        auto number=[&](double v) {
            std::ostringstream out;
            if (v<0) return std::string("?");
            out << std::fixed << std::setprecision(relative?2:1) << v << (relative?"x":"");
            return out.str();
        };
        for (size_t begin=0;begin<seconds.size();begin+=60) {
            const size_t end=std::min(begin+60,seconds.size());
            if (!Accessibility::IsEnabled()) {
                const auto first=time(seconds[begin].lba),last=time(seconds[end-1].lba);
                std::cout << "  Time   " << first;
                if (end-begin>first.size()+last.size())
                    std::cout << std::string(end-begin-first.size()-last.size(),' ') << last;
                std::cout << '\n';
                for (unsigned ch=0;ch<MonitorCount;++ch) {
                    std::cout << "  " << names[ch] << std::string(7-std::strlen(names[ch]),' ');
                    Console::SetColor(ch<SignalSpan ? Console::Color::Cyan : Console::Color::Yellow);
                    for (size_t i=begin;i<end;++i) {
                        const double v=values[i][ch];
                        if (v<0) std::cout << '?';
                        else if (relative) std::cout << bars[std::upper_bound(std::begin(edges),std::end(edges),v)-edges];
                        else std::cout << bars[int(v*7/std::max(1.0,maximum[ch]))];
                    }
                    Console::Reset();
                    std::cout << '\n';
                }
                std::cout << "  Jitter ";
                Console::SetColor(Console::Color::Magenta);
                constexpr double steps[]={-15,-10,-5,5,10,15,Cl9pJitter::peakRise};
                for (size_t i=begin;i<end;++i) {
                    const auto& rise=timing[i].rise;
                    if (rise) std::cout << bars[std::upper_bound(std::begin(steps),std::end(steps),*rise)-steps];
                    else std::cout << '?';
                }
                Console::Reset();
                std::cout << "\n  Optic  ";
                Console::SetColor(Console::Color::Yellow);
                for (size_t i=begin;i<end;++i) std::cout << seconds[i].optical.Mark();
                Console::Reset();
                std::cout << "\n  Q CRC  ";
                for (size_t i=begin;i<end;++i) {
                    const int q=seconds[i].optical.RepeatedQ();
                    std::cout << (q<0 ? '?' : char('0'+std::min(q,9)));
                }
                std::cout << "\n  Raw PW ";
                for (size_t i=begin;i<end;++i) std::cout << seconds[i].rawMark;
                Cl9pReport::MatchDetails(group,begin,end);
                std::cout << "\n  PCM    ";
                for (size_t i=begin;i<end;++i) {
                    const char mark=pcm[i];
                    if (mark=='!' || mark=='X') Console::SetColor(Console::Color::Red);
                    else if (mark=='S' || mark=='P') Console::SetColor(Console::Color::Green);
                    else if (mark=='?') Console::SetColor(Console::Color::Yellow);
                    else Console::Reset();
                    std::cout << mark;
                }
                Console::Reset();
                std::cout << "\n  Audio  ";
                Cl9pReport::Markers(std::vector<PeakMark>(marks.begin()+begin,marks.begin()+end));
                std::cout << '\n';
            }
            // Numeric peaks and coincident readings also work with screen readers.
            auto context=[&](size_t i) {
                std::cout << "  " << SilenceName(pcm[i]);
                if (pcm[i]=='P') std::cout << " (" << seconds[i].silence.longest << " frames)";
                if (seconds[i].optical.repeated) std::cout << "  D - repeatable 0x6C warning";
            };
            for (unsigned ch:{FocusSpan,TrackingSpan,SignalSpan}) {
                size_t best=end;
                for (size_t i=begin;i<end;++i)
                    if (seconds[i].flagged && values[i][ch]>=0 &&
                        (best==end || values[i][ch]>values[best][ch])) best=i;
                if (best==end) continue;
                std::cout << "  " << names[ch] << " peak in flag " << time(seconds[best].lba)
                          << "  " << number(values[best][ch]);
                if (ch==SignalSpan) {
                    context(best);
                    std::cout << "\n    FE " << number(values[best][FocusSpan])
                        << "  TE " << number(values[best][TrackingSpan]) << "  Level " << number(values[best][SignalLevel])
                        << "  Jitter " << timing[best].Text();
                }
                std::cout << '\n';
            }
            size_t peak=end;
            for (size_t i=begin;i<end;++i)
                if (timing[i].raw && (peak==end || timing[i].rise>timing[peak].rise ||
                    (timing[i].rise==timing[peak].rise && timing[i].raw>timing[peak].raw))) peak=i;
            if (peak!=end) {
                std::cout << "  Jitter " << (timing[peak].rise ? "max change " : "max raw ")
                          << time(seconds[peak].lba) << "  " << timing[peak].Text()
                          << (seconds[peak].flagged ? "  in flag" : "  nearby");
                context(peak);
                std::cout << "\n    FE " << number(values[peak][FocusSpan]) << "  TE " << number(values[peak][TrackingSpan])
                          << "  Span " << number(values[peak][SignalSpan]) << "  Level " << number(values[peak][SignalLevel]) << '\n';
            }
            for (size_t i=begin;i<end;++i) {
                if (i==peak || !timing[i].rise || *timing[i].rise<Cl9pJitter::peakRise) continue;
                std::cout << "  Jitter rise " << time(seconds[i].lba) << "  " << timing[i].Text();
                context(i);
                std::cout << '\n';
            }
        }
    }
    std::cout << "  Optic  D sustained on 2+ passes for 3+ seconds across a flag   + shorter repeat\n"
              << "  PCM    S silent   P partly silent   . outside silence   ? unknown\n"
              << "  Audio  V verified   ! C2 or audio difference   X AR mismatch   R review   ? unknown\n"
              << "  Sequential measurements. A higher span alone cannot confirm audio damage.\n";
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
    static constexpr auto title="FE/TE Servo";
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
                         Result& r,const std::function<bool()>& current,
                         const std::function<bool()>& unchanged) {
        auto& sweep=r.servoSweep.emplace();
        sweep.ranges.assign(audio.begin(),audio.end());
        if (disc.mediaIdentity && r.identity==disc.mediaIdentity && disc.sessionCount==1 &&
            sweep.ranges.size()==1 && sweep.ranges.front().first==0 &&
            sweep.ranges.front().second+1==disc.leadOutLBA) {
            std::vector<Cl9pTrackCheck> validated;
            Cl9pJitter::SelectAudioTracks(disc,r.totalSectors,validated,[](const auto&){return true;});
            sweep.requestRescan=!validated.empty();
        }
        std::cout << "  CL9P disc-wide servo sampling. Reading Q positions across "
                  << r.totalSectors << " audio sectors.\n"
                  << "  FE, TE, signal level and span (0x6C) are sampled sequentially.\n"
                  << (sweep.requestRescan ?
                      "  Suspected defects trigger per-second rescans with temporary focus monitor selection.\n"
                      "  Checking for repeatable 0x6C disturbances and recurring Q checksum failures.\n"
                      "  Jitter follows audio checks in a separate pass at firmware-controlled speed.\n" :
                      "  Per-second rescans require a stable single-session audio disc.\n")
                  << "  After servo cleanup, flagged regions trigger full-track C2 and AccurateRip checks.\n"
                  << "  Sustained 0x6C warnings also get four raw P-W comparisons with nearby sectors.\n"
                  << "  Temporary PLDS mode may be used. Use Cancel to stop.\n";
        const auto status=drive.ReadIhasServo(caps,current,&sweep);
        std::cout << "\n";
        r.reason=status.detail;
        r.cleanupFailed=status.cleanupFailed;
        if (r.cleanupFailed) Console::Error((r.reason+"\n").c_str());
        r.covered=sweep.covered;
        r.supported=!sweep.windows.empty();
        if (!current() || !status.reply || r.cleanupFailed || !r.supported ||
            r.totalSectors!=r.covered || !VerifySpans(drive,disc,r,current,caps.currentMediaProfile==0x0009) ||
            !current()) return false;
        if (!sweep.rescans.empty()) {
            auto& jitter=r.rescanJitter;
            jitter.identity=r.identity;
            jitter.totalSectors=r.totalSectors;
            std::cout << "\n  Rescanning jitter. Cancel stops after the current interval.\n";
            if (!Cl9pJitter::Reader(drive,jitter,unchanged).ScanWindows(caps,disc,audio,sweep.rescans)) {
                r.cleanupFailed=jitter.cleanupFailed;
                if (r.cleanupFailed) r.reason="Could not verify jitter completion and original speeds.";
                if (r.cleanupFailed || !current()) return false;
                // Do not mix incomplete reference windows with validated servo evidence.
                jitter.samples.clear();
                jitter.cl9pBlocks.clear();
                if (jitter.reason.empty()) jitter.reason="Incomplete jitter intervals.";
            }
            std::cout << '\n';
            if (!current()) return false;
        }
        r.completed=true;
        std::cout << "\r  100.0%  " << r.covered << '/' << r.totalSectors << " Q sectors  Samples "
                  << sweep.windows.size() << "  Tracks checked " << r.trackChecks.size() << "\n";
        return true;
    }

    static void CompareRaw(Result& r,const DiscInfo& disc,const std::filesystem::path& folder) {
        if (r.servoSweep)
            Cl9pCompare::Prepare(disc,r,r.servoSweep->rescans,r.trackChecks,folder,false);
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
        file << BuildInfo::Current().csv;
        if (!r.reason.empty()) file << "# reason=" << r.reason << '\n';
        if (r.completed && !r.rawToc.empty()) file << "# raw_toc=" << r.rawToc << '\n';
        WriteChecks(file,r);
        if (r.completed) WriteRescans(file,sweep);
        if (r.completed && !WriteJitter(file,r.rescanJitter)) return false;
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
             << BuildInfo::Current().csv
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
    if (!hasTOC) {
        disc={};
        return RunBlank(m_drive,workDir,replace);
    }
    return LiteOnMeasurement::Run<ServoMode>(*this,disc,hasTOC,workDir,replace);
}

void OpticalDrive::PrintFeTeReport(const FeTeResult& r) {
    if (r.completed && !r.mediumChanged && !r.cleanupFailed && r.servoSweep) {
        DiscAdvice::Recommendation advice;
        advice.detail="Exploratory servo measurements cannot verify audio. Use menu 12, option 3 for audio consistency.";
        advice.Print(std::cout);
    }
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
        std::cout << "\n--- iHAS124 F CL9P servo sweep ---\n"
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
        if (r.completed) DrawRescans(r);
        return;
    }
    if (r.servoSnapshot) {
        std::cout << "\n  " << r.servoSnapshot->Describe() << "\n";
        return;
    }
    std::ostringstream report;
    report << "\n--- FE/TE Report (raw values) ---\n"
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
