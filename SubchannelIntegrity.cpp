#define NOMINMAX
#include "OpticalDrive.h"
#include "BuildInfo.h"
#include "DiagnosticAssessment.h"
#include "FileUtils.h"
#include "InterruptHandler.h"
#include "QRecoveryRead.h"
#include "QRecoverySpeed.h"
#include "SubchannelBurnCheck.h"
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>

namespace {
using namespace CopyQRecovery;
using Q = PregapCrc::Packet;
namespace fs = std::filesystem;

bool Stopped() { return g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey(); }

class ScanLog {
    fs::path path;
public:
    std::ofstream file;
    explicit ScanLog(bool burn) {
        std::error_code ec;
        const auto dir = fs::path(GetWorkingDirectory()) / L"SubchannelLogs";
        fs::create_directories(dir, ec);
        if (ec) return;
        SYSTEMTIME now{};
        GetLocalTime(&now);
        char stamp[40]{};
        std::snprintf(stamp, sizeof stamp, "%04d-%02d-%02d_%02d-%02d-%02d-%03d",
            now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
        for (int n = 0; n < 100; ++n) {
            path = dir / (std::string(burn ? "SubchannelBurn_" : "Subchannel_") + stamp + (n ? "_" + std::to_string(n) : "") + ".log");
            const auto handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE) {
                if (GetLastError() == ERROR_FILE_EXISTS) continue;
                return;
            }
            CloseHandle(handle);
            file.open(path, std::ios::app);
            file << (burn ? "# OptiScan raw P-W burn check" : "# OptiScan raw Q integrity scan") << " | local time " << stamp << '\n';
            file << BuildInfo::Current().log;
            break;
        }
    }
    bool Finish() {
        file.close();
        if (!file) Console::Warning("Could not save the complete subchannel diagnostic log.\n");
        else {
            const auto u8 = path.u8string();
            std::cout << "Subchannel log: " << std::string(u8.begin(), u8.end()) << '\n';
        }
        return bool(file);
    }
};

void LogPacket(std::ostream& log, DWORD at, const char* label, const std::optional<Q>& packet) {
    log << "LBA " << at << ' ' << label;
    if (!packet) {
        log << " | raw read failed\n";
        return;
    }
    const auto& q = *packet;
    log << " Q=" << std::hex << std::setfill('0');
    for (BYTE b : q) log << std::setw(2) << unsigned(b);
    log << " stored=" << std::setw(4) << ((q[10] << 8) | q[11])
        << " calculated=" << std::setw(4) << (SubchannelCRC16(q.data(),10) ^ 0xffff)
        << std::dec << std::setfill(' ') << (BurnFidelity::Valid(q) ? " CRC valid" : " CRC mismatch") << '\n';
}

DWORD Edge(const TrackInfo& t) { return t.qIndexes ? t.qIndexes->index00LBA : t.pregapLBA; }
DWORD Start(const TrackInfo& t) {
    return t.qIndexes ? t.qIndexes->index01LBA : t.index01LBA ? t.index01LBA : t.startLBA;
}

bool NearBoundary(const TrackInfo& t, DWORD at) {
    auto within = [&](DWORD boundary) { return std::max(at,boundary) - std::min(at,boundary) < 75; };
    return within(Edge(t)) || within(Start(t)) || within(t.endLBA);
}

enum Issue : unsigned {
    ReadFailed=1, BadCrc=2, Unstable=4, Invalid=8, Track=16, Absolute=32,
    Elapsed=64, Countdown=128, Index=256, Boundary=512
};
constexpr std::pair<unsigned, const char*> labels[] = {
    {ReadFailed,"Raw read failures"}, {BadCrc,"CRC errors"}, {Unstable,"Boundary read disagreements"},
    {Invalid,"Invalid Q format or control"}, {Track,"Track mismatches"}, {Absolute,"Absolute time errors"},
    {Elapsed,"Elapsed time errors"}, {Countdown,"Pregap countdown errors"},
    {Index,"Index progression errors"}, {Boundary,"Track boundary errors"}
};

int Frames(const BYTE* p) {
    for (int i=0;i<3;++i) if (p[i]>0x99 || (p[i]&15)>9) return -1;
    if (p[1]>=0x60 || p[2]>=0x75) return -1;
    return BcdToBin(p[0])*4500 + BcdToBin(p[1])*75 + BcdToBin(p[2]);
}

// A TOC extent can contain the tail of the previous track when a
// confirmed Q boundary falls after the TOC start.
size_t PhysicalTrack(const DiscInfo& layout, size_t extent, DWORD at) {
    const auto& t=layout.tracks[extent];
    if (at<Edge(t) && extent && layout.tracks[extent-1].session==t.session &&
        layout.tracks[extent-1].isAudio) return extent-1;
    return extent;
}

// Checks that require only this packet and its requested address. The data
// control bit is invalid on audio tracks for metadata as well as positions.
unsigned PacketFaults(DWORD at, const Q& q) {
    if (!BurnFidelity::Valid(q)) return BadCrc;
    if ((q[0]&15)!=1) {
        if ((q[0]&0x40) || !PregapCrc::DecodeQMetadata(q)) return Invalid;
        return q[9]==BinToBcd(BYTE(at%75)) ? 0u : Absolute;
    }
    unsigned faults=0;
    if (q[6] || (q[0]&0x40)) faults|=Invalid;
    if (Frames(q.data()+7)!=int(at)+150) faults|=Absolute;
    if (q[2]>0x99 || (q[2]&15)>9) faults|=Index|Invalid;
    return faults;
}

// Walk positions in physical order. Never move the TOC or rediscover
// a pregap. Metadata has an absolute frame but no running track clock.
struct Timeline {
    const TrackInfo* owner = nullptr;
    int previousIndex = 0;
    std::optional<int> convention;

