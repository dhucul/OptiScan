#include "LiteOnMeasurementChecks.h"
#include "../AccurateRip.h"
#include "../Cl9pJitter.h"
#include "../Cl9pRawPW.h"
#include "../Cl9pCheckReport.h"
#include "../Cl9pRawCompare.h"

namespace {
void checkBlankScan() {
    using S=IhasServoDevice::S;
    using Ihas=IhasServoDevice;
    int iteration=0;
    auto scan=[&](S scenario,BYTE profile=9,bool Ihas::*fault=nullptr,Case test=Case::Control) {
        const auto folder=root/("blank"+std::to_string(++iteration));
        fs::create_directory(folder);
        const auto file=folder/L"fete_blank.csv";
        if (test==Case::BlockLog) fs::create_directory(file);
        else std::ofstream(file)<<"prior";
        dev=Device(test);
        dev.ihas.scenario=scenario;
        dev.ihas.blankProfile=profile;
        if (fault) dev.ihas.*fault=true;
        OpticalDrive optical;
        optical.Open(L'X');
        Report r;
        r.hasTOC=false;
        auto stale=plain();
        g_interrupt.SetInterrupted(false);
        r.status=optical.RunFeTeWorkflow(stale,r.hasTOC,folder.wstring());
        g_interrupt.SetInterrupted(false);
        r.normal=contents(file);
        r.partial=contents(folder/L"fete_blank_partial.csv");
        check(!r.hasTOC && stale.tracks.empty() && dev.ihas.qReads.empty() &&
              !dev.ihas.audioCommands && !dev.sets && !dev.ihas.enabled &&
              dev.ihas.enables==dev.ihas.disables && !fs::exists(folder/L"fete_sweep.csv"),
              "blank scan isolated from audio, settings and previous TOC");
        return r;
    };
    const std::array<BYTE,128> pos{0x40,0x01,0x70};
    check(Cl99Servo::BlankPosition(pos)==179995u,"observed CL9P BCD absolute MSF minus 150 frames");
    for (BYTE profile:{BYTE{9},BYTE{10}}) {
        const auto r=scan(profile==9 ? S::Live : S::Direct,profile);
        check(r.complete() && r.normal.find(profile==9 ? "# media=CD-R\n" : "# media=CD-RW\n")!=r.normal.npos &&
              r.normal.find("375,362,1362,0,39,27000113")!=r.normal.npos &&
              r.normal.find("355343,355330,356330,0,39,27000113")!=r.normal.npos &&
              dev.ihas.positions==160 && dev.ihas.measurements==81 && dev.ihas.seeks==81 &&
              dev.ihas.enables==(profile==9 ? 1 : 0),"blank CD complete, warm-up excluded, validated brackets");
    }
    for (auto fault:{&Ihas::recorded,&Ihas::shortInfo,&Ihas::badSpace,&Ihas::badBcd,
                     &Ihas::failSeek,&Ihas::recordedAfter}) {
        const auto r=scan(S::Live,9,fault);
        check(r.status==1 && r.normal=="prior" && r.partial.empty() &&
              (fault==&Ihas::badBcd || fault==&Ihas::recordedAfter || !dev.ihas.probes),
              "invalid blank or final media status never replaces the log");
    }
    for (auto scenario:{S::CL99,S::WrongVendor,S::BadChecksum,S::Stale,S::ShortReply,S::PositionShort,
                        S::PositionStale,S::PositionJump,S::LateSwap,S::RestoreFailure}) {
        const auto r=scan(scenario);
        check(r.status==1 && r.normal=="prior" && r.partial.empty(),"blank drive, motion, trace or cleanup failure");
    }
    const auto cancel=scan(S::LateCancel);
    check(cancel.status==2 && cancel.normal=="prior" && cancel.partial.starts_with("# completed=false") &&
          cancel.partial.find("375,362,1362")!=cancel.partial.npos,"cancel saves only validated blank rows");
    check(scan(S::Live,8).status==1 && !dev.ihas.seeks,"CD-ROM rejected before seeking");
    check(scan(S::Live,9,nullptr,Case::NoIdentity).status==1 && !dev.ihas.probes,"require blank identity");
    check(scan(S::Live,9,nullptr,Case::BlockLog).status==MenuOutcome::CompletedWithWarnings,
          "blank log replacement failure reported separately");
}

Report run(Case test, DiscInfo disc=plain()) {
    return runMeasurement<FeTeMenuOperation>(test,std::move(disc));
}

// A completed warning at the disc edge must not invalidate later matches.
void checkRawRoundTrip(Cl99Servo::Rescan later) {
    for (bool jitter:{true,false}) {
        const std::string menu=jitter ? "menu 33" : "menu 31";
        auto matches=[&](const Cl99Servo::Rescan& edge) {
            std::stringstream csv;
            csv << "# completed=true\n# drive=ATAPI iHAS124 F CL9P\n# raw_toc=4500 0\n";
            for (const auto* group:{&edge,&std::as_const(later)}) {
                Cl9pReport::WriteRaw(csv,*group);
                for (const auto& sec:group->seconds) Cl99Servo::WriteOptical(csv,sec);
            }
            if (jitter) {
                csv << "# whole_seconds_planned=60\n# samples=60\n# trailing_sectors_excluded=0\n"
                       "lba,raw_jitter_candidate,marker_minute\n";
                for (int i=0;i<60;++i) csv << i*75 << ",860,0\n";
            } else {
                csv << "# q_sectors_planned=4500\n# q_sectors_traversed=4500\n"
                       "host_start_lba,q_sectors,q_matches,first_q_lba\n0,4500,4500,0\n";
            }
            Cl9pCompare::Peer peer;
            if (!peer.Parse(csv,jitter,4500,"4500 0",{}) || peer.rows.size()!=6 ||
                !peer.rows.contains(0) || peer.rows.at(0).size()!=1) return false;
            Cl9pCompare::Annotate(later,peer,!jitter);
            return std::all_of(later.seconds.begin(),later.seconds.end(),[](const auto& s){return s.matchMark=='2';});
        };
        for (unsigned controls=0;controls<3;++controls) {
            Cl99Servo::Rescan edge;
            auto& e=edge.raw.emplace_back();
            e.end=225;
            for (unsigned at=0;at<e.end;at+=75) {
                auto& sec=edge.seconds.emplace_back();
                sec.lba=at;
                sec.optical.repeated=true;
                sec.optical.usable=sec.optical.high=3; // Two high passes qualify D.
                e.rows.push_back({at,4,4,false,{{at+5,40,96,15}}});
            }
            for (unsigned i=0;i<controls;++i) e.rows.push_back({600+75*i,4,0,true,{}});
            Cl9pRaw::Classify(e,edge.seconds);
            const auto label=menu+" with "+std::to_string(controls)+" nearby control seconds";
            check(e.verdict=="inconclusive" && matches(edge),label+" retains later matches");
            if (controls==0) {
                edge.seconds.front().optical.high=0;
                check(!matches(edge),label+" rejects a warning without repeated high passes");
                edge.seconds.front().optical.high=3;
            }
            e.verdict="unavailable";
            check(matches(edge),label+" reads the older low-control export");
            e.note="Read failed.";
            check(!matches(edge),label+" rejects other unavailable records with numeric counts");
        }
    }
}
}

