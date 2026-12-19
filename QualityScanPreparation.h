#pragma once
#include "ScanTelemetry.h"
#include "DiscRotReadConsistency.h"
#include "QualityScanSession.h"
#include "MediaIdentity.h"
#include <string_view>

namespace Diagnostics {
inline constexpr DWORD kQualityIntervalSectors=75;
inline constexpr DWORD kQualityStartupSectors=10*kQualityIntervalSectors;

// A prescan identity binds the TOC to a specific insertion. If Windows
// exposes no generation counter, retain the command-level change monitor.
struct QualityMedium {
    std::optional<MediaIdentity> expected;
    template<class Drive, class Evidence>
    bool Check(Drive& drive, Evidence& evidence) {
        if (evidence.mediumChanged || !drive.IsOpen()) return false;
        const auto current = drive.ReadMediaIdentity();
        if (expected) evidence.mediumChanged |= current != expected;
        else if (current) expected = current;
        else if (!drive.TestUnitReady()) return false;
        return !evidence.mediumChanged;
    }
};

inline void PrintQualitySpeed(std::ostream& out,const char* prefix,int selected,bool dispatched,bool accepted) {
    out << prefix << "Selected speed: " << (selected>0 ? std::to_string(selected)+"x" : "maximum") << '\n'
        << prefix << "Scan speed command: " << (!dispatched ? "drive controlled, no target sent" :
            accepted ? "accepted by drive" : "failed or rejected") << '\n';
}

inline constexpr char kHardwareC2Legend[] = "C2 = corrections during the read. CU = uncorrectable errors.";

inline std::string QualityProbeCounts(int c2, int cu) {
    return "LiteOn preliminary probe: C2 corrections " + std::to_string(c2) + ", CU " + std::to_string(cu);
}

struct QualityProbe {
    int c2 = 0, cu = 0;
    bool incomplete = false;
    template<class Evidence>
    void Capture(const Evidence& e) {
        c2 = e.liteOnC2;
        cu = e.liteOnCu;
        incomplete = e.incompleteHead || e.headReadFailed || e.invalidPosition;
    }
    bool Warning() const { return c2 || cu || incomplete; }
    void Print(std::ostream& out, const char* prefix) const {
        if (!Warning()) return;
        out << prefix << QualityProbeCounts(c2,cu)
            << (incomplete ? ", coverage unverified" : "")
            << " (separate from scan totals).\n";
        if (cu) out << prefix << "WARNING: Uncorrectable activity during discovery. Verify recovery.\n";
    }
};

template<class Disc>
DiscRot::AudioRanges QualityAudioRanges(const Disc& disc) {
    DiscRot::AudioRanges ranges;
    if (!disc.leadOutLBA || disc.leadOutLBA > 450000 || disc.selectedSession < 0) return {};
    DWORD next = 0;
    int previousTrack = 0;
    for (const auto& track : disc.tracks) {
        const DWORD first = !track.isAudio ? track.startLBA :
            track.trackNumber == 1 ? 0 : track.pregapLBA;
        // Validate the original TOC before dropping data and other sessions.
        if (track.trackNumber <= previousTrack || track.trackNumber > 99 ||
            first < next || first > track.startLBA || track.startLBA > track.endLBA ||
            track.endLBA >= disc.leadOutLBA) return {};
        next = track.endLBA + 1;
        previousTrack = track.trackNumber;
        if (!track.isAudio) continue;
        if (track.endLBA >= 449850 || track.pregapLBA > track.startLBA ||
            track.index01LBA > track.endLBA ||
            (track.session == 1 && disc.audioLeadOutLBA && track.endLBA >= disc.audioLeadOutLBA)) return {};
        if (!disc.selectedSession || track.session == disc.selectedSession)
            ranges.emplace_back(first, track.endLBA);
    }
    return DiscRot::NormalizeAudioRanges(std::move(ranges));
}

// Hardware scans must stop at data tracks. Preserve absolute LBAs for
// graphs and evidence, but advance the progress counter only through audio.
struct QualityRangeCursor {
    const DiscRot::AudioRanges& audio;
    size_t index=0;
    DWORD previousSectors=0;
    QualitySampleSequence sequence;
    explicit QualityRangeCursor(const DiscRot::AudioRanges& ranges)
        : audio(ranges),sequence(audio.front().first,audio.front().second) {}
    bool More() const {return index+1<audio.size();}
    DWORD Progress(DWORD at,DWORD count) const {
        return previousSectors+(at-audio[index].first)+(count ? count : 1);
    }
    template<class Drive,class Start,class Cancelled>
    bool Advance(QualityScanSession& session,Drive& drive,Start start,Cancelled cancelled) {
        if (!session.StopOrClose([&]{drive.CloseAfterScanFailure();}) || cancelled()) return false;
        previousSectors+=audio[index].second-audio[index].first+1;
        const auto [first,last]=audio[++index];
        sequence=QualitySampleSequence(first,last);
        return session.Rearm() && start(first,last);
    }
};

// Count complete observations whose start lies in the startup segment. Raw
// unknown-duration evidence is retained; coverage is never inferred from polls.
struct QualityStartupSummary {
    DWORD firstLba=0,plannedSectors=0;
    std::uint64_t coveredSectors=0,nextLba=0;
    size_t samples=0;
    long long c1=0,secondStage=0,cu=0;
    bool coverageKnown=true;
    void Reset(DWORD first,DWORD sectors) {
        *this=QualityStartupSummary{};firstLba=first;nextLba=first;plannedSectors=sectors;
    }
    bool Contains(DWORD lba) const {
        return plannedSectors>0 && lba>=firstLba && std::uint64_t{lba}<std::uint64_t{firstLba}+plannedSectors;
    }
    void Record(DWORD lba,DWORD sectors,int first,int second,int uncorrectable) {
        if(!Contains(lba))return;
        ++samples;c1+=first;secondStage+=second;cu+=uncorrectable;
        if(sectors==0 || lba!=nextLba || std::uint64_t{lba}+sectors>std::uint64_t{firstLba}+plannedSectors)
            coverageKnown=false;
        else coveredSectors+=sectors;
        nextLba=std::uint64_t{lba}+sectors;
    }
    bool Complete() const {return coverageKnown && coveredSectors==plannedSectors;}
    bool HasActivity() const {return c1>0 || secondStage>0 || cu>0;}
};

template<class Drive>
int QualityScanBufferKB(Drive& drive) {
    std::vector<BYTE> page;
    if(!drive.GetModePage2A(page) || page.size()<16 || (page[0]&0x3F)!=0x2A)return 0;
    return (int(page[12])<<8)|page[13];
}

template<class Drive,class Cancelled>
bool PrepareQualityScanCache(Drive& drive,const DiscRot::AudioRanges& audio,
    DWORD first,DWORD last,int bufferKB,Cancelled cancelled) {
    return DiscRot::EvictAudioCacheRange(first,last,audio,bufferKB,
        [&](DWORD lba,DWORD sectors,BYTE* data) {return drive.ReadSectorsAudioOnly(lba,sectors,data);},cancelled);
}

// Evict once for the whole targeted pass. Do not accidentally prefetch
// a later target while preparing an earlier one. Bounds are inclusive.
template<class Drive,class Cancelled>
bool PrepareTargetedCache(Drive& drive, const DiscRot::AudioRanges& audio,
    const DiscRot::AudioRanges& targets, int bufferKB, Cancelled cancelled) {
    DiscRot::EvictionSpace space;
    auto add=[&](DWORD begin,DWORD end) {
        if (end<=begin) return;
        space.spans.emplace_back(begin,end);
        space.available+=end-begin;
    };
    for (auto [first,last] : audio) {
        for (auto [lo,hi] : targets) {
            if (hi+kQualityIntervalSectors<first) continue;
            if (lo>last+kQualityIntervalSectors) break;
            if (lo>kQualityIntervalSectors) add(first,lo-kQualityIntervalSectors);
            first=(std::max)(first,hi+kQualityIntervalSectors+1);
            if (first>last) break;
        }
        add(first,last+1);
    }
    return DiscRot::ReadEvictionSpace(space,DiscRot::EvictionSectors(bufferKB),
        [&](DWORD lba,DWORD count,BYTE* data) {return drive.ReadSectorsAudioOnly(lba,count,data);},cancelled);
}

// Only hardware quality counters use this label. READ CD reports pointers.
inline const char* HardwareCounterLabel(const char* name) {
    return std::string_view(name)=="C2" ? "C2 corrections" : name;
}

inline void PrintQualityStartup(std::ostream& out,const QualityStartupSummary& startup,
    const char* secondStage,bool cuMeasured,bool includedInTotals,const char* indent="  ") {
    if(startup.plannedSectors==0)return;
    const auto flags=out.flags();const auto precision=out.precision();out<<std::dec;
    out<<indent<<"Startup segment: LBAs "<<startup.firstLba<<'-'
        <<std::uint64_t{startup.firstLba}+startup.plannedSectors-1<<" ("
        <<std::fixed<<std::setprecision(2)<<startup.plannedSectors/75.0<<" seconds of requested audio).\n";
    if(startup.samples==0)out<<indent<<"Startup observations: NOT MEASURED.\n";
    else {
        out<<indent<<"Startup raw counts: C1 "<<startup.c1<<", "<<HardwareCounterLabel(secondStage)<<' '<<startup.secondStage<<", CU ";
        if(cuMeasured)out<<startup.cu;else out<<"NOT MEASURED";
        out<<"; "<<(startup.Complete()?"complete coverage":"partial or unverified coverage")<<".\n";
    }
    out<<indent<<(includedInTotals?"Startup counts are included in the full-pass totals; none are subtracted.\n"
        :"Startup counts are separate from target totals; positive C2/CU evidence remains a warning.\n");
    out.flags(flags);out.precision(precision);
}
} // namespace Diagnostics