    unsigned Inspect(const DiscInfo& layout, size_t extent, DWORD at, const Q& q) {
        unsigned faults=PacketFaults(at,q);
        if ((faults&BadCrc) || (q[0]&15)!=1) return faults;
        const auto* t = &layout.tracks[extent];
        if (owner != t) {
            owner=t;
            previousIndex=0;
            convention.reset();
        }
        if (q[1]!=BinToBcd(BYTE(t->trackNumber))) faults |= Track | Boundary;
        if (faults) return faults;
        const DWORD start=Start(*t);
        const int relative=Frames(q.data()+3);
        if (at < Edge(*t) || (at < start) != (q[2]==0) || (at==start && q[2]!=1))
            return Boundary;
        if (at < start) {
            const int delta=int(start-at)-relative;
            if (relative<0 || (delta!=0 && delta!=1) || (convention && *convention!=delta))
                faults |= Countdown;
            else convention=delta;
        } else {
            if (relative != int(at-start)) faults |= Elapsed;
            if (q[2]<previousIndex) faults |= Index;
            previousIndex=q[2];
        }
        return faults;
    }
};

struct Reading {
    DWORD at;
    size_t owner;
    unsigned faults;
    BYTE minIndex=1, maxIndex=0x99;
    std::optional<int> convention{};
    bool displaced=false, accepted=false;
};

// Look for a running Q clock in adjacent first reads before recovery can
// replace them. Never move a raw sector or give a neighboring packet a vote.
void FindDisplacements(const DiscInfo& layout, std::vector<Reading>& readings,
    const std::vector<ScanSector>& samples, SubchannelBurnCheck::Check& check) {
    auto& result=check.result;
    // Use the same four-frame neighborhood as the drive's pregap decoder.
    auto offset=[&](size_t i) {
        const auto& r=readings[i];
        // A repeat disagreement belongs to the retry decision. Track and
        // boundary faults may simply reflect the original packet's address.
        if (samples[i].omitted || !(r.faults&Absolute)) return 0;
        const Q& q=samples[i].packet;
        // MCN/ISRC carry just the frame within a second. They may agree
        // with a nearby shift, but cannot establish it by themselves.
        const int delta=(q[0]&15)==1 ? Frames(q.data()+7)-150-int(r.at)
            : (BcdToBin(q[9])+75+37-int(r.at%75))%75-37;
        if (delta < -4 || delta > 4 || int(r.at)+delta<0) return 0;
        return delta;
    };
    // Validate the original packet against the track at its reported LBA.
    // Follow only contiguous audio extents in the same session, then apply
    // the same confirmed Q boundaries used for the requested address.
    auto adjacent=[&](size_t left) {
        if (left+1>=layout.tracks.size()) return false;
        const auto& a=layout.tracks[left];
        const auto& b=layout.tracks[left+1];
        return a.isAudio && b.isAudio && a.session==b.session && a.endLBA+1==b.pregapLBA;
    };
    auto ownerAt=[&](size_t extent,DWORD at)->std::optional<size_t> {
        while (at<layout.tracks[extent].pregapLBA) {
            if (!extent || !adjacent(extent-1)) return {};
            --extent;
        }
        while (at>layout.tracks[extent].endLBA) {
            if (!adjacent(extent)) return {};
            ++extent;
        }
        const size_t owner=PhysicalTrack(layout,extent,at);
        if (at<Edge(layout.tracks[owner]) || (owner!=extent && !adjacent(owner))) return {};
        return owner;
    };
    for (size_t begin=0;begin<readings.size();) {
        const int delta=offset(begin);
        if (!delta) { ++begin; continue; }
        Timeline shifted;
        int positions=0, matches=0;
        size_t end=begin;
        for (;end<readings.size();++end) {
            const auto& r=readings[end];
            if (layout.tracks[r.owner].session!=layout.tracks[readings[begin].owner].session ||
                r.at!=readings[begin].at+(end-begin) ||
                offset(end)!=delta) break;
            const auto& q=samples[end].packet;
            const DWORD reported=DWORD(int(r.at)+delta);
            const auto owner=ownerAt(r.owner,reported);
            if (!owner || shifted.Inspect(layout,*owner,reported,q)) break;
            if ((q[0]&15)==1) ++positions;
            if (result.referenceLoaded && BurnFidelity::Extract(check.reference[reported])==q)
                ++matches;
        }
        if (positions>=3) {
            result.displacements.push_back({readings[begin].at,readings[end-1].at,delta,matches});
            result.displacedQ+=int(end-begin);
            for (size_t i=begin;i<end;++i) readings[i].displaced=true;
        }
        begin=end==begin ? begin+1 : end;
    }
}

// Keep the longest nondecreasing sequence. A single high track or index
// must not become the baseline for every later sector.
struct OrderedPositions {
    std::vector<size_t> tails, predecessor;
    explicit OrderedPositions(size_t size) : predecessor(size) {}
    void Add(size_t i, const auto& key) {
        auto next=std::upper_bound(tails.begin(),tails.end(),key(i),
            [&](auto value,size_t slot){return value<key(slot);});
        predecessor[i]=next==tails.begin() ? predecessor.size() : *(next-1);
        if (next==tails.end()) tails.push_back(i);
        else *next=i;
    }
    size_t Last() const { return tails.empty() ? predecessor.size() : tails.back(); }
};

// A discarded packet is a retry target, never a vote for a nearby CRC.
void SetIndexBounds(const DiscInfo& layout,std::vector<Reading>& readings,
    std::vector<ScanSector>& samples,std::ostream* log, bool voteCountdown) {
    OrderedPositions order(samples.size());
    auto index=[&](size_t i){return samples[i].packet[2];};
    for (size_t begin=0;begin<readings.size();) {
        const auto track=readings[begin].owner;
        const auto start=Start(layout.tracks[track]);
        order.tails.clear();
        size_t end=begin;
        int votes[2]{};
        for (;end<readings.size() && readings[end].owner==track;++end) {
            const auto& sample=samples[end];
            const auto& r=readings[end];
            if (sample.omitted || r.faults || (sample.packet[0]&15)!=1) continue;
            if (r.at<start) {
                // Inspect has already restricted the delta to zero or one.
                ++votes[int(start-r.at)-Frames(sample.packet.data()+3)];
                continue;
            }
            order.Add(end,index);
        }
        std::optional<int> convention;
        if (votes[0]!=votes[1]) convention=votes[1]>votes[0] ? 1 : 0;
        size_t anchor=order.Last();
        BYTE high=0x99;
        for (size_t i=end;i>begin;) {
            --i;
            auto& r=readings[i];
            r.maxIndex=high;
            if (r.at<start) {
                r.convention=convention;
                if (voteCountdown && !r.faults && !samples[i].omitted && (samples[i].packet[0]&15)==1 &&
                    (!convention || int(start-r.at)-Frames(samples[i].packet.data()+3)!=*convention)) {
                    r.faults=Countdown;
                    samples[i].retry=true;
                    if (log) {
                        LogPacket(*log,r.at,"original",samples[i].packet);
                        *log<<"LBA "<<r.at<<" initial | Pregap countdown errors\n";
                    }
                }
                continue;
            }
            if (i==anchor) {
                high=index(i);
                anchor=order.predecessor[i];
            } else if (!samples[i].omitted && !r.faults && (samples[i].packet[0]&15)==1) {
                r.faults=Index;
                samples[i].retry=true;
                if (log) {
                    LogPacket(*log,r.at,"original",samples[i].packet);
                    *log<<"LBA "<<r.at<<" initial | Index progression errors\n";
                }
            }
        }
        BYTE low=1;
        for (size_t i=begin;i<end;++i) {
            auto& r=readings[i];
            r.minIndex=low;
            if (!samples[i].omitted && !r.faults && r.at>=start && (samples[i].packet[0]&15)==1)
                low=index(i);
        }
        begin=end;
    }
}

// An elapsed position gives an independent INDEX 01 estimate (LBA - elapsed).
// A lone outlier cannot move the start, and a tie cannot establish one.
std::optional<DWORD> ProgramStart(std::vector<DWORD>& votes) {
    if (votes.empty()) return {};
    const auto middle=votes.begin()+votes.size()/2;
    std::nth_element(votes.begin(),middle,votes.end());
    if (std::count(votes.begin(),votes.end(),*middle)<=int(votes.size()/2)) return {};
    return *middle;
}

// The SUB covers LBA 0 through lead-out, even for a quick scan. Derive its
// clocks before comparing them to the inserted disc. The disc can identify
// a track with no source clock, but cannot supply that missing clock.
void InspectSourceQ(const DiscInfo& layout,SubchannelBurnCheck::Check& check) {
    using SourceQ=SubchannelBurnCheck::Check::SourceQ;
    const DWORD count=DWORD(check.reference.size());
    std::vector<ScanSector> samples(count);
    std::vector<Reading> readings;
    readings.reserve(count);
    std::array<std::vector<DWORD>,100> votes;
    for (DWORD at=0;at<count;++at) {
        auto& q=samples[at].packet;
        q=BurnFidelity::Extract(check.reference[at]);
        auto& r=readings.emplace_back(Reading{at,0,PacketFaults(at,q)});
        if (r.faults || (q[0]&15)!=1) continue;
        const int elapsed=Frames(q.data()+3);
        if (!q[1] || q[1]>0x99 || (q[1]&15)>9 || elapsed<0 || (q[2] && elapsed>int(at))) {
            r.faults=Invalid;
            continue;
        }
        r.owner=BcdToBin(q[1]);
        if (q[2]) votes[r.owner].push_back(at-DWORD(elapsed));
    }
    DiscInfo source;
    source.tracks.resize(votes.size()); // Indexed by the packet's track number.
    std::array<bool,100> known{};
    for (size_t n=1;n<votes.size();++n) {
        const auto start=ProgramStart(votes[n]);
        if (!start) continue;
        auto& t=source.tracks[n];
        t.trackNumber=int(n);
        t.startLBA=*start;
        known[n]=true;
    }
    {
        OrderedPositions order(count);
        for (auto& r:readings) {
            if (!r.owner) continue;
            if (!known[r.owner]) {
                samples[r.at].omitted=true; // No consistent elapsed clock.
                continue;
            }
            Timeline independent;
            r.faults=independent.Inspect(source,r.owner,r.at,samples[r.at].packet);
            if (!r.faults) order.Add(r.at,[&](size_t i){return readings[i].owner;});
        }
        size_t anchor=order.Last();
        for (auto it=readings.rbegin();it!=readings.rend();++it) {
            if (it->at==anchor) anchor=order.predecessor[anchor];
            else if (it->owner && !it->faults && !samples[it->at].omitted) it->faults=Track;
        }
    }
    // Carry the preceding owner across metadata and damaged packets so
    // they cannot split the countdown votes or the index-order check.
    size_t previous=0;
    for (auto& r:readings) {
        if (!r.owner || r.faults || samples[r.at].omitted) r.owner=previous;
        else previous=r.owner;
    }
    SetIndexBounds(source,readings,samples,nullptr,true);
    std::array<unsigned,100> positions{};
    for (const auto& r:readings) {
        const auto& q=samples[r.at].packet;
        if (!r.faults && !samples[r.at].omitted && (q[0]&15)==1 && q[2]) ++positions[r.owner];
    }
    std::array<bool,100> timed{};
    for (size_t n=1;n<known.size();++n) {
        if (!known[n]) continue;
        const auto start=Start(source.tracks[n]);
        // Only an actual one-sector program can be anchored by one position.
        const bool single=start+1==count || (n<99 && known[n+1] && Start(source.tracks[n+1])==start+1);
        timed[n]=positions[n]>=(single ? 1u : 2u);
    }
    for (const auto& t:layout.tracks) {
        if (timed[t.trackNumber]) continue;
        ++check.result.sourceTracksMissingPositions;
        check.log<<"Source track "<<t.trackNumber<<" has insufficient program Q positions.\n";
    }
    check.sourceQuality.resize(count,SourceQ::Valid);
    size_t extent=0;
    for (const auto& r:readings) {
        while (r.at>layout.tracks[extent].endLBA) ++extent;
        if (r.faults&BadCrc) {
            check.sourceQuality[r.at]=SourceQ::BadCrc;
            ++check.result.sourceCrcErrors;
        } else if (r.faults) {
            check.sourceQuality[r.at]=SourceQ::BadLayout;
            ++check.result.sourceLayoutErrors;
        } else {
            const auto& q=samples[r.at].packet;
            const auto track=(q[0]&15)==1 ? BcdToBin(q[1]) :
                layout.tracks[PhysicalTrack(layout,extent,r.at)].trackNumber;
            if (!timed[track]) check.sourceQuality[r.at]=SourceQ::NoTiming;
        }
    }
}

struct Measurements {
    unsigned positions=0, metadata=0, affected=0, peak=0, streak=0, timing=0;
    DWORD peakStart=0;
    unsigned counts[std::size(labels)]{};
    void Count(unsigned flags, DWORD at) {
        for (size_t i=0;i<std::size(labels);++i) if (flags & labels[i].first) ++counts[i];
        if (!flags) { streak=0; return; }
        ++affected;
        if (flags & (Invalid|Track|Absolute|Elapsed|Countdown|Index|Boundary)) ++timing;
        if (++streak>peak) { peak=streak; peakStart=at+1-peak; }
    }
};

void Describe(std::ostream& out, unsigned flags) {
    for (const auto& [flag,name] : labels) if (flags & flag) out << " | " << name;
}

bool Controls(ScsiDrive& drive, const DiscInfo& disc, std::ostream& log) {
    std::ostringstream out;
    out << "\n=== Q Control Field (pre-emphasis / channel mode) ===\n";
    unsigned unconfirmed=0, mismatches=0, fourChannel=0;
    for (const auto& t : disc.tracks) {
        if (!t.isAudio || t.startLBA>t.endLBA) continue;
        const DWORD mid=t.startLBA+(t.endLBA-t.startLBA)/2;
        int votes[16]{}, total=0, best=0;
        for (DWORD n=0;n<5 && n<=t.endLBA-mid;++n) {
            if (Stopped()) return false;
            int ctrl=0;
            if (drive.ReadSectorQControl(mid+n,ctrl) && ctrl>=0 && ctrl<16) {
                ++total;
                ++votes[ctrl];
                if (votes[ctrl]>votes[best]) best=ctrl;
            }
        }
        out << "  Track " << t.trackNumber << ": ";
        if (total<2 || votes[best]*2<=total) {
            ++unconfirmed;
            out << "control field unconfirmed (insufficient agreement)\n";
            continue;
        }
        const bool pre=(best&1)!=0;
        out << "pre-emphasis=" << (pre ? "YES" : "no");
        if (pre!=t.hasPreemphasis) {
            ++mismatches;
            out << " [!] TOC says " << (t.hasPreemphasis ? "YES" : "no");
        }
        if (best&8) { ++fourChannel; out << ", 4-channel audio"; }
        if (best&4) out << ", DATA flag set (unexpected for an audio track)";
        out << ", copy " << ((best&2) ? "permitted" : "prohibited") << '\n';
    }
    if (mismatches) out << "[WARN] Pre-emphasis differs from the TOC on " << mismatches << " track(s).\n";
    else if (!unconfirmed) out << "In-track pre-emphasis flags match the TOC on all audio tracks.\n";
    if (unconfirmed) out << "Unconfirmed control fields: " << unconfirmed << " track(s).\n";
    if (fourChannel) out << "Four-channel audio: " << fourChannel << " track(s).\n";
    std::cout << out.str();
    log << out.str();
    return !Stopped();
}
} // namespace

