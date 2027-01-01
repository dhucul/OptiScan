#pragma once
#include "DiagnosticEvidence.h"
#include "BuildInfo.h"
#include "AnalysisTypes.h"
#include <array>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>

namespace MultiPass {
using namespace Diagnostics;
inline const char* Name(MultiPassMode mode) {
    return mode==MultiPassMode::Full ? "Full" : mode==MultiPassMode::Adaptive ? "Adaptive" : "Quick";
}
inline const char* Label(AudioVerdict v) {
    switch (v) {
    case AudioVerdict::Identical: return "identical";
    case AudioVerdict::Majority: return "majority";
    case AudioVerdict::Unreadable: return "unreadable";
    case AudioVerdict::Unresolved: return "unresolved";
    default: return "unconfirmed";
    }
}

inline Ranges Extents(const DiscInfo& disc) {
    Ranges ranges;
    for (const auto& t:disc.tracks) if (t.isAudio) {
        const DWORD lo=t.trackNumber==1 ? 0 : t.pregapLBA;
        if (t.trackNumber<1 || t.trackNumber>99 || lo>t.startLBA || t.startLBA>t.endLBA ||
            t.endLBA>=449850 || (!ranges.empty() && lo<=ranges.back().second) ||
            (disc.leadOutLBA && t.endLBA>=disc.leadOutLBA)) return {};
        ranges.emplace_back(lo,t.endLBA);
    }
    return DiscRot::NormalizeAudioRanges(std::move(ranges));
}
inline std::vector<DWORD> Plan(const DiscInfo& disc,const Ranges& ranges,MultiPassMode mode) {
    std::vector<DWORD> sites;
    const DWORD n=SectorCount(ranges);
    if (mode==MultiPassMode::Full || n<=1000) {
        sites.reserve(n);
        for (auto [lo,hi]:ranges) for (DWORD at=lo;at<=hi;++at) sites.push_back(at);
        return sites;
    }
    // Consecutive samples supply actual neighbors for raw Q analysis.
    std::set<DWORD> grid;
    for (unsigned i=0;i<200;++i)
        AddWindow(grid,AudioAt(ranges,DWORD(std::uint64_t(n-1)*i/199)),2,ranges);
    for (const auto& t:disc.tracks) if (t.isAudio) {
        AddWindow(grid,t.trackNumber==1 ? 0 : t.pregapLBA,2,ranges);
        AddWindow(grid,t.startLBA,2,ranges);
        AddWindow(grid,t.endLBA,2,ranges);
        if (t.index01LBA) AddWindow(grid,t.index01LBA,2,ranges);
        if (t.qIndexes) {
            AddWindow(grid,t.qIndexes->index00LBA,2,ranges);
            AddWindow(grid,t.qIndexes->index01LBA,2,ranges);
        }
    }
    return {grid.begin(),grid.end()};
}

// Keep one copy per distinct sector value. Large sweeps spill to a private,
// delete-on-close scratch file. No audio or subchannel image is opened.
class Samples {
    static constexpr unsigned memoryLimit=2048;
    std::vector<PCM> memory;
    HANDLE file=INVALID_HANDLE_VALUE;
    unsigned count=0;
    void Open() {
        wchar_t dir[MAX_PATH+1]{};
        const DWORD length=GetTempPathW(MAX_PATH,dir);
        if (!length || length>=MAX_PATH) throw std::runtime_error("Temporary folder unavailable");
        for (unsigned i=0;i<100;++i) {
            auto path=std::filesystem::path(dir)/(L"OptiScan_MP_"+std::to_wstring(GetCurrentProcessId())+
                L"_"+std::to_wstring(GetTickCount64())+L"_"+std::to_wstring(i)+L".tmp");
            file=CreateFileW(path.c_str(),GENERIC_READ|GENERIC_WRITE|DELETE,0,nullptr,CREATE_NEW,
                FILE_ATTRIBUTE_TEMPORARY|FILE_FLAG_DELETE_ON_CLOSE,nullptr);
            if (file!=INVALID_HANDLE_VALUE) return;
            if (GetLastError()!=ERROR_FILE_EXISTS) break;
        }
        throw std::runtime_error("Cannot create private verification scratch file");
    }
    void Seek(unsigned id) {
        LARGE_INTEGER offset{};
        offset.QuadPart=LONGLONG(id-memoryLimit)*AUDIO_SECTOR_SIZE;
        if (!SetFilePointerEx(file,offset,nullptr,FILE_BEGIN)) throw std::runtime_error("Scratch seek failed");
    }
public:
    Samples()=default;
    Samples(const Samples&)=delete;
    Samples& operator=(const Samples&)=delete;
    ~Samples() { if (file!=INVALID_HANDLE_VALUE) CloseHandle(file); }
    unsigned Add(const PCM& bytes) {
        if (count<memoryLimit) memory.push_back(bytes);
        else {
            if (file==INVALID_HANDLE_VALUE) Open();
            Seek(count);
            DWORD n=0;
            if (!WriteFile(file,bytes.data(),AUDIO_SECTOR_SIZE,&n,nullptr) || n!=AUDIO_SECTOR_SIZE)
                throw std::runtime_error("Cannot store verification bytes. Check temporary disk space");
        }
        return count++;
    }
    bool Equal(unsigned id,const PCM& bytes) {
        if (id<memoryLimit) return memory.at(id)==bytes;
        Seek(id);
        DWORD n=0;
        PCM saved{};
        if (!ReadFile(file,saved.data(),AUDIO_SECTOR_SIZE,&n,nullptr) || n!=AUDIO_SECTOR_SIZE)
            throw std::runtime_error("Cannot read verification scratch file");
        return saved==bytes;
    }
};

// Group by all 2,352 bytes, including the last byte. A hash is only a
// lookup accelerator. The 10 requested passes and 3 confirmations are separate.
struct Point {
    MultiPassResult r;
    struct Variant {unsigned id,hash;};
    std::vector<Variant> variants;
    struct Attempt {BYTE group=0; bool prepared=false; int c2=-1;};
    std::array<Attempt,13> reads{};
    int extra=0;
    BYTE primaryWinner=0;
    bool AudioOrC2Issue() const {return r.failures || r.different || r.c2Reads;}
    bool Suspect() const {return AudioOrC2Issue() || r.missingC2;}
    bool FollowUpAudioIssue() const {return r.confirmationFailed || r.confirmationDifferent;}
    const char* ConfirmationLabel() const {
        if (!extra) return "";
        if (r.confirmationConflict) return "conflicting";
        if (r.confirmationFailed) return "read failure";
        if (r.confirmationDifferent) return "warning";
        return r.confirmationLimited ? "limited" : "consistent";
    }
    void Record(int pass,const PCM& bytes,bool ok,int c2,bool fresh,Samples& store) {
        auto& a=reads[pass];
        a.prepared=fresh;
        if (!ok) return;
        a.c2=c2;
        const auto hash=unsigned(HashBytes(bytes.data(),bytes.size()));
        size_t index=0;
        for (;index<variants.size();++index)
            if (variants[index].hash==hash && store.Equal(variants[index].id,bytes)) break;
        if (index==variants.size()) variants.push_back({store.Add(bytes),hash});
        a.group=BYTE(index+1);
    }
    void Evaluate() {
        std::array<int,14> votes{};
        BYTE best=0;
        r.different=variants.size()>1;
        for (int i=0;i<r.totalPasses;++i) {
            const auto& a=reads[i];
            if (!a.group) {
                ++r.failures;
                if (a.prepared) ++r.independentFailures;
                continue;
            }
            if (a.c2>0) ++r.c2Reads;
            if (!a.prepared) continue;
            ++r.independent;
            ++votes[a.group];
            if (votes[a.group]>votes[best]) best=a.group;
        }
        r.passesMatched=votes[best];
        const bool majority=r.passesMatched>r.totalPasses/2;
        r.confirmedFailure=r.independentFailures>=2;
        if (majority) {
            primaryWinner=best;
            r.majorityHash=variants[best-1].hash;
        }
        r.allMatch=r.passesMatched==r.totalPasses;
        r.verdict=r.allMatch ? AudioVerdict::Identical :
            majority ? AudioVerdict::Majority :
            r.failures==r.totalPasses ? AudioVerdict::Unreadable :
            r.independent+r.failures<r.totalPasses ? AudioVerdict::Unconfirmed : AudioVerdict::Unresolved;
    }
    void Confirm(const std::array<int,3>& speeds) {
        std::set<int> known;
        bool prepared=true;
        int failures=0,positive=0;
        BYTE first=0;
        bool changed=false;
        std::array<int,14> votes{};
        for (int i=0;i<3;++i) {
            const auto& a=reads[r.totalPasses+i];
            if (speeds[i]>0) known.insert(speeds[i]);
            prepared &= a.prepared && speeds[i]>0;
            if (!a.group) r.confirmationFailed=true;
            else {
                if (!first) first=a.group;
                changed|=first!=a.group;
                r.confirmationDifferent|=changed || (primaryWinner && a.group!=primaryWinner);
            }
            if (a.prepared && !a.group) ++failures;
            if (a.prepared && a.group) ++votes[a.group];
            if (a.prepared && a.c2>0) ++positive;
        }
        r.confirmationLimited=!prepared || known.size()<2;
        r.confirmedFailure=r.independentFailures+failures>=2;
        // A repeatable different value, or three independent reads without
        // a winner, cannot validate the primary result. Keep both outcomes.
        const int highest=*(std::max_element)(votes.begin(),votes.end());
        r.confirmationConflict=highest>=2 ? primaryWinner && votes[primaryWinner]!=highest :
            (prepared && failures<2 && changed);
        if (r.confirmationLimited) return;
        for (int i=0;i<3;++i) for (int j=0;j<i;++j) {
            const auto& a=reads[r.totalPasses+i];
            const auto& b=reads[r.totalPasses+j];
            const bool c2Changed=a.c2>=0 && b.c2>=0 && (a.c2>0)!=(b.c2>0);
            if (speeds[i]!=speeds[j] && (a.group!=b.group || c2Changed))
                r.speedDependent=true;
        }
        r.recurring=(failures && r.confirmedFailure) || (positive>0 && r.c2Reads) ||
            positive>=2 || (changed && r.different);
    }
};

struct Scan {
    History history;
    MultiPassQ q;
    std::map<DWORD,Point> data;
    std::vector<unsigned char> visited;
    unsigned unprepared=0, missingC2=0, initial=0;
    bool speedLimited=false;
    std::ostringstream telemetry;
    bool c2=false;
    int bufferKB=0;
    MultiPassMode mode;
    int passes;
    Ranges ranges;
    Scan(MultiPassMode selected,int n,const Ranges& audio):mode(selected),passes(n),ranges(audio) {
        visited.resize(ranges.back().second+1);
        q.sites.resize(visited.size());
    }
};

template<class Drive,class Stop,class Progress>
bool Measure(Scan& scan,Drive& drive,const DiscInfo& disc,int scanSpeed,
             const std::vector<int>& supported,Stop stop,Progress progress) {
    auto sites=Plan(disc,scan.ranges,scan.mode);
    scan.initial=unsigned(sites.size());
    Samples store;
    auto readBlock=[&](DWORD start,DWORD count,BYTE* b){return drive.ReadSectorsAudioOnly(start,count,b);};
    const auto confirm=FollowUpSpeeds(scanSpeed,supported);
    const auto capacity=scan.bufferKB>0 ? std::uint64_t(scan.bufferKB)*1024/AUDIO_SECTOR_SIZE : 0;
    std::vector<DWORD> flagged;
    std::vector<int> primary(scan.passes);
    std::array<int,3> actual{};
    auto sweep=[&](int pass,int request,bool follow,bool expanded,unsigned previousGood,unsigned& good) {
        if (stop()) return false;
        drive.SetSpeed(request);
        HardwareSpeedEvidence speed;
        const size_t n=sites.size();
        unsigned failed=0;
        // A sequential sweep visits each address only once. For a repeat
        // use the previous tail plus this prefix, excluding failures and
        // the entire +/-75 read-ahead region. Otherwise evict explicitly.
        size_t preparedThrough=0;
        bool cleared=false;
        bool explicitEviction=false;
        for (size_t i=0;i<n;++i) {
            if (stop()) return false;
            const DWORD at=sites[i];
            bool fresh=!follow && (pass==0 ||
                (scan.bufferKB>0 && previousGood>capacity+151+failed));
            if (!fresh && scan.bufferKB>0) {
                explicitEviction=true;
                if (i>=preparedThrough) {
                    preparedThrough=i+1;
                    while (preparedThrough<n && preparedThrough-i<32 &&
                        sites[preparedThrough]==sites[preparedThrough-1]+1) ++preparedThrough;
                    cleared=DiscRot::EvictAudioCacheRange(at,sites[preparedThrough-1],
                        scan.ranges,scan.bufferKB,readBlock,stop);
                    if (!cleared && preparedThrough>i+1 && !stop()) {
                        preparedThrough=i+1;
                        cleared=DiscRot::EvictAudioCache(at,scan.ranges,scan.bufferKB,readBlock,stop);
                    }
                }
                fresh=cleared;
            }
            if (stop()) return false;
            if (!fresh) ++scan.unprepared;
            PCM bytes{};
            auto& point=scan.data.at(at);
            int c2=0;
            bool ok=scan.c2 && drive.ReadSectorWithC2(at,bytes.data(),nullptr,c2);
            if (!ok) {
                if (stop()) return false;
                if (scan.c2) {
                    ++scan.missingC2;
                    ++point.r.missingC2;
                }
                c2=-1;
                ok=drive.ReadSectorAudioOnly(at,bytes.data());
            }
            if (stop()) return false;
            if (ok) ++good;
            else ++failed;
            point.Record(follow ? scan.passes+pass : pass,bytes,ok,c2,fresh,store);
            if (follow) ++point.extra;
            if (i%512==0) CaptureScanSpeed(drive,speed);
            progress(int(i+1+pass*n),int(n*(follow ? 3 : scan.passes)));
        }
        // Auxiliary reads could have repopulated earlier addresses.
        // Use the rolling coverage proof only after a pure sequential pass.
        if (explicitEviction) good=0;
        if (stop()) return false;
        CaptureScanSpeed(drive,speed);
        const int x=speed.ActualSpeed();
        scan.telemetry<<(follow ? "Confirmation" : expanded ? "Expanded" : "Primary")
            <<" pass "<<pass+1<<" ("<<n<<" addresses), request "<<request
            <<"x, readback "<<(x ? std::to_string(x)+"x" : "unconfirmed")<<'\n';
        if (follow) actual[pass]=x;
        else {
            if (!x || (expanded && x!=primary[pass])) scan.speedLimited=true;
            if (!expanded) {
                primary[pass]=x;
                scan.history.speeds+=std::to_string(request)+"/"+std::to_string(x)+" ";
            }
        }
        return !stop();
    };
    bool expanded=false;
    DWORD radius=2;
    while (!sites.empty()) {
        for (DWORD at:sites) {
            auto& r=scan.data[at].r;
            scan.visited[at]=1;
            scan.q.sites[at]=MultiPassQ::Selected;
            ++scan.q.planned;
            r.lba=at;
            r.totalPasses=scan.passes;
            r.expanded=expanded;
        }
        unsigned previous=0;
        for (int pass=0;pass<scan.passes;++pass) {
            unsigned good=0;
            if (!sweep(pass,scanSpeed,false,expanded,previous,good)) return false;
            previous=good;
        }
        std::set<DWORD> next;
        for (DWORD at:sites) {
            auto& p=scan.data.at(at);
            p.Evaluate();
            if (p.Suspect()) {
                flagged.push_back(at);
                // Investigate missing C2 locally. A drive-wide command outage
                // alone must not turn a sampled scan into a full-disc sweep.
                if (scan.mode==MultiPassMode::Adaptive && (!expanded || p.AudioOrC2Issue()))
                    AddWindow(next,at,radius,scan.ranges);
            }
        }
        sites.clear();
        for (DWORD at:next) if (!scan.visited[at]) sites.push_back(at);
        // Extend long bursts in progressively wider windows to avoid
        // switching passes every two sectors across a damaged region.
        if (expanded) radius=(std::min)(32UL,radius*2);
        expanded=true;
    }
    if (flagged.empty()) return !stop();
    std::sort(flagged.begin(),flagged.end());
    sites=std::move(flagged);
    std::cout<<"\nConfirming "<<sites.size()<<" affected audio addresses in three additional passes...\n";
    for (int i=0;i<3;++i) {
        unsigned good=0;
        if (!sweep(i,confirm[i],true,false,0,good)) return false;
        scan.history.confirmation+=std::to_string(confirm[i])+"/"+std::to_string(actual[i])+" ";
    }
    for (DWORD at:sites) {
        auto& point=scan.data.at(at);
        point.Confirm(actual);
        if (point.r.confirmationLimited) scan.history.confirmation.clear();
    }
    return !stop();
}

struct Counts {
    unsigned total=0,identical=0,majority=0,unreadable=0,unresolved=0,limited=0;
    unsigned c2=0,missingC2=0,recurringC2=0,failures=0,disagree=0,q=0,missingQ=0,coincident=0;
    void Add(const Point& p,bool primary=false) {
        const auto& r=p.r;
        ++total;
        switch (primary ? r.verdict : r.FinalVerdict()) {
            case AudioVerdict::Identical: ++identical;break;
            case AudioVerdict::Majority: ++majority;break;
            case AudioVerdict::Unreadable: ++unreadable;break;
            case AudioVerdict::Unresolved: ++unresolved;break;
            case AudioVerdict::Unconfirmed: ++limited;break;
        }
        int positives=0, independent=0;
        bool failed=false;
        for (int i=0;i<r.totalPasses+p.extra;++i) {
            auto& a=p.reads[i];
            failed|=!a.group;
            if (a.c2>0) {++positives; if (a.prepared) ++independent;}
        }
        c2+=positives>0;
        missingC2+=r.missingC2>0;
        recurringC2+=independent>=2;
        failures+=failed;
        disagree+=r.different;
        missingQ+=bool(r.q&MultiPassQ::Missing);
        q+=bool(r.q&MultiPassQ::Original);
        coincident+=bool(r.q&MultiPassQ::Original) && (failed || positives || r.different || r.confirmationDifferent);
    }
    void Print(std::ostream& out,bool measured) const {
        out<<total<<" tested, "<<identical<<" identical, "<<majority<<" majority, "
           <<unresolved<<" unresolved, "<<unreadable<<" unreadable, "<<limited<<" unconfirmed"
           <<", C2 "<<(measured ? std::to_string(c2) : "n/a");
        if (missingC2) out<<", C2 incomplete "<<missingC2;
        out<<", Q affected "<<q<<", Q missing "<<missingQ<<'\n';
    }
};

inline const char* QState(unsigned q) {
    if (q&MultiPassQ::Missing) return q&MultiPassQ::Reread ? "missing then recovered" : "unavailable";
    if (!(q&MultiPassQ::Checked)) return "not checked";
    if (q&MultiPassQ::Unresolved) return "unresolved";
    if (q&MultiPassQ::Reread) return "recovered";
    if (q&MultiPassQ::Inferred) return "CRC reconstructable";
    if (q&MultiPassQ::Original) return "affected";
    return "passed initial checks";
}

inline void Publish(Scan& scan,const DiscInfo& disc,MultiPassSummary& result,
                    std::vector<MultiPassResult>& rows,std::ostream& out) {
    Counts total;
    std::array<Counts,3> zones{};
    std::map<int,Counts> tracks;
    auto& h=scan.history;
    auto& q=scan.q;
    unsigned confirmed=0,recurring=0,variation=0,limited=0,distinctProblems=0;
    unsigned additionalAudio=0,conflicts=0,unresolved=0;
    bool repeatedDisagreement=false;
    rows.reserve(scan.data.size());
    for (auto& [at,p]:scan.data) {
        auto& r=p.r;
        r.q=q.sites[at];
        total.Add(p,true);
        zones[Region(at,scan.ranges)].Add(p);
        tracks[TrackAt(disc,at)].Add(p);
        confirmed+=r.confirmedFailure;
        additionalAudio+=p.FollowUpAudioIssue();
        conflicts+=r.confirmationConflict;
        // A majority can win both votes while fresh reads disagree in
        // each set. Unprepared primary outliers cannot establish recurrence.
        repeatedDisagreement |= r.independent > r.passesMatched && r.confirmationDifferent &&
            !r.confirmationLimited;
        unresolved+=r.Unresolved();
        recurring+=r.recurring;
        variation+=r.speedDependent;
        limited+=r.confirmationLimited;
        distinctProblems+=p.Suspect();
        unsigned flags=Sampled;
        if (r.failures) flags|=Failure;
        if (r.c2Reads) flags|=C2;
        if (r.different) flags|=Different;
        if (r.recurring) flags|=Persistent;
        if (r.verdict==AudioVerdict::Unresolved || r.verdict==AudioVerdict::Unreadable) flags|=PrimaryUnresolved;
        if (r.Unresolved()) flags|=SampleFailure;
        if (r.confirmationFailed) flags|=ConfirmationFailure;
        if (r.confirmationDifferent) flags|=ConfirmationDifference;
        if (p.extra && !r.confirmationLimited) flags|=Confirmed;
        if ((r.q&MultiPassQ::Checked) && !(r.q&MultiPassQ::Missing)) {
            flags|=QChecked;
            if (r.q&MultiPassQ::Original) flags|=QError;
        }
        h.sites[at]=flags;
        rows.push_back(r);
    }
    result.complete=total.total>0 && total.total==q.planned;
    result.limited=scan.unprepared || scan.speedLimited || limited || !result.complete;
    result.confirmedFailures=confirmed;
    result.unresolved=unresolved;
    result.warnings=distinctProblems;
    result.advice = {};
    if (confirmed) result.advice = DiscAdvice::ReadFailures;
    else if (conflicts || repeatedDisagreement) result.advice = DiscAdvice::AudioDisagreement;
    else if (scan.c2 && total.recurringC2) result.advice = DiscAdvice::RepeatedC2;
    else if (total.failures || total.disagree || additionalAudio) result.advice = DiscAdvice::CheckAudio;
    else if (total.c2) result.advice = DiscAdvice::CheckC2;
    else if (q.unresolved || q.inferred) result.advice = DiscAdvice::CheckQ;
    else if (result.limited || scan.missingC2)
        result.advice = DiscAdvice::Test("Multi-pass verification had limited measurement confidence.",
            "Repeat verification on a different drive or at a stable read speed.");
    else if (!q.complete) result.advice = DiscAdvice::Test("Incomplete Q coverage.",
        "Run Subchannel Integrity Check (17).").For(DiscAdvice::Evidence::Coverage);
    else result.advice = DiscAdvice::Clean;
    result.advice.starts=q.starts;
    result.advice.incompleteQ=!q.complete;
    result.advice.timingWarning = q.unresolved || q.inferred || !q.starts.items.empty();
    result.advice.sampled = total.total<h.coverage;
    result.advice.audioConflict = conflicts || repeatedDisagreement;
    result.advice.detail = "Audio coverage " + std::to_string(total.total) + "/" + std::to_string(h.coverage) + " sectors.";
    result.advice.consistentAudio = result.complete && !result.limited && !result.unresolved &&
        total.identical == total.total && !total.failures && !additionalAudio;
    h.comparable=result.complete && !scan.speedLimited && !scan.unprepared && !scan.missingC2;
    out<<"\n=== Multi-Pass Verification | "<<Name(scan.mode)<<" | "<<scan.passes<<" passes ===\n"
       <<"Audio coverage: "<<total.total<<" / "<<h.coverage<<" sectors ("
       <<std::fixed<<std::setprecision(3)<<100.0*total.total/h.coverage<<"%), "
       <<scan.initial<<" initial, "<<total.total-scan.initial<<" additional\n"
       <<"Audio consistency: "<<(result.unresolved ? "UNRESOLVED" : total.limited ? "UNCONFIRMED" :
            additionalAudio ? "CONFIRMATION WARNINGS" :
            total.majority ? "MAJORITY WITH WARNINGS" : "CONSISTENT")
       <<(total.total<h.coverage ? " (sampled)" : " (full coverage)")<<'\n'
       <<"  Requested passes: identical "<<total.identical<<" | strict majority "<<total.majority
       <<" | unresolved "<<total.unresolved<<" | unreadable "<<total.unreadable
       <<" | unconfirmed "<<total.limited<<'\n'
       <<"  Addresses with failed attempts "<<total.failures<<" | confirmed read failures "<<confirmed
       <<" | differing primary audio "<<total.disagree<<'\n'
       <<"  Confirmation audio warnings "<<additionalAudio<<" | conflicting votes "<<conflicts
       <<" | total unresolved addresses "<<result.unresolved<<'\n'
       <<"  Confirmation addresses "<<distinctProblems<<" | recurring issues "<<recurring
       <<" | differing outcomes across speeds "<<variation<<" | limited "<<limited<<'\n'
       <<"C2 activity: "<<(!scan.c2 ? "NOT MEASURED" : total.c2 ? "OBSERVED" :
             scan.missingC2 ? "INCOMPLETE" : "NONE OBSERVED")<<" ("<<h.method<<")\n";
    if (scan.c2) out<<"  Positive sectors "<<total.c2<<" | repeated independent positives "
        <<total.recurringC2<<" | failed C2 commands "<<scan.missingC2
        <<" | addresses with missing C2 "<<total.missingC2<<'\n';
    out<<"Q integrity: "<<(!q.complete ? "INCOMPLETE" : q.unresolved ? "UNRESOLVED" :
            q.affected || q.missing ? "RECOVERABLE" : "CLEAN")<<" | "<<q.scanned-q.missing<<" / "<<q.planned<<" initial packets checked\n"
       <<"  Initially affected "<<q.affected<<" | CRC errors "<<q.crc<<" | missing raw reads "<<q.missing
       <<" | coincident audio/C2 issues "<<total.coincident<<'\n';
    if (q.complete || q.unresolved || q.reread || q.inferred)
        out<<"  Matching rereads "<<q.reread<<" | CRC reconstructable "<<q.inferred
           <<" | unresolved "<<q.unresolved<<'\n';
    out<<"Measurement confidence (audio): "<<(result.limited ? "LIMITED" : "HIGH")
       <<" | buffer "<<scan.bufferKB<<" KiB | unverified repeats "<<scan.unprepared<<'\n';
    if (scan.speedLimited) out<<"  Primary speed unavailable or unstable.\n";
    out<<"  Requested/reported speeds (x, 0=unknown or max request): "<<h.speeds<<'\n';
    if (distinctProblems) out<<"  Confirmation speeds: "<<(h.confirmation.empty() ? "unconfirmed" : h.confirmation)<<'\n';
    out<<"Read agreement cannot certify a bit-perfect rip. Q results are separate from audio.\n";
    out<<"Final audio results by track and region:\n";
    for (auto& [number,counts]:tracks) {out<<"  Track "<<number<<": ";counts.Print(out,scan.c2);}
    for (unsigned z=0;z<3;++z) {out<<"  "<<RegionName(z)<<": ";zones[z].Print(out,scan.c2);}
    int shown=0;
    for (const auto& [at,p]:scan.data) if (p.Suspect() || (p.r.q&(MultiPassQ::Original|MultiPassQ::Missing))) {
        out<<"  LBA "<<at<<" | primary "<<Label(p.r.verdict)<<" "<<p.r.passesMatched<<"/"<<p.r.totalPasses
           <<" | failures "<<p.r.failures<<" | C2 "<<(scan.c2 ? std::to_string(p.r.c2Reads) : "n/a")
           <<(p.r.missingC2 ? " (incomplete)" : "");
        if (p.extra) out<<" | confirmation "<<p.ConfirmationLabel();
        out<<" | final "<<Label(p.r.FinalVerdict())<<" | Q "<<QState(p.r.q)<<'\n';
        if (++shown>=10) break;
    }
}

inline bool SaveMap(const std::filesystem::path& path,const Scan& scan,const DiscInfo& disc,
                    const std::string& report) {
    std::ofstream out(path);
    out<<BuildInfo::Current().log<<report<<"\n"<<scan.telemetry.str()
       <<"\n# Attempt = audio group/C2 count, - unavailable, ! failed, ? freshness unconfirmed.\n"
       <<"LBA,Track,Region,Grid,PrimaryAudio,Matched,Independent,Primary,Confirmation,Recurring,SpeedVariation,ConfirmationAudio,Q,FinalAudio,MissingC2\n";
    for (const auto& [at,p]:scan.data) {
        const auto& r=p.r;
        out<<at<<','<<TrackAt(disc,at)<<','<<RegionName(Region(at,scan.ranges))<<','
           <<(r.expanded ? "expanded" : "primary")<<','<<Label(r.verdict)<<','
           <<r.passesMatched<<','<<r.independent<<',';
        for (int i=0;i<r.totalPasses+p.extra;++i) {
            const auto& a=p.reads[i];
            if (!a.prepared) out<<'?';
            if (a.group) out<<char('A'+a.group-1)<<'/'<<(a.c2<0 ? "-" : std::to_string(a.c2));
            else out<<'!';
            out<<(i==r.totalPasses-1 ? ',' : ' ');
        }
        if (!p.extra) out<<",,";
        else if (r.confirmationLimited) out<<",limited,limited";
        else out<<','<<r.recurring<<','<<r.speedDependent;
        out<<','<<p.ConfirmationLabel()<<','<<QState(r.q)<<','<<Label(r.FinalVerdict())
           <<','<<(scan.c2 ? std::to_string(r.missingC2) : "n/a")<<'\n';
    }
    out.close();
    return bool(out);
}
} // namespace MultiPass