int main() {
    root=fs::temp_directory_path()/(L"OptiScan-fete-"+std::to_wstring(GetCurrentProcessId())+
        L"-"+std::to_wstring(GetTickCount64()));
    if(!fs::create_directory(root))return 2;
    checkBlankScan();
    using S=IhasServoDevice::S;
    {
        using namespace Cl99Servo;
        enum class Raw { Local, Two, Moving, Broad, Blank, Shifted, Dense, Payload,
                         Short, Cancel, NoFormatted, Tiny, Quiet, Retry };
        for (auto scenario:{Raw::Local,Raw::Two,Raw::Moving,Raw::Broad,Raw::Blank,Raw::Shifted,
                            Raw::Dense,Raw::Payload,Raw::Short,Raw::Cancel,Raw::NoFormatted,Raw::Tiny,Raw::Quiet,Raw::Retry}) {
            Sweep test;
            test.total=scenario==Raw::Tiny ? 225 : 75*60;
            const DWORD first=scenario==Raw::Tiny ? 0 : 75*25;
            auto& group=test.rescans.emplace_back();
            for (unsigned j=0;j<3;++j) {
                auto& sec=group.seconds.emplace_back();
                sec.lba=first+75*j;
                sec.optical.repeated=scenario!=Raw::Quiet;
                if (sec.optical.repeated) sec.optical.usable=sec.optical.high=7;
                sec.optical.qVisits=scenario==Raw::NoFormatted ? 0 : Visits;
                sec.optical.qFailures[5]=sec.optical.qFailures[27]=Visits;
            }
            unsigned reads=0,pass=0;
            bool stable=true;
            bool shifted=false;
            auto current=[&]{return stable;};
            auto transport=[&](auto& c,auto& data,const char*) {
                DWORD lba=DWORD(c[3])*65536+c[4]*256+c[5];
                if (!stable || c[0]!=0xbe || c[1] || c[2] || c[6] || c[7] || !c[8] || c[9] ||
                    c[10]!=1 || c[11] || data.size()!=c[8]*96u || lba+c[8]>test.total)
                    throw std::runtime_error("unexpected raw P-W read");
                ++reads;
                if (c[8]==32) ++pass;
                if (scenario==Raw::Short && reads==3) return false;
                if (scenario==Raw::Cancel && reads==2) stable=false;
                for (unsigned i=0;i<c[8];++i) {
                    DWORD a=lba+i;
                    const bool shiftOnce=scenario==Raw::Retry && a==first+60 && !shifted;
                    shifted|=shiftOnce;
                    const auto frame=a+150+(scenario==Raw::Shifted || shiftOnce);
                    BYTE q[12]{};
                    BuildPositionQ(q,0,1,1,0,0,0,BYTE(frame/4500),BYTE(frame/75%60),BYTE(frame%75));
                    auto* pw=data.data()+96*i;
                    for (unsigned j=0;j<96;++j) if (q[j/8]&(128>>(j%8))) pw[j]=64;
                    if (scenario==Raw::Blank && i==0) memset(pw,0,96);
                    if (scenario==Raw::Dense) for (unsigned j=0;j<96;++j) pw[j]|=1;
                    if ((scenario==Raw::Broad || (a>=first && a<first+225)) &&
                        (a%75==5 || a%75==27) && !(scenario==Raw::Two && pass>2)) {
                        const unsigned j=scenario==Raw::Moving ? 40+pass : 40;
                        pw[j]^=scenario==Raw::Payload ? 1 : 65;
                        if (a%75==27 && scenario!=Raw::Payload) pw[j+1]^=65;
                    }
                }
                return true;
            };
            const auto good=Cl9pRaw::Check(test,transport,current);
            if (scenario==Raw::Quiet) {
                check(good && !reads && group.raw.empty(),"no raw commands without a sustained warning");
                continue;
            }
            if (scenario==Raw::Cancel) {
                check(!good && reads==2,"a media change during a raw block prevents all further reads");
                continue;
            }
            auto& result=group.raw.at(0);
            if (scenario==Raw::Retry)
                check(shifted && good && result.sites==6 && result.rows.at(3).badQ==8 &&
                      result.rows.at(3).visits==4 && result.verdict=="disc_local",
                      "discard the entire shifted packet before retrying without duplicate counts");
            else if (scenario==Raw::Local) {
                check(good && result.verdict=="disc_local" && result.sites==6 && result.corroborated==6 &&
                      result.controls==6 && group.seconds[1].rawMark=='2',"one- and two-symbol raw errors count once per address");
                checkRawRoundTrip(group);
            } else if (scenario==Raw::Broad)
                check(good && result.verdict=="widespread" && result.controlSites==12,
                      "equally affected nearby sectors prevent a disc-local verdict");
            else if (scenario==Raw::Two || scenario==Raw::Moving || scenario==Raw::Payload)
                check(good && result.verdict=="inconclusive" && result.sites==0,
                      "two visits, changing symbol or payload without Q damage cannot vote "+std::to_string(int(scenario)));
            else if (scenario==Raw::NoFormatted || scenario==Raw::Tiny)
                check(good && result.verdict=="inconclusive" && result.sites==6,
                      "incomplete corroboration or no controls cannot classify the drive or disc "+std::to_string(int(scenario)));
            else
                check(good && result.verdict=="unavailable" && result.rows.empty() &&
                      group.seconds[0].rawMark=='?' && group.seconds[0].optical.repeated,
                      "missing, shifted, dense or partial data preserve the original warning "+std::to_string(int(scenario)));
        }
    }
    {
        using namespace Cl99Servo;
        Rescan area;
        for (unsigned i=0;i<11;++i) {
            auto& s=area.seconds.emplace_back();
            s.lba=i*75;
            s.flagged=i>=3 && i<=6;
            for (unsigned p=0;p<Visits;++p)
                s.channels[SignalSpan][p]={int(40+40*p),s.lba+1,s.lba+51};
        }
        auto& a=area.seconds;
        for (unsigned i=3;i<=6;++i) a[i].channels[SignalSpan][0].value=200;
        a[3].channels[SignalSpan][1].value=140;
        a[4].channels[SignalSpan][2].value=210;
        a[5].channels[SignalSpan][1].value=140;
        AnalyzeOptical(area);
        check(a[3].optical.Mark()=='+' && a[4].optical.Mark()=='+' &&
              a[5].optical.Mark()=='+' && a[6].optical.Mark()=='.',
              "alternating pairs of visits and a lone high pass cannot establish sustained repetition");
        a[4].channels[SignalSpan][1].value=140;
        a[5].channels[SignalSpan][2]={};
        AnalyzeOptical(area);
        check(a[3].optical.Mark()=='D' && a[4].optical.high==7 && a[5].optical.Mark()=='D' &&
              a[5].optical.usable==3 && a[6].optical.Mark()=='.',
              "the same two passes at the inclusive 1.75x threshold suffice with one missing visit");
        a[5].channels[SignalSpan][1].after=a[5].lba+75;
        AnalyzeOptical(area);
        check(a[5].optical.Mark()=='?' && !a[3].optical.repeated,
              "a stale or out-of-second bracket breaks the run and recomputation clears old marks");
        for (auto& s:a) s.flagged=true;
        AnalyzeOptical(area);
        check(a[4].optical.Mark()=='?', "no local reference cannot produce an optical warning");
        for (unsigned i=0;i<a.size();++i) {
            a[i].flagged=i==4;
            for (auto& v:a[i].channels[SignalSpan])
                v={i>=3 && i<=5 ? 100 : 50,a[i].lba+1,a[i].lba+30};
        }
        AnalyzeOptical(area);
        check(a[3].optical.Mark()=='D' && a[4].optical.Mark()=='D' && a[5].optical.Mark()=='D',
              "a sustained warning spans both sides of the original flagged second");
        a[4].flagged=false;
        a[8].flagged=true;
        AnalyzeOptical(area);
        check(a[4].optical.Mark()=='+' && a[8].optical.Mark()=='.',
              "a disconnected rise in the margin cannot certify an unrelated original flag");
        for (unsigned i=0;i<a.size();++i) {
            a[i].flagged=i>=4 && i<=6;
            for (auto& v:a[i].channels[SignalSpan]) v.value=a[i].flagged ? 90 : i<4 ? 30 : 70;
        }
        AnalyzeOptical(area);
        check(a[4].optical.Mark()=='.' && !a[4].optical.high,
              "a noisy reference can raise the detection threshold above the 1.75x minimum");
    }
    {
        auto runAt=[](unsigned start,unsigned length,int skip=-1) {
            Cl99Servo::SilenceWindow s;
            for (int sector=0;sector<=75;++sector) {
                if (sector==skip) continue;
                std::array<BYTE,AUDIO_SECTOR_SIZE> audio{};
                for (unsigned i=0;i<588;++i) {
                    const auto frame=sector*588+i;
                    // A single low bit in just one channel breaks the zero run.
                    if (frame<start+6 || frame>=start+6+length) audio[i*4+i%4]=1;
                }
                s.Add(sector,audio);
            }
            return s;
        };
        const auto all=runAt(0,44100);
        check(all.paired==76 && all.start==0 && all.longest==44100,
              "exact digital silence uses +6 frames and includes the last six from the next sector");
        const auto ending=runAt(43512,588);
        check(ending.start==43512 && ending.longest==588 && runAt(43513,587).longest==587 &&
              runAt(0,588).longest==588 && runAt(17321,588).start==17321 && !runAt(0,0).longest,
              "partial silence can start or end anywhere while even one nonzero stereo byte breaks it");
        const auto hole=runAt(0,44100,30);
        check(hole.paired==30 && hole.longest==30*588-6 && runAt(0,44100,75).paired==75,
              "missing sectors and a missing offset tail cannot certify silence");
    }
    auto sweep=[](S s,DiscInfo disc=plain(2300)){
        disc.accurateRipLookupAttempted=true;
        return runMeasurement<FeTeMenuOperation>(Case::Control,std::move(disc),s);
    };
    auto r=sweep(S::Live);
    check(!dev.ihas.switched && !dev.cl9p.polls && r.sweep.find("# rescan=")==std::string::npos,
          "a clean sweep never reprograms a monitor or schedules a rescan");
    {
        Cl99Servo::Sweep plan;
        plan.total=10001;
        auto& points=plan.windows.emplace_back().points;
        for (auto start:{0u,75u,2620u,2770u,9790u}) {
            auto& point=points.emplace_back();
            point.start=start;
            point.sectors=start==9790?211:150;
            point.flagged=true;
        }
        Cl99Servo::PlanRescans(plan);
        check(plan.rescans.size()==3 && plan.rescans.front().seconds.front().lba==0 &&
              plan.rescans.back().seconds.back().lba==9900 && !plan.rescanNote.empty() &&
              plan.rescans[1].seconds.size()==21 &&
              std::count_if(plan.rescans[1].seconds.begin(),plan.rescans[1].seconds.end(),
                            [](const auto& s){return s.flagged;})==5,
              "merge adjacent track flags, include partial overlaps and clip padding at both ends");
        const auto windows=Cl9pJitter::PlanWindows(plan.rescans,plan.total);
        check(windows.size()==2 && windows[0].first==0 && windows[0].end==77 &&
              windows[1].first==92 && windows[1].end==133,
              "merge overlapping jitter references without reading across a gap or into the trailing partial second");
        std::vector<Cl99Servo::Rescan> edge(1);
        edge[0].seconds={{4795*75},{4799*75}};
        const auto last=Cl9pJitter::PlanWindows(edge,4800*75);
        check(last.size()==1 && last.front().first==4765 && last.front().end==4798,
              "clip at absolute 79:59 after allowing for the two-second MSF offset");
        std::vector<JitterSample> sparse(55);
        for (DWORD i=0;i<sparse.size();++i) {
            sparse[i].lba=(i+(i>=25 ? 300 : 0))*75;
            sparse[i].jitter=i<25 ? 500 : i==25 ? 910 : 890;
        }
        check(Cl9pJitter::LocalRise(sparse,25)==20 && Cl9pJitter::LocalRise(sparse,24)==0,
              "a distant reference cannot bias either side of a gap in the jitter graph");
    }
    check(r.status==0 && r.preserved() && r.partial.empty() && r.snapshot=="prior" &&
          r.has("CL9P servo sweep") && r.has("0x75 (likely tracking) range 39") &&
          r.has("0x24 (likely focus) range    0") && !r.has("Average FE") &&
          !dev.gateCalls && !dev.sets && !dev.seeks && dev.addresses.empty() &&
          dev.ihas.traces==6 && dev.ihas.probes==23 && dev.ihas.config==3 &&
          dev.ihas.enables==1 && dev.ihas.disables==1 && !dev.ihas.enabled,
          "CL9P traverses multiple intervals within one temporary session");
    const auto initial=r.text.find("\r  0.0%  0/2300 Q sectors");
    const auto first=r.text.find("\r  5.2%  150/2300 Q sectors  Samples 1");
    const auto second=r.text.find("\r  10.4%  300/2300 Q sectors  Samples 1");
    const auto full=r.text.find("\r  100.0%  2300/2300 Q sectors  Samples 3");
    check(initial<first && first<second && second<full && full!=std::string::npos &&
          r.text.rfind("100.0%")==full+3,
          "CL9P resets the native meter, advances within the first sample and reaches 100% once");
    check(r.sweep.find("0,1000,1000,0,999,32,1032,")!=std::string::npos &&
          r.sweep.find("2000,300,300,2000,2299,2032,3032,1,1,yes,")!=std::string::npos &&
          r.sweep.find(",39,0,27000113,768,90,558,577,811,")!=std::string::npos && r.sweepPartial.empty() &&
          r.sweep.find("msf")==std::string::npos && r.sweep.find("reported_lba")==std::string::npos,
          "CSV separates the Q traversal, drive positions and trace-matched readings");
    check(r.has("FE - Focus error (0x24") && r.has("TE - Tracking error (0x75") &&
          r.has("Signal level (0x6C)") && r.has("Peak 770.00") && r.has("Peak 0.00") &&
          r.sweep.find("selector_6c,span_6c,gain_576a,gain_5733,gain_577b")!=std::string::npos &&
          dev.ihas.regs==112 && dev.ihas.levels==3 && dev.ihas.spans==16,
          "CL9P graphs include the measured zero and aligned level with separate span and gains");
    DWORD nextQ=0;
    bool contiguous=true;
    for(auto [at,count]:dev.ihas.qReads){contiguous&=at==nextQ;nextQ+=count;}
    check(contiguous && nextQ==2300,"Q reads traverse every sector including the partial end");
    check(r.has("Signal span (0x6C)") && r.has("No sustained span increase") && !dev.ihas.audioCommands &&
          r.sweep.find("span_peak,span_assessed,span_flags,span_indicator,span_profile")!=std::string::npos &&
          r.sweep.find(",90,7,0,no_flag,")!=std::string::npos,
          "stable spans are graphed and exported without a warning");
    r=sweep(S::FirstPositionOld);
    check(!r.status && r.has("Stale starting position") && dev.ihas.measurements==3 &&
          dev.ihas.qReads.size()>3 && dev.ihas.qReads[1].first==2268 && dev.ihas.qReads[1].second==32 &&
          dev.ihas.qReads[2]==dev.ihas.qReads.front() && r.sweep.find("0,1000,1000,0,999,")!=std::string::npos,
          "retry a stale range start once before measuring without double counting Q");
    r=sweep(S::PositionJump);
    check(r.status==1 && !dev.ihas.enables && dev.ihas.qReads.size()==3 && !dev.ihas.measurements &&
          r.sweep=="prior","a second stale position stops the sweep before any measurement");
    DiscInfo dataFirst;
    track(dataFirst,1,0,999,false);
    track(dataFirst,2,1000,2999);
    for (auto s:{S::BeforeRange,S::DataStart}) {
        r=sweep(s,dataFirst);
        check(r.status==1 && dev.ihas.positions==2 && !dev.ihas.probes &&
              r.sweep=="prior" && r.sweepPartial.empty(),
              "an earlier LBA or a data-track report cannot start an audio measurement "+std::to_string(int(s)));
    }
    for (auto s:{S::SpanRewind,S::ServoRewind,S::DataAfterSpan}) {
        r=sweep(s);
        check(r.status==1 && dev.ihas.measurements==(s==S::ServoRewind ? 1 : 0) &&
              r.sweep=="prior" && r.sweepPartial.empty() && !r.has("100.0%") &&
              dev.ihas.disables==1 && !dev.ihas.enabled,
              "reject a backwards step or a data track between measurements "+std::to_string(int(s)));
    }
    r=sweep(S::DataExtra);
    check(!r.status && r.sweep.find("150:150:90:0:182:182:1:1:558:577:811:0:-1:-1:0")!=std::string::npos,
          "a data-track report after an extra span excludes just that reading");
    DiscInfo zeroCRC;
    track(zeroCRC,7,76278,76652);
    r=sweep(S::ZeroCRC,zeroCRC);
    check(!r.status && r.sweep.find("76278,375,375,76278,76652,")!=std::string::npos &&
          r.sweep.find("76278:150:90:0:")!=std::string::npos,
          "a populated Q frame with a valid 0000 checksum counts as a match");
    r=sweep(S::BlankQ);
    check(!r.status && r.sweep.find("0:150:90:1:")!=std::string::npos,
          "a completely blank Q slot still counts as a failure");
    r=sweep(S::AdjacentGains,plain(6000));
    check(!r.status && dev.ihas.switched==3 && dev.ihas.restored==3 && !dev.ihas.focus &&
          r.sweep.find("# rescan=2 ")==std::string::npos,
          "overlapping rescan margins are captured only once across two primary flags");
    check(!r.status && r.has("Inspect track 1 at host LBAs 2600-2999. Peak span 140") &&
          r.has("Inspect track 1 at host LBAs 3000-3449. Peak span 200") &&
          r.has("local median 60, threshold 105") && r.has("local median 90, threshold 158") &&
          r.has("Regions to inspect 2.") && dev.ihas.compactSectors==6000 && !dev.ihas.boundary,
          "adjacent elevated runs with incompatible gains keep separate peaks and thresholds");
    r=sweep(S::SpanRun,plain(6000));
    check(r.has("Per-second rescans") && r.has("Span peak in flag") && r.has("288/288 positioned") &&
          r.sweep.find("# rescan=1 1800 1 40:")!=std::string::npos &&
          r.sweep.find(" 60:")!=std::string::npos && r.sweep.find(" 210:")!=std::string::npos &&
          r.sweep.find(" 712:")!=std::string::npos && r.has("4.20x") &&
          !dev.sets && !dev.ihas.focus && dev.ihas.switched==3 && dev.ihas.restored==3,
          "all four channels have per-second positions, three visits and baseline-relative summaries");
    check(r.status==0 && r.has("Inspect track 1 at host LBAs 1750-2299") &&
          r.has("local median 90, threshold 158") && r.has("Q CRC failures 0/550") &&
          r.sweep.find(",180,7,2,inspect,")!=std::string::npos && dev.ihas.measurements==6,
          "a span run crosses two FE/TE windows and does not require Q errors");
    {
        DiscInfo disc=plain(2000);
        track(disc,2,2000,3999);
        track(disc,3,4000,5999);
        disc.accurateRipLookupAttempted=true;
        disc.accurateRipPressings.assign(2,AccurateRipPressing(3));
        for (int number=1;number<=2;++number) {
            std::vector<std::vector<BYTE>> audio(2000,std::vector<BYTE>(2352));
            for (DWORD i=0;i<2000;++i) {
                const DWORD at=(number-1)*2000+i;
                audio[i][3]=BYTE(1+at%173);
                audio[i][2328]=BYTE(1+(at+1)%193);
            }
            uint32_t v1=0,v2=0;
            check(AccurateRip::CalculateCRCs(audio,number,3,v1,v2) && v1 && v2,"valid servo track references");
            disc.accurateRipPressings[0][number-1]={15,v1,0,false};
            disc.accurateRipPressings[1][number-1]={29,v2,0,false};
        }
        Accessibility::enabled=false;
        auto markerAtFirstFlag=[](const Report& report,char expected) {
            const auto start=report.text.find(" Check ");
            if (start==std::string::npos) return false;
            auto line=report.text.substr(start,report.text.find('\n',start)-start);
            // Color escapes have no display width in the native Output panel.
            for (auto at=line.find("\x1b[");at!=std::string::npos;at=line.find("\x1b[")) {
                const auto end=line.find('m',at);
                if (end==std::string::npos) return false;
                line.erase(at,end-at+1);
            }
            return line.size()==67 && line.find(expected,7)==7+1750*60/6000;
        };
        r=sweep(S::SpanRun,disc);
        check(!r.status && r.has("Region C2 0/550, audio differences 0  verified") &&
              r.has("C2 0/2000  AR match  v1 15  v2 29") && dev.ihas.compactSectors==4000 &&
              dev.ihas.boundary==4000 && r.sweep.find("result verified tracks 1|2")!=std::string::npos &&
              r.sweep.find("# track_3=")==std::string::npos && markerAtFirstFlag(r,'V') &&
              r.text.find("100.0%")>r.text.find("Track 2  C2 / AccurateRip"),
              "a TOC crossing checks both tracks after PLDS cleanup and marks the actual span columns");
        r=runMeasurement<FeTeMenuOperation>(Case::Cdr,disc,S::SpanRun,Cl9pJitterDevice::S::Good);
        check(!r.status && dev.ihas.compactSectors==4001 && dev.ihas.boundary==4000 &&
              r.has("Region C2 0/550, audio differences 0  verified") &&
              r.sweep.find("# track_2=start 2000 end_exclusive 4000 paired 2000 ")!=std::string::npos &&
              r.sweep.find("result verified tracks 1|2")!=std::string::npos,
              "the CD-R overlap before track 2 is counted only once in the region and track checks");
        {
            auto gap=disc;
            gap.tracks[0].startLBA=gap.tracks[0].index01LBA=32;
            gap.rawTocEntries={{1,32,1999},{2,2000,3999},{3,4000,5999}};
            gap.accurateRipPressings.clear();
            auto report=sweep(S::SpanRun,gap);
            check(!report.status && dev.ihas.compactSectors==3968 &&
                  report.sweep.find("# raw_toc=6000 32 2000 4000\n")!=std::string::npos &&
                  report.sweep.find("# track_1=start 32 end_exclusive 2000 paired 1968 ")!=std::string::npos &&
                  report.sweep.find("# rescan=1 1800 1 ")!=std::string::npos,
                  "a first pregap keeps servo rescans and preserves the original track starts for C2");
        }
        r=sweep(S::AudioC2,disc);
        check(!r.status && r.has("Region C2 1/550") && r.has("C2 1/2000  AR match") &&
              markerAtFirstFlag(r,'!') && r.sweep.find("result read_warning tracks 1|2")!=std::string::npos,
              "a real compact tail pointer overrides matching checksums and labels the region");
        r=sweep(S::AudioElsewhere,disc);
        check(!r.status && r.has("Region C2 0/550") && r.has("C2 1/2000  AR match") &&
              r.sweep.find("result read_warning tracks 1|2")!=std::string::npos,
              "track evidence outside the region does not inflate local C2 counts");
        r=sweep(S::AudioTail,disc);
        check(!r.status && r.has("Unconfirmed 0x20 2000") && r.has("C2 0/2000") &&
              r.sweep.find("tail20 550 result verified")!=std::string::npos,
              "an extended-only trailer is counted separately from confirmed pointers");
        r=sweep(S::AudioDifferent,disc);
        check(!r.status && r.has("audio differences 1") && r.has("AR incomplete") &&
              r.sweep.find("result read_warning tracks 1|2")!=std::string::npos,
              "inconsistent audio prevents track certification");
        r=sweep(S::AudioShort,disc);
        check(!r.status && r.has("AR incomplete") && r.sweep.find("result unverified tracks 1|2")!=std::string::npos,
              "incomplete compact C2 transfer never earns a verified marker");
        r=sweep(S::AudioCancel,disc);
        check(r.status==2 && r.sweep=="prior" && !r.has("100.0%") &&
              r.sweepPartial.find("# region_")==std::string::npos && r.sweepPartial.find("# track_")==std::string::npos,
              "cancellation during audio reads leaves the previous sweep intact and no partial verdict");
        r=sweep(S::AudioChange,disc);
        check(r.status==1 && !r.hasTOC && r.sweep=="prior" && r.sweepPartial.empty() && !r.has("100.0%"),
              "media change during the C2 pass vetoes publication");
        disc.accurateRipPressings[0][0].checksum++;
        disc.accurateRipPressings[1][0].confidence=0;
        r=sweep(S::SpanRun,disc);
        check(!r.status && r.has("AR no match at +6") && r.sweep.find("result ar_no_match tracks 1|2")!=std::string::npos,
              "a mismatching first track overrides the second track match");
        Accessibility::enabled=true;
        disc.accurateRipPressings.clear();
        r=sweep(S::SpanRun,disc);
        check(!r.status && r.has("Region C2 0/550") && r.has("AR unavailable") &&
              r.has("C2 0/2000") && !dev.ihas.boundary && !r.has(" Check   "),
              "accessible reports include counts without claiming absent AccurateRip evidence");
        disc.tracks[2].isAudio=false;
        r=sweep(S::SpanRun,disc);
        check(!r.status && !dev.ihas.audioCommands && r.has("Review only") &&
              r.sweep.find("result review tracks none")!=std::string::npos,
              "mixed discs do not trigger audio verification across data boundaries");
    }
    Accessibility::enabled=false;
    {
        auto quiet=[](S scenario,bool badReference=false,const std::string& peer={}) {
            DiscInfo disc=plain(2000);
            track(disc,2,2000,3999);
            track(disc,3,4000,5999);
            disc.accurateRipLookupAttempted=true;
            if (badReference) {
                disc.accurateRipPressings.assign(1,AccurateRipPressing(3));
                disc.accurateRipPressings[0][0]={1,1,0,false};
            }
            return runMeasurement<FeTeMenuOperation>(Case::Control,disc,scenario,Cl9pJitterDevice::S::Good,Cl9pBetaCadence::Off,peer);
        };
        r=quiet(S::SilentRun);
        check(!r.status && dev.ihas.compactSectors==4000 && !dev.ihas.boundary &&
              r.sweep.find("# silence=1725 P 76 42337 1763")!=std::string::npos &&
              r.sweep.find("# silence=1800 S 76 0 44100")!=std::string::npos &&
              r.sweep.find("# silence=1950 S 76 0 44100")!=std::string::npos &&
              r.sweep.find("# silence=2025 P 76 0 1758")!=std::string::npos &&
              r.sweep.find("# silence=2100 . 76")!=std::string::npos &&
              r.has("Unconfirmed 0x20") && r.has("  PCM    ") && r.has("outside detected silence"),
              "the paired read supplies silence across a TOC boundary with no extra audio or AR reference");
        auto pos=r.text.find("\n  PCM    ");
        auto line=pos==std::string::npos ? std::string() : r.text.substr(pos+10,r.text.find('\n',pos+1)-(pos+10));
        for (auto at=line.find("\x1b[");at!=std::string::npos;at=line.find("\x1b[")) {
            const auto end=line.find('m',at);
            if (end==std::string::npos) break;
            line.erase(at,end-at+1);
        }
        check(line=="........PSSSP...........", "the PCM graph has one mark in every corresponding servo and jitter column");
        check(r.has("  Optic  ") && r.has("  Q CRC  ") && r.has("Repeatable optical disturbance") &&
              r.has("D - repeatable 0x6C warning") && r.sweep.find("# optical=1800 D 7 7 3 2 1807 1826\n")!=std::string::npos &&
              r.sweep.find("# optical=1875 D 7 7 0 -1")!=std::string::npos &&
              r.sweep.find("# optical=1950 D 7 7 3 0")!=std::string::npos,
              "0x6C remains visible during silence, with only recurring populated Q failures at the same address");
        check(!r.status && dev.ihas.rawReads && r.has("Likely disc-local disturbance") && r.has("  Raw PW ") &&
              r.has("L likely disc-local") &&
              r.sweep.find(" disc_local ")!=std::string::npos &&
              r.sweep.find("1807:50:96:15")!=std::string::npos,
              "menu 33 preserves matching raw positions separately from silence and audio checks");
        check(r.sweep.find("# raw_toc=6000 0 2000 4000\n")!=std::string::npos &&
              r.has("Menu 31 comparison unavailable") && !r.has("\n  Match  "),
              "menu 33 writes the TOC but leaves unsampled comparisons blank");
        std::string peer=
            "# completed=true\n# drive=ATAPI iHAS124 F CL9P\n# raw_toc=6000 0 2000 4000\n"
            "# whole_seconds_planned=80\n# samples=80\n# trailing_sectors_excluded=0\n"
            "# raw_pw=1800 2025 disc_local 6 2 0 3 local\n"
            "# raw_second=1350 control 4 0 0\n# raw_second=1275 control 4 0 0\n# raw_second=1200 control 4 0 0\n"
            "# raw_second=1800 event 4 12 3 1800:50:96:15 1807:50:96:15 1826:50:96:15\n"
            "# raw_second=1875 event 4 8 2 1875:50:96:7 1882:50:96:15\n"
            "# raw_second=1950 event 4 4 1 1951:50:96:15\n"
            "# optical=1800 D 7 7 3 2 1807 1826\n# optical=1875 D 7 7 3 0\n# optical=1950 D 7 7 3 0\n"
            "lba,raw_jitter_candidate,marker_minute\n";
        for (int n=0;n<80;++n) peer+=std::to_string(n*75)+",860,0\n";
        const auto cross=quiet(S::SilentRun,false,peer);
        check(!cross.status && cross.has("5 exact matches in 3 shared s") && cross.has("4 on all 8 reads") &&
              cross.has("Menu 31 = 6   Menu 33 = 9") && cross.has("\n Match ") && cross.has("\n  Match  ") &&
              cross.has("320 ") && cross.sweep.find("1807:50:96:15")!=std::string::npos && cross.has("  PCM    "),
              "menu 33 adds exact per-second and overview matches without changing the scan");
        auto wrong=peer;
        wrong.replace(wrong.find("2000 4000"),4,"2001");
        const auto skipped=quiet(S::SilentRun,false,wrong);
        check(!skipped.status && skipped.has("Menu 31 comparison skipped") && !skipped.has("\n  Match  "),
              "equal length and different track starts cannot produce a match");
        for (S scenario:{S::SilentC2,S::SilentDifferent,S::SilentDisputed}) {
            r=quiet(scenario);
            const auto expected=scenario==S::SilentDisputed ? "# silence=1800 ? 76 - -" : "# silence=1800 ! 76 - -";
            check(!r.status && r.sweep.find(expected)!=std::string::npos &&
                  r.sweep.find("# silence=1800 S")==std::string::npos &&
                  r.sweep.find("# optical=1800 D ")!=std::string::npos,
                  "silent audio cannot hide C2, conflicting PCM or disputed data "+std::to_string(int(scenario)));
        }
        r=quiet(S::SilentRun,true);
        check(!r.status && r.sweep.find("# silence=1800 X 76 - -")!=std::string::npos &&
              r.has("AR no match at +6") && r.sweep.find("# optical=1800 D ")!=std::string::npos,
              "a checksum mismatch takes priority over silence independently of the optical warning");
    }
    {
        using J=Cl9pJitterDevice::S;
        auto rescan=[](J scenario,Case test=Case::Control) {
            auto disc=plain(6000);
            disc.accurateRipLookupAttempted=true;
            return runMeasurement<FeTeMenuOperation>(test,disc,S::SpanRun,scenario);
        };
        r=rescan(J::Good);
        check(!r.status && dev.cl9p.starts==2 && dev.cl9p.details==2 && !dev.cl9p.writes &&
              dev.cl9p.start==60 && dev.cl9p.end==71 && !dev.sets && r.has("  Jitter ") &&
              r.has("Jitter max change") && r.has("69/69 CD seconds including reference") &&
              r.sweep.find("# jitter=1800 908 1877 0 ")!=std::string::npos &&
              r.sweep.find("# jitter_block=1 60 11 ")!=std::string::npos,
              "jitter aligns by LBA across absolute minute boundaries after PLDS and C2 with no beta");
        check(r.text.find("97.0%  Track")<r.text.find("97.0%  Jitter rescans") &&
              r.text.find("97.0%  Jitter rescans")<r.text.find("99.9%  Jitter rescans") &&
              r.text.find("99.9%  Jitter rescans")<r.text.find("100.0%") &&
              r.text.find("100.0%")==r.text.rfind("100.0%"),
              "progress advances through the new phase and reaches 100 percent only after jitter");
        check(r.has("  Jitter ") && r.has("908 raw (+0)") && r.has("  Audio  ") &&
              r.text.find("  Level  ")<r.text.find("\n  Jitter ",r.text.find("  Level  ")) && r.text.find("\n  Jitter ",r.text.find("  Level  "))<r.text.find("  Audio  "),
              "console includes aligned jitter bars and numeric values before independent audio results");
        r=rescan(J::Good,Case::Cdr);
        check(!r.status && dev.cl9p.details==2 && !dev.cl9p.writes && !dev.sets &&
              r.sweep.find("# jitter=1800 ")!=std::string::npos,
              "menu 33 jitter rescans accept the CD-R default speeds without beta");
        for (auto scenario:{J::ExtraOnce,J::RepeatedSecond,J::EarlySecond}) {
            r=rescan(scenario,Case::Cdr);
            check(!r.status && dev.cl9p.starts==7 && !dev.cl9p.writes &&
                  r.sweep.find("# jitter_block=0 2 3 ")!=std::string::npos &&
                  r.sweep.find("# jitter_block=5 60 11 ")!=std::string::npos &&
                  r.has("69/69 CD seconds including reference"),
                  "menu 33 retains short-block recovery for ambiguous CD-R rescan windows");
        }
        r=rescan(J::Hole);
        check(!r.status && dev.cl9p.starts==3 && r.sweep.find("# jitter=150 913 227 1 ")!=std::string::npos,
              "missing jitter timestamp gets its own validated one-second recovery block");
        for (auto s:{J::OtherRate,J::FailLater,J::BadMean}) {
            r=rescan(s);
            check(!r.status && r.has("Jitter unavailable") && r.has("Span peak in flag") &&
                  r.sweep.find("# jitter=")==std::string::npos && r.sweep.find("# jitter_unavailable=")!=std::string::npos &&
                  (s!=J::OtherRate || !dev.cl9p.starts),
                  "bad interval or wrong speed retains servo and audio but no jitter "+std::to_string(int(s)));
        }
        for (auto s:{J::Cancel,J::Change,J::SpeedChanged}) {
            r=rescan(s);
            check(r.status && r.sweep=="prior" && !r.has("100.0%") && dev.cl9p.starts==1 &&
                  (s!=J::Cancel || (!dev.cl9p.running && r.stopped)) && (s!=J::Change || !r.hasTOC),
                  "interruption, media change or unverified FF cleanup prevents publication "+std::to_string(int(s)));
        }
    }
    r=sweep(S::RescanStale,plain(6000));
    check(!r.status && r.has("0/288 positioned") && r.has("  FE     ") && r.text.find(std::string(24,'?'))!=std::string::npos &&
          r.sweep.find(" 1 -|-|- -|-|- -|-|- -|-|-")!=std::string::npos &&
          dev.ihas.compactSectors==6000, "stale positions create graph gaps while audio checks still run");
    r=sweep(S::RepeatQShift,plain(6000));
    check(!r.status && r.sweep.find("# optical=1800 D 7 7 0 -1")!=std::string::npos,
          "shifted formatted Q cannot assign CRC failures to exact raw addresses");
    r=sweep(S::RepeatQRetry,plain(6000));
    check(!r.status && r.sweep.find("# optical=1800 D 7 7 3 1 1807")!=std::string::npos,
          "a rejected Q attempt contributes no votes, only a validated retry counts");
    for (auto s:{S::RepeatQCancel,S::RepeatQSwap}) {
        r=sweep(s,plain(6000));
        check(r.status==(s==S::RepeatQCancel ? 2 : 1) && r.sweep=="prior" &&
              !r.has("100.0%") && !dev.ihas.enabled && !dev.ihas.focus && !dev.ihas.audioCommands &&
              (s!=S::RepeatQSwap || !r.hasTOC),
              "interruption during a Q repeat check closes the gate and prevents publication "+std::to_string(int(s)));
    }
    r=sweep(S::RescanGuard,plain(6000));
    check(!r.status && !dev.ihas.switched && r.has("Could not verify the default monitor") &&
          dev.ihas.compactSectors==6000, "unknown monitor state blocks automatic selection");
    r=sweep(S::RescanShort,plain(6000));
    check(!r.status && !dev.ihas.focus && !dev.ihas.enabled && dev.ihas.restored==1 &&
          r.has("Per-second scan stopped") && r.sweep.find("# rescan=")==std::string::npos &&
          dev.ihas.compactSectors==6000, "short focus response restores routing and retains audio verification");
    for (auto s:{S::RescanCancel,S::RescanSwap,S::RescanRestore}) {
        r=sweep(s,plain(6000));
        check(r.status==(s==S::RescanCancel ? 2 : 1) && r.sweep=="prior" &&
              !r.has("100.0%") && !dev.ihas.enabled && !dev.ihas.audioCommands &&
              (s==S::RescanRestore ? dev.ihas.restored>=2 && r.sweepPartial.empty() :
                                      !dev.ihas.focus && dev.ihas.restored==1) &&
              (s!=S::RescanSwap || !r.hasTOC),
              "cancellation, media change and restoration failure cannot certify a rescan "+std::to_string(int(s)));
    }
    Accessibility::enabled=true;
    for (auto s:{S::SpanSpike,S::SpanGain,S::SpanPosition,S::SpanZero}) {
        r=sweep(s,plain(6000));
        check(!r.status && !r.has("Inspect track") && r.sweep.find(",inspect,")==std::string::npos &&
              (s!=S::SpanZero || r.has("Insufficient positioned samples")),
              "isolated, incomparable or unpositioned spans cannot form a flag "+std::to_string(int(s)));
    }
    r=sweep(S::QSparse,plain(6000));
    check(!r.status && !r.has("Inspect track") && r.sweep.find("0:150:90:19:")!=std::string::npos,
          "Q checksum failures are counted separately and cannot trigger the span screen");
    r=sweep(S::QRetry,plain(6000));
    check(!r.status && r.sweep.find("0:150:90:0:")!=std::string::npos,
          "a repeated Q block counts only the accepted attempt");
    for (auto s:{S::ShortSpan,S::SpanCancel,S::SpanSwap}) {
        r=sweep(s,plain(6000));
        check(r.status==(s==S::SpanCancel?2:1) && r.sweep=="prior" && r.sweepPartial.empty() &&
              !dev.ihas.enabled && dev.ihas.disables==1 && (s!=S::SpanSwap || !r.hasTOC),
              "extra span reads honor reply length, cancellation and media guards "+std::to_string(int(s)));
    }
    for (auto s:{S::WrongSlot,S::WrongRoute,S::BadRegister,S::ShortRegister}) {
        r=sweep(s);
        check(r.status==1 && r.sweep=="prior" && !dev.ihas.probes && !dev.ihas.enables,
              "unsafe monitor route or invalid register reply blocks measurement");
    }
    for (auto s:{S::ShortLevel,S::InvalidLevel,S::InvalidSpan,S::SignalCancelled}) {
        r=sweep(s);
        check(r.status==(s==S::SignalCancelled ? 2 : 1) && r.sweep=="prior" &&
              r.sweepPartial.empty() && dev.ihas.disables==1 && !dev.ihas.measurements,
              "failed signal sample cannot publish a window or strand temporary mode");
    }
    r=sweep(S::LateSignal);
    check(r.status==1 && r.sweep=="prior" && dev.ihas.enables==1 && dev.ihas.disables==1 &&
          r.sweepPartial.find("27000113,768,90,558,577,811")!=std::string::npos &&
          r.sweepPartial.find(",unassessed,")!=std::string::npos &&
          r.sweepPartial.find("# q_sectors_traversed=1000")!=std::string::npos,
          "failed second signal keeps only the complete first window");
    r=sweep(S::LowLevel,plain(375));
    check(!r.status && r.has("level range      0 to 0") && r.sweep.find("27000113,0,90,")!=std::string::npos,
          "signed level offset -512 is zero, distinct from absent data");
    r=sweep(S::MaxLevel,plain(375));
    check(!r.status && r.has("level range      1023 to 1023"),"maximum 10-bit level is valid");
    auto mixed=plain(1200);
    track(mixed,2,1200,2199,false);
    track(mixed,3,2200,2599);
    r=sweep(S::Live,mixed);
    check(!r.status && r.sweep.find("# q_sectors_traversed=1600")!=std::string::npos &&
        r.sweep.find("2200,400,400")!=std::string::npos &&
        r.has("\r  60.0%  1200/1600 Q sectors") && r.has("\r  100.0%  1600/1600 Q sectors") &&
        std::all_of(dev.ihas.qReads.begin(),dev.ihas.qReads.end(),[](auto pair){
            return pair.first+pair.second<=1200 || pair.first>=2200;
        }),"CL9P skips data ranges without pretending to measure the gap");
    r=sweep(S::CL99);
    check(!r.status && r.preserved() && !dev.ihas.enables && !dev.ihas.disables &&
          dev.ihas.qReads.empty() && !dev.ihas.regs && dev.ihas.probes==1 && r.sweep=="prior" &&
          !r.has("\r  0.0%") && r.snapshot.find("CL99,25,100,1964AABB")!=std::string::npos,
          "CL99 retains its unpositioned decoder without negotiating a CL9P sweep");
    r=sweep(S::Direct);
    check(!r.status && !dev.ihas.enables && !dev.ihas.disables && dev.ihas.probes==22,
          "an existing vendor session is left untouched");
    for(auto s:{S::QShort,S::QDamaged,S::QDisplaced,S::PositionStale,S::PositionJump,
                S::PositionShort,S::PositionReject}){
        r=sweep(s);
        check(r.status==1 && r.sweep=="prior" && r.sweepPartial.empty() && !dev.sets &&
              (s!=S::PositionReject || !dev.ihas.enables),
              "bad position evidence cannot publish a sweep "+std::to_string(int(s)));
    }
    for(auto s:{S::QRetry,S::QSparse,S::LeadOut}){
        r=sweep(s,plain(375));
        check(!r.status && r.sweep.find("yes,")!=std::string::npos &&
            (s!=S::QRetry || dev.ihas.qReads[0]==dev.ihas.qReads[1]),
            "Q retry, sparse errors and lead-out are handled explicitly "+std::to_string(int(s)));
    }
    for(auto s:{S::LateReject,S::LateCancel,S::LateSwap,S::LateRestore}){
        r=sweep(s);
        const bool discard=s==S::LateSwap || s==S::LateRestore;
        check(r.has("\r  34.7%  1000/2300 Q sectors") && !r.has("100.0%"),
              "an interrupted scan or failed cleanup cannot finish the meter "+std::to_string(int(s)));
        check(r.status==(s==S::LateCancel?2:1) && r.sweep=="prior" &&
            dev.ihas.enables==1 && dev.ihas.disables==1 &&
            (discard ? r.sweepPartial.empty() : r.sweepPartial.starts_with("# completed=false") &&
             r.sweepPartial.find("# q_sectors_traversed=1000")!=std::string::npos),
            "interrupted sweep cleanup and publication "+std::to_string(int(s)));
    }
    r=sweep(S::Wrapped);
    check(!r.status && r.preserved(),"the 25-pair record can wrap around the ring");
    for(auto s:{S::Unknown,S::WrongVendor,S::InvalidConfig,S::BadChecksum,S::ShortConfig}){
        r=sweep(s);
        check(r.status==1 && r.sweep=="prior" && r.preserved() && !dev.ihas.probes &&
              !dev.ihas.enables && !dev.gateCalls && !dev.sets &&
              (dev.ihas.config==0)==(s==S::Unknown || s==S::WrongVendor),
              "identity and configuration guards reject unsafe probes "+std::to_string(int(s)));
    }
    for(auto s:{S::Stale,S::Mismatch,S::MissingTrace,S::ShortReply,S::Padded,S::RefuseMode,S::RestoreFailure}){
        r=sweep(s);
        check(r.status==1 && r.sweep=="prior" && r.preserved() && !r.has("likely tracking") &&
              dev.ihas.enables==1 && dev.ihas.disables==1 && !dev.sets && !dev.probes &&
              (s!=S::RestoreFailure || r.has("Could not restore PLDS mode")),
              "no publication on invalid evidence or failed mode change "+std::to_string(int(s)));
    }
    for(auto s:{S::Deferred,S::InvalidField}){
        r=sweep(s);
        check(r.status==1 && r.sweep=="prior" && !dev.ihas.enables && dev.ihas.probes==1,
              "deferred errors and bad fields do not trigger temporary mode");
    }
    r=sweep(S::Cancel);
    check(r.status==2 && r.sweep=="prior" && dev.ihas.disables==1 && dev.ihas.probes==1,
          "cancel after enabling still restores the mode");
    r=sweep(S::Swap);
    check(r.status==1 && r.sweep=="prior" && !r.hasTOC && dev.ihas.disables==1,
          "media change discards the snapshot and restores the same handle");
    r=sweep(S::Reopen);
    check(r.status==1 && r.sweep=="prior" && !r.hasTOC && !dev.ihas.disables,
          "never restore vendor mode on a replacement drive");
    r=sweep(S::BlockLog);
    check(r.status==MenuOutcome::CompletedWithWarnings && r.preserved() && r.has("Could not save"),
          "a blocked sweep log leaves the scan log intact");
    r=run(Case::Control);
    check(r.complete() && dev.probes==2 && dev.trials==1 && dev.polls==5 &&
          dev.positioning==std::vector<DWORD>{75,1} && dev.initializations==dev.positioning &&
          dev.addresses==std::vector<DWORD>{75,1,75,150,225,300},
        "separate trial, nonzero restart, and addressed 16-byte readbacks");
    check(r.has("100.0%") && r.has("900 at LBA 0") && r.has("800 at LBA 0") &&
          r.has("190.8") && r.has("178.8") && r.has("FE/TE Report (raw values)") && r.has("unverified"),
        "statistics include the first interval and avoid a calibrated quality verdict");
    check(r.normal.find("# experimental=true")!=std::string::npos &&
          r.normal.find("4-5 unsigned BE16 FE, 6-7 unsigned BE16 TE")!=std::string::npos &&
          r.normal.find("# msf_offset_frames=0")!=std::string::npos &&
          r.normal.find("# format=DF 08 02 (16 bytes)")!=std::string::npos &&
          r.normal.find("lba,focus_error,tracking_error,sectors,reported_lba,raw_packet_hex\n"
                        "0,900,800,75,1,00000001038403200000000000000000\n")!=std::string::npos,
        "CSV preserves provisional fields, host coverage, reported position and full packet");
    check(dev.read==3520 && dev.write==5280 && !dev.wrongWrite && dev.sets==2,
        "successful scan restores read speed and never changes selected write rate");
    check(r.has("Use Cancel to stop") && !r.has("Ctrl+C") && !r.has("Escape"),
        "instructions match the GUI cancellation control");
    r=run(Case::Control,plain(1));
    check(r.status==1 && r.preserved() && !dev.sets && !dev.gateCalls && !dev.probes && dev.addresses.empty(),
        "cannot borrow a nonzero LBA outside a zero-only range");
    r=run(Case::ZeroPosition);
    check(r.status==1 && r.preserved() && dev.polls==3 && r.partial.empty(),
        "zero position with nonzero counters cannot confirm an addressed read");
    r=run(Case::Reject);
    check(r.status==1 && r.preserved() && !dev.sets && !dev.legacySpeedCalls && !dev.trials &&
          r.has("Trial initialization DF 08 01 at LBA 75 rejected a command field (05/24/00)") &&
          r.has("CDB byte 4 bit 2") && r.has("FE/TE support remains unconfirmed") &&
          r.has("No focus or tracking error measurements") && r.has("cannot determine disc quality") &&
          !r.has("not supported") && !r.has("recognised"),
        "invalid field identifies the failed initialization without a hardware or disc verdict");
    r=run(Case::RejectTrial);
    check(r.status==1 && r.preserved() && !dev.sets && !dev.polls && dev.trials==1 &&
          r.has("Trial readback DF 08 02 at LBA 75 rejected a command field (05/24/00)"),
        "readback rejection cannot be mistaken for initialization failure");
    for(auto test:{Case::Gate,Case::Transient,Case::Deferred,Case::BadInit,Case::BadTrialInit,
                   Case::FailProbeHead,Case::NoSense,Case::Pioneer}){
        r=run(test);
        check(r.status==1 && r.preserved() && !dev.sets && !dev.legacySpeedCalls && dev.heads.empty() &&
              dev.addresses.empty() && r.has("unconfirmed") &&
              ((test!=Case::Gate && test!=Case::Pioneer) || !dev.probes),
            "unavailable or incomplete trial cannot start a sweep "+std::to_string(int(test)));
    }
    r=run(Case::NoField);
    check(r.has("05/24/00") && !r.has("CDB byte") && !r.has("parameter byte"),
        "missing field pointer never becomes an invented byte or bit");
    r=run(Case::Gate);
    check(!dev.probes && r.has("No FE/TE command was tested"),"prerequisite failure reports untested servo commands");
    r=run(Case::FailProbeHead);
    check(!dev.probes && r.has("Trial FE/TE positioning") && r.has("READ CD at LBA 75 (03/11/00)"),
        "trial positioning failure includes failing sector and sense");
    r=run(Case::FailStartHead);
    check(dev.probes==1 && r.has("Scan FE/TE positioning") && r.has("READ CD at LBA 1 (03/11/00)"),
        "restart positioning failure is distinguished from a failed trial");
    r=run(Case::ShortHead);
    check(r.status==1 && r.preserved() && !dev.polls && r.has("READ CD at LBA 16 short transfer"),
        "a partial audio transfer cannot drive an interval");
    check(run(Case::RecoveredData).complete(),"complete current recovered servo data remains usable");
    for(auto test:{Case::Short0,Case::Short6,Case::Short15,Case::Overlong,Case::DeferredData,Case::MalformedSense,
                   Case::LateEmpty,Case::IncompleteSense,Case::FailedWithData}){
        r=run(test);
        check(r.status==1 && r.preserved() && r.partial.starts_with("# completed=false") &&
            r.partial.find("sectors_covered=225")!=std::string::npos && dev.heads.size()==4,
            "incomplete packet cannot become a terminal zero sample "+std::to_string(int(test)));
    }
    checkAudioPlan<FeTeMenuOperation>();
    for(auto test:{Case::Seek,Case::Head,Case::OneChunk,Case::RejectRestart,Case::FailStartHead,Case::BadRestartLength}){
        r=run(test);
        check(r.status==1 && r.preserved() && !dev.polls && !r.has("FE/TE Report") &&
            (test!=Case::OneChunk || (r.has("READ CD at LBA 16") && r.has("03/11/00"))),
            "failed scan positioning or head read cannot supply measurements "+std::to_string(int(test)));
    }
    checkMeasurementLifecycle<FeTeMenuOperation>();
    dev=Device(Case::Control);
    ScsiDrive a,b;a.Open(L'X');b.Open(L'Y');
    bool done=false;FeTeSample sample;
    check(a.SupportsLiteOnFeTe(75,449) && a.LiteOnFeTeStart(75,449) &&
        b.SupportsLiteOnFeTe(5000,5374) && b.LiteOnFeTeStart(5000,5374) &&
        a.LiteOnFeTePoll(sample,done) && sample.lba==75 &&
        b.LiteOnFeTePoll(sample,done) && sample.lba==5000,
        "two interleaved drives retain independent cursors");
    a.LiteOnFeTeStop();b.Close();
    check(!a.LiteOnFeTePoll(sample,done) && !b.LiteOnFeTePoll(sample,done) &&
        b.Open(L'X') && !b.LiteOnFeTePoll(sample,done),"stopped and reopened drives reject orphan polls");

    OpticalDrive o;FeTeResult result;
    result.completed=true;result.totalSectors=result.covered=1;
    auto& row=result.samples.emplace_back();
    row.sectors=1;row.bytes=16;row.packet[2]=2;
    auto target=root/L"prior.csv";std::ofstream(target)<<"keep";
    check(o.SaveFeTeLog(result,(root/L"valid.csv").wstring()),"valid single-row staged report can be saved");
    row.bytes=15;
    check(!o.SaveFeTeLog(result,target.wstring()) && contents(target)=="keep",
        "a short packet cannot be exported even when the caller marks the scan complete");
    row.bytes=16;row.sectors=2;
    check(!o.SaveFeTeLog(result,target.wstring()) && contents(target)=="keep",
        "CSV checks row coverage against the completed scan");
    row.sectors=1;
    check(!o.SaveFeTeLog(result,target.wstring(),[]{g_interrupt.SetInterrupted(true);return true;}) &&
        contents(target)=="keep","cancel before atomic replace preserves the prior log");
    g_interrupt.SetInterrupted(false);
    check(!o.SaveFeTeLog(result,target.wstring(),[]{return false;}) && contents(target)=="keep",
        "final identity veto preserves the prior log");
    HANDLE held=CreateFileW(target.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    bool replaced=o.SaveFeTeLog(result,target.wstring());
    if(held!=INVALID_HANDLE_VALUE)CloseHandle(held);
    check(held!=INVALID_HANDLE_VALUE && !replaced && contents(target)=="keep",
        "failed replacement leaves a locked destination intact");
    // Speed policy must cover opening and switching drives, and unwind on cancellation.
    for(auto test:{Case::Deferred,Case::Qualified,Case::ServoOpcode,Case::EmptyTrial,Case::Transient,
                   Case::DeferredOpcode,Case::NoQualifier}){
        dev=Device(test);
        ScsiDrive d;d.Open(L'X');
        const bool failed=!d.SupportsLiteOnFeTe(0,374);
        dev.test=Case::Control;
        check(failed && d.SupportsLiteOnFeTe(0,374) && dev.probes==2,
            "a previous failure does not poison the next probe "+std::to_string(int(test)));
        dev.test=Case::Reject;
        check(!d.SupportsLiteOnFeTe(0,374) && dev.probes==3 && !d.LiteOnFeTeStart(0,374),
            "a previous positive trial cannot mask a later rejection "+std::to_string(int(test)));
    }
    r=run(Case::EmptyTrial);
    check(r.status==1 && r.preserved() && !dev.sets && dev.trials==3 &&
          r.has("Trial readback DF 08 02 at LBA 75 returned 16 bytes") &&
          r.has("No usable position after three readbacks"),"empty trial identifies the readback and stops");
    r=run(Case::InvalidTrial);
    check(r.status==1 && !dev.sets && r.has("Trial readback DF 08 02") && r.has("returned 16 bytes") &&
          r.has("Invalid minute"),"malformed trial cannot confirm support");
    r=run(Case::ShortTrial);
    check(r.status==1 && !dev.sets && r.has("DF 08 02 at LBA 75 returned 6 of 16 bytes"),
        "short trial preserves the actual transfer length");

    fs::remove_all(root);
    return failures?1:0;
}