bool OpticalDrive::VerifySubchannelIntegrity(const DiscInfo& disc, int& errorCount, int scanSpeed,
    bool* logSaveFailed) {
    return RunSubchannelScan(disc,errorCount,scanSpeed,nullptr,{},logSaveFailed);
}

bool OpticalDrive::VerifySubchannelBurnStatus(const DiscInfo& disc, SubchannelBurnResult& result,
    int scanSpeed, bool fullScan, const std::wstring& sourceSub, bool* logSaveFailed) {
    result={};
    result.fullScan=fullScan;
    int errors=0;
    return RunSubchannelScan(disc,errors,scanSpeed,&result,sourceSub,logSaveFailed);
}

bool OpticalDrive::RunSubchannelScan(const DiscInfo& disc, int& errorCount, int scanSpeed,
    SubchannelBurnResult* burn, const std::wstring& sourceSub, bool* logSaveFailed, MultiPassQ* mp) {
    using namespace CopyQRecovery;
    if (logSaveFailed) *logSaveFailed=false;
    errorCount=0;
    const DWORD total=CalculateTotalAudioSectors(disc);
    if (!total || total>449850) {
        Console::Warning("No usable audio sector range to verify.\n");
        return false;
    }
    // Ignore rip selection and pregap output preferences. Retain all TOC
    // entries so a data track or another session still bounds the analysis.
    DiscInfo layout;
    layout.tracks=disc.tracks;
    layout.includeSubchannel=true;
    layout.leadOutLBA=disc.leadOutLBA;
    layout.tocRepaired=disc.tocRepaired;
    layout.tocLBAsRecovered=disc.tocLBAsRecovered;
    layout.subchannelWarnings=disc.subchannelWarnings;
    std::optional<DWORD> previousEnd;
    for (auto& t : layout.tracks) {
        if (!t.isAudio) continue;
        if (t.trackNumber==1) t.pregapLBA=0;
        if (t.endLBA<t.pregapLBA || t.endLBA>=449850 || t.trackNumber<1 || t.trackNumber>99 ||
            (previousEnd && t.pregapLBA<=*previousEnd)) {
            Console::Warning("Invalid audio sector range. Scan INCOMPLETE.\n");
            return false;
        }
        previousEnd=t.endLBA;
    }
    ScanLog log(burn!=nullptr);
    std::optional<SubchannelBurnCheck::Check> check;
    DWORD planned=total;
    if (burn) {
        check.emplace(*burn,log.file);
        std::cout<<"\n=== Verify Subchannel Burn Status ===\n";
        if (!check->Prepare(layout,sourceSub,total)) {
            std::cout<<burn->fidelity<<'\n';
            log.file<<burn->fidelity<<'\n';
            if (!log.Finish() && logSaveFailed) *logSaveFailed=true;
            return false;
        }
        if (burn->referenceLoaded) InspectSourceQ(layout,*check);
        m_drive.GetMediaProfile(burn->mediaProfile,burn->mediaTypeName);
        planned=0;
        for (const auto& t : layout.tracks) if (t.isAudio)
            for (DWORD at=t.pregapLBA;at<=t.endLBA;++at) if (check->Selected(t,at)) ++planned;
        burn->planned=int(planned);
        std::cout<<(burn->fullScan ? "Full scan" : "Quick scan")<<" of "<<planned<<" / "<<total
                 <<" audio sectors. "<<(burn->referenceLoaded ? "Comparing original P-W and validated Q separately against the SUB."
                     : "No source SUB selected. Checking subchannel content and integrity only.")<<'\n';
        log.file<<"Planned raw P-W reads: "<<planned<<'\n';
    } else if (mp) {
        planned=mp->planned;
        if (!planned || !previousEnd || mp->sites.size()<=*previousEnd) return false;
        std::cout<<"\nChecking raw Q at "<<planned<<" multi-pass addresses...\n";
        log.file<<"Multi-pass verification, selected addresses: "<<planned<<'\n';
    } else {
        std::cout << "\n=== Subchannel Integrity Verification ===\n"
            << "Reading raw P-W for every audio sector. No image files will be changed.\n";
    }
    log.file << "Expected audio sectors: " << total << " | Requested speed: " << scanSpeed << "x (0=max)\n";
    ScopedDriveSpeed restore(m_drive,scanSpeed);
    std::vector<ScanSector> samples;
    std::vector<Reading> readings;
    samples.reserve(total);
    readings.reserve(total);
    Measurements raw;
    Timeline first;
    ProgressIndicator progress(40);
    const std::string scanLabel=burn ? "  Initial P-W read" : "  Subchannel";
    progress.SetLabel(scanLabel);
    progress.Start();
    const auto began=std::chrono::steady_clock::now();
    auto lastUpdate=began;
    constexpr unsigned abortLimit=200;
    bool aborted=false;
    DWORD scanned=0, missingRun=0;
    for (size_t i=0;i<layout.tracks.size() && !aborted && !Stopped();++i) {
        const auto& t=layout.tracks[i];
        if (!t.isAudio) continue;
        if (!readings.empty() && readings.back().at+1!=t.pregapLBA) raw.streak=0;
        for (DWORD at=t.pregapLBA;at<=t.endLBA && !Stopped();++at) {
            const auto owner=PhysicalTrack(layout,i,at);
            auto& sample=samples.emplace_back();
            if ((check && !check->Selected(t,at)) ||
                (mp && !(mp->sites[at]&MultiPassQ::Selected))) {
                sample.omitted=true;
                readings.push_back({at,owner,0});
                raw.streak=0;
                continue;
            }
            ++scanned;
            const Target target{at,t.pregapLBA,t.endLBA,true};
            bool repeated=false;
            BurnFidelity::PW rawPW{};
            const auto packet=check ? check->Read(m_drive,at,at>=Edge(t) && at<Start(t),rawPW)
                                    : ReadRaw(m_drive,target,0);
            unsigned faults=ReadFailed;
            if (packet) {
                sample.packet=*packet;
                // A disputed first read cannot set the countdown convention
                // or advance the index used to judge the following sector.
                auto candidate=first;
                candidate.previousIndex=0; // SetIndexBounds checks order with both neighbors available.
                if (check) candidate.convention.reset(); // Vote across the gap before choosing its clock.
                faults=candidate.Inspect(layout,owner,at,*packet);
                // Agree on the complete packet, never just a track/index
                // pair. An unstable boundary needs a fresh pair on retry.
                if (check) {
                    check->Repeat(m_drive,at,rawPW,NearBoundary(t,at),!faults,repeated,sample.boundaryRead);
                } else if (!faults && NearBoundary(t,at) && !Stopped()) {
                    sample.boundaryRead=ReadRaw(m_drive,target,0);
                    repeated=true;
                }
                if (repeated && sample.boundaryRead!=packet) faults|=Unstable;
                if (!faults) first=candidate;
                sample.retry=(faults&Unstable) || (faults && !(faults&BadCrc));
            }
            if (faults) {
                LogPacket(log.file,at,"original",packet);
                if (faults&Unstable) LogPacket(log.file,at,check ? "P-W repeat" : "boundary repeat",sample.boundaryRead);
                log.file << "LBA " << at << " initial";
                Describe(log.file,faults);
                log.file << '\n';
            }
            if (mp || burn) {
                missingRun=packet ? 0 : missingRun+1;
                if (missingRun>=abortLimit) aborted=true;
            }
            raw.Count(faults,at);
            readings.push_back({at,owner,faults});
            const auto now=std::chrono::steady_clock::now();
            if (now-lastUpdate>=std::chrono::milliseconds(500)) {
                const double elapsed=std::chrono::duration<double>(now-began).count();
                char label[64]{};
                std::snprintf(label,sizeof label,"%s [%.1fx]",scanLabel.c_str(),scanned/(75.0*elapsed));
                progress.SetLabel(label);
                lastUpdate=now;
            }
            progress.Update(int(scanned),int(planned));
            // Menu 18 keeps readable anomalies for Q recovery. Only a run
            // of failed or empty P-W requests stops its acquisition.
            if (aborted || (!burn && raw.streak>=abortLimit)) { aborted=true; break; }
        }
    }
    const bool readFinished=Diagnostics::IntegrityComplete(aborted,Stopped(),scanned,planned);
    progress.Finish(readFinished,-1,burn ? (readFinished ? "Initial P-W read complete" : "Initial P-W read stopped") : nullptr);
    const double seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-began).count();
    WORD readSpeed=0, writeSpeed=0;
    const bool speedKnown=!Stopped() && m_drive.GetActualSpeed(readSpeed,writeSpeed) && readSpeed && readSpeed!=CD_SPEED_MAX;
    bool complete=Diagnostics::IntegrityComplete(aborted,Stopped(),scanned,planned);
    if (complete || check) SetIndexBounds(layout,readings,samples,&log.file,check.has_value());
    if (check) FindDisplacements(layout,readings,samples,*check);
    // Include the index outliers in original totals and burst lengths.
    raw={};
    std::vector<unsigned> plannedPositions(layout.tracks.size()), positions(layout.tracks.size());
    for (size_t i=0;i<samples.size();++i) {
        const auto& r=readings[i];
        if (samples[i].omitted || (i && readings[i-1].at+1!=r.at)) raw.streak=0;
        if (samples[i].omitted) continue;
        raw.Count(r.faults,r.at);
        if (mp) {
            auto& mark=mp->sites[r.at];
            // Compare initial packets only. A later successful reread is
            // useful evidence, but cannot supply the missing original.
            if (r.faults&ReadFailed) mark|=MultiPassQ::Missing;
            else {
                mark|=MultiPassQ::Checked;
                if (r.faults) mark|=MultiPassQ::Original;
            }
        }
        if (r.at>=Start(layout.tracks[r.owner])) ++plannedPositions[r.owner];
        if (!r.faults) {
            if ((samples[i].packet[0]&15)==1) ++raw.positions;
            else ++raw.metadata;
        }
    }
    errorCount=int(raw.affected);
    if (check && complete && raw.affected) {
        check->WriteComparison(std::cout);
        std::cout<<"Q recovery in progress. Checking "<<raw.affected<<" sectors in up to "<<PassCount<<" passes.\n"
                 <<"Two matching rereads are required to replace a Q packet. Stopping leaves a partial result.\n";
    }
    Report recovery;
    PassSpeeds speeds(m_drive,scanSpeed);
    ProgressIndicator retryProgress(22);
    unsigned currentPass=0;
    int passReads=0, passTotal=0;
    auto retry=[&](const Target& t,unsigned pass)->std::optional<Q> {
        const bool newPass=check && currentPass!=pass+1;
        if (newPass && currentPass) std::cout<<'\n'; // End the progress strip before the next log line.
        const auto speed=speeds.Begin(pass,Stopped);
        if (newPass) {
            currentPass=pass+1;
            // In a scan, each pass visits every remaining target once. A
            // saved pair removes that target from all subsequent passes.
            passTotal=int(raw.affected)-int(recovery.recovered.size());
            passReads=0;
            std::cout<<"Q recovery pass "<<currentPass<<" | Sectors to reread: "<<passTotal<<'\n';
            if (!speed.empty()) std::cout<<"  Drive speed: "<<speed<<'\n';
            retryProgress.SetStepMode();
            retryProgress.SetLabel("  Q recovery pass "+std::to_string(currentPass));
            retryProgress.Start();
            retryProgress.Update(0,passTotal);
        } else if (!speed.empty()) {
            std::cout << "Raw Q recovery pass " << pass+1 << " | " << speed << '\n';
        }
        if (!speed.empty()) log.file<<"Pass "<<pass+1<<" | "<<speed<<'\n';
        if (Stopped()) return {};
        const auto packet=check ? check->Retry(m_drive,t,pass) : ReadRaw(m_drive,t,pass);
        if (check) {
            retryProgress.Update(++passReads,passTotal);
            if (passReads==passTotal && !Stopped()) ++burn->recoveryPasses;
        }
        log.file << "Pass " << pass+1 << " | ";
        LogPacket(log.file,t.lba,"reread",packet);
        return packet;
    };
    auto leadOut=[&]()->std::optional<DWORD> {
        if (Stopped()) return {};
        const auto value=ReadDiscEnd(m_drive,layout.tracks.back().trackNumber);
        log.file << "Fresh lead-out: " << (value ? std::to_string(*value) : "unconfirmed")
                 << " | TOC: " << layout.leadOutLBA << '\n';
        return value;
    };
    auto accept=[&](size_t slot,const Q& q) {
        const auto& r=readings[slot];
        Timeline context;
        context.owner=&layout.tracks[r.owner];
        context.previousIndex=r.minIndex;
        context.convention=r.convention;
        unsigned faults=context.Inspect(layout,r.owner,r.at,q);
        if ((q[0]&15)==1 && q[2]>r.maxIndex) faults|=Index;
        if (faults) {
            log.file<<"LBA "<<r.at<<" rejected matching rereads";
            Describe(log.file,faults);
            log.file<<'\n';
        }
        return !faults;
    };
    Status recoveryStatus=Status::Complete;
    if (complete) {
        recoveryStatus=CheckScan(layout,samples,recovery,retry,Stopped,leadOut,accept);
        complete=recoveryStatus==Status::Complete;
    }
    if (currentPass) std::cout<<'\n';
    const bool recoveryFinished=complete;

    unsigned reread=0, single=0, multi=0, unresolved=0, stillMissing=0;
    Measurements after;
    Timeline finalClock;
    if (complete || check) {
        // An interrupted CheckScan may have saved pairs on different
        // passes, in pass order. Only those committed repairs and clean
        // originals qualify for the same final timeline check as a full scan.
        if (!recoveryFinished) std::sort(recovery.recovered.begin(),recovery.recovered.end());
        auto listed=[](const auto& list,DWORD at) { return std::binary_search(list.begin(),list.end(),at); };
        for (size_t i=0;i<samples.size();++i) {
            if (complete && Stopped()) {
                complete=false;
                if (!check) break;
            }
            if (samples[i].omitted) continue;
            auto& reading=readings[i];
            const auto at=reading.at;
            const auto extent=reading.owner;
            const auto initialFaults=reading.faults;
            if (!recoveryFinished && initialFaults && !listed(recovery.recovered,at)) continue;
            const auto& q=samples[i].packet;
            const bool failed=listed(recovery.unresolved,at);
            auto candidate=finalClock;
            const unsigned faults=failed ? initialFaults : candidate.Inspect(layout,extent,at,q);
            if (!faults) {
                finalClock=candidate;
                const auto& t=layout.tracks[extent];
                reading.accepted=true;
                if ((q[0]&15)==1 && at>=Start(t) && (!check || !listed(recovery.crcOnly,at)))
                    ++positions[extent];
            }
            after.Count(faults,at);
            if (!initialFaults && !faults) continue;
            if (mp) mp->sites[at]|=faults ? MultiPassQ::Unresolved :
                listed(recovery.crcOnly,at) ? MultiPassQ::Inferred : MultiPassQ::Reread;
            log.file << "LBA " << at << " result: ";
            if (faults) {
                ++unresolved;
                if (initialFaults&ReadFailed) ++stillMissing;
                log.file << "unresolved";
                Describe(log.file,faults);
                if (listed(recovery.vetoed,at)) log.file << " | contradictory or insufficient evidence";
            } else if (listed(recovery.multiBit,at)) {
                ++multi;
                log.file << "multi-bit CRC reconstructable (inferred)";
            } else if (listed(recovery.crcOnly,at)) {
                ++single;
                log.file << "single-bit CRC reconstructable (inferred)";
            } else {
                ++reread;
                // Only an accepted pair that survived the final timeline can
                // resolve a shifted sector. A single SUB match is diagnostic.
                if (burn && reading.displaced) ++burn->recoveredDisplacedQ;
                log.file << "recovered by matching raw rereads";
            }
            log.file << '\n';
            if (!faults && listed(recovery.crcOnly,at)) {
                log.file << "LBA " << at << " CRC-only inference | track " << int(BcdToBin(q[1]))
                         << " INDEX " << std::setfill('0') << std::setw(2) << int(BcdToBin(q[2])) << std::setfill(' ')
                         << '\n';
            }
            if (!failed) LogPacket(log.file,at,initialFaults ? "analysis packet" : "original",q);
        }
        // Metadata supplies only the frame within a second. Wait for the
        // track's final raw position count before publishing any comparisons.
        if (check) {
            for (size_t i=0;i<readings.size();++i) {
                const auto& r=readings[i];
                if (!r.accepted) continue;
                const auto& t=layout.tracks[r.owner];
                const bool timed=positions[r.owner]>=(t.endLBA==Start(t) ? 1u : 2u);
                check->Publish(r.at,r.at<Start(t),samples[i].packet,r.faults!=0,
                    listed(recovery.crcOnly,r.at),timed);
            }
        }
    }
    m_drive.SetSpeed(0);
    if (!burn && !mp && complete) complete=Controls(m_drive,layout,log.file);
    if (burn && !Stopped() && !burn->validQCrc && !burn->invalidQCrc) {
        // A fallback timing probe must never supply raw P-W evidence.
        int probes=0;
        for (const auto& t : layout.tracks) {
            if (Stopped() || probes>=5) break;
            if (!t.isAudio || t.startLBA>t.endLBA) continue;
            ++probes;
            int track=0, index=0;
            if (m_drive.ReadSectorQSingle(t.startLBA+(t.endLBA-t.startLBA)/2,track,index))
                burn->formattedQVerified=true;
        }
    }
    const bool cancelled=Stopped() || recoveryStatus==Status::Cancelled;
    complete=complete && !cancelled;
    std::ostringstream out;
    out << "\n=== Raw Q measurements ===\nAudio sectors scanned: " << scanned << " / " << planned
        << "\nValid Q positions: " << raw.positions << "\nValid MCN/ISRC packets: " << raw.metadata
        << "\nInitial CRC errors: " << raw.counts[1]
        << (burn ? "\nMissing raw packets: " : "\nRaw read failures: ") << raw.counts[0]
        << (burn ? "\nQ repeat disagreements: " : "\nBoundary read disagreements: ") << raw.counts[2]
        << "\nInitially affected sectors: " << raw.affected << " (" << std::fixed << std::setprecision(3)
        << (scanned ? 100.0*raw.affected/scanned : 0.0) << "%)\n";
    if (raw.peak) out << "Peak error burst: " << raw.peak << " sectors starting at LBA " << raw.peakStart << '\n';
    if (aborted) out << "Aborted after " << abortLimit
        << (burn ? " consecutive failed or empty raw P-W reads.\n" : " consecutive errors.\n");
    const double throughput=seconds>0 ? scanned/(75.0*seconds) : 0;
    out << "Requested speed: " << (scanSpeed ? std::to_string(scanSpeed)+"x" : "Max")
        << (burn ? " | Initial read time: " : " | Scan time: ") << std::setprecision(1) << seconds << " s | Throughput: "
        << throughput << "x\n";
    if (scanSpeed>0 && throughput>scanSpeed*1.5) out << "[WARN] Drive may be ignoring the speed limit.\n";
    if (speedKnown) out << "Drive-reported speed: " << double(readSpeed)/CD_SPEED_1X << "x\n";
    out << "\n=== Q timing and layout (initial";
    if (complete) out << " / remaining";
    out << ") ===\n";
    for (size_t i=3;i<std::size(labels);++i) {
        out << labels[i].second << ": " << raw.counts[i];
        if (complete) out << " / " << after.counts[i];
        out << '\n';
    }
    int missing=0;
    if (complete) {
        // Two distinct program addresses establish a running clock. A
        // one-sector program can supply only its own address.
        for (size_t i=0;i<layout.tracks.size();++i) {
            const auto& t=layout.tracks[i];
            if (!t.isAudio) continue;
            if (positions[i]<std::clamp(plannedPositions[i],1u,2u)) {
                ++missing;
                out<<"Track "<<t.trackNumber<<" has insufficient program Q positions ("
                   <<positions[i]<<" validated).\n";
            }
        }
        out << "\n=== Q recovery analysis ===\nRaw rereads: " << recovery.reads
            << "\nRecovered by matching rereads: " << reread
            << "\nSingle-bit CRC reconstructable: " << single
            << "\nMulti-bit CRC reconstructable: " << multi
            << "\nUnresolved sectors: " << unresolved << "\n";
        if (unresolved) out << "[WARN] UNRESOLVED - some Q positions or metadata could not be verified.\n";
        else if (missing) out<<"[WARN] INCOMPLETE - insufficient per-track Q timing evidence.\n";
        else if (raw.affected) out << "[WARN] RECOVERABLE - original Q defects detected. CRC reconstructions are inferred.\n";
        else out << "[OK] CLEAN - all scanned raw Q packets passed.\n";
    } else {
        if (currentPass && !recoveryFinished)
            out<<"Q recovery interrupted. Last pass "<<currentPass<<" attempted "<<passReads<<" / "<<passTotal<<" rereads.\n";
        if (burn && (reread || single || multi))
            out<<"Sectors recovered before interruption: "<<reread+single+multi
               <<" (matching rereads: "<<reread<<", CRC reconstructions: "<<single+multi<<").\n";
        out << "[WARN] INCOMPLETE - no final integrity grade. Recovery checks may be unfinished.\n";
    }
    if (mp) {
        mp->scanned=scanned;
        mp->affected=raw.affected-raw.counts[0];
        mp->crc=raw.counts[1];
        mp->missing=raw.counts[0];
        mp->complete=complete && !missing && !stillMissing;
        if (complete) {
            mp->reread=reread;
            mp->inferred=single+multi;
            mp->unresolved=unresolved-stillMissing;
        }
    }
    log.file<<out.str();
    if (burn) {
        using Execution=SubchannelBurnResult::Execution;
        // The fallback probe can be cancelled after raw acquisition hit its
        // failure limit. Keep the abort in the read details and honor Stop.
        burn->execution=cancelled ? Execution::Cancelled : aborted ? Execution::Aborted :
            complete ? Execution::Completed : Execution::Failed;
        burn->tracksMissingPositions=missing;
        burn->affected=raw.affected;
        burn->validMsfTiming=raw.positions;
        burn->metadata=raw.metadata;
        burn->timingErrors=raw.timing;
        burn->recovered=reread;
        burn->singleBit=single;
        burn->multiBit=multi;
        if (complete) {
            burn->unresolved=unresolved;
            burn->remainingCrcErrors=after.counts[1];
            burn->remainingTimingErrors=after.timing;
        }
        check->WriteDisplacements(log.file);
        check->Finish(log.file);
    } else std::cout<<out.str();
    if (!log.Finish() && logSaveFailed) *logSaveFailed=true;
    // Keep the verdict last in the output panel, even when saving failed.
    if (check) check->WriteConsole(std::cout);
    return burn ? burn->complete : complete && (!missing || unresolved);
}
