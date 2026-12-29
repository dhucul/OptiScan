#pragma once
#include "ScsiFieldPointer.h"
#include "Cl9pPeakReview.h"
#include "AccurateRip.h"
#include <new>

namespace Cl9pJitter {
inline bool OutsideSilence(const JitterSample& row) {
    // A contradictory read cannot certify silence. Keep its warning even
    // if the subsequent track checksum matches.
    return row.peak && row.peak->pairedSectors==76 && !row.peak->silentEnd;
}

inline bool Intersects(const Cl9pTrackCheck& t,const JitterSample& row) {
    return row.lba<t.end && row.lba+row.sectors>t.first;
}

inline bool DisturbanceIn(const JitterResult& r,DWORD first,DWORD end) {
    for (const auto& area:r.optical) {
        if (area.seconds.empty() || area.seconds.back().lba+75<=first) continue;
        if (area.seconds.front().lba>=end) break;
        for (const auto& sec:area.seconds)
            if (sec.optical.repeated && sec.lba<end && sec.lba+75>first) return true;
    }
    return false;
}

inline bool ReviewTrack(const JitterResult& r,const JitterSample& row) {
    return OutsideSilence(row) || (row.peak && DisturbanceIn(r,row.lba,row.lba+row.sectors));
}

inline PeakMark TrackMark(const JitterResult& r,const JitterSample& row) {
    auto worst=PeakMark::None;
    DWORD covered=0;
    for (const auto& t:r.trackChecks) {
        if (!Intersects(t,row)) continue;
        worst=(std::max)(worst,t.Mark());
        covered+=(std::min)(t.end,row.lba+row.sectors)-(std::max)(t.first,row.lba);
    }
    // A second can straddle the leading pregap and track 1. A matching
    // checksum covers only the part from INDEX 01 onward.
    if (worst==PeakMark::Verified && covered!=row.sectors) return PeakMark::Unknown;
    return worst;
}

inline PeakMark ResultMark(const JitterResult& r,const JitterSample& row) {
    if (!row.peak) return PeakMark::None;
    const auto local=row.peak->Mark();
    if (!ReviewTrack(r,row)) return local;
    const auto worst=TrackMark(r,row);
    if (worst==PeakMark::None) return local;
    // Keep a silent endpoint visible next to D. Adverse or incomplete
    // evidence still takes priority, even on an otherwise silent peak.
    if (local==PeakMark::Silence && worst<PeakMark::Unknown) return local;
    return local==PeakMark::Review ? worst : (std::max)(worst,local);
}

// Both menus use the same TOC validation, full-track reads and +6 correction.
template<class Selected>
inline void SelectAudioTracks(const DiscInfo& disc,DWORD totalSectors,
                              std::vector<Cl9pTrackCheck>& checks,Selected selected) {
    checks.clear();
    const auto& toc=disc.tracks;
    // Disc-wide measurements start at LBA 0, which can precede track 1.
    // Full-track reads start at the actual INDEX 01, even on the first track.
    if (toc.empty() || toc.size()>99 || disc.leadOutLBA!=totalSectors) return;
    // AccurateRip slices on the original TOC, not recovered Q indexes.
    // Do not certify an uncertain or rewritten track boundary.
    for (const auto& raw:disc.rawTocEntries)
        if (raw.trackNumber<1 || size_t(raw.trackNumber)>toc.size() ||
            toc[raw.trackNumber-1].startLBA!=raw.originalStartLBA) return;
    for (size_t i=0;i<toc.size();++i) {
        const auto& track=toc[i];
        const auto next=i+1<toc.size() ? toc[i+1].startLBA : disc.leadOutLBA;
        if (!track.isAudio || track.trackNumber!=int(i+1) || track.startLBA>=next ||
            next>disc.leadOutLBA) {
            checks.clear();
            return;
        }
        Cl9pTrackCheck t;
        t.number=track.trackNumber;
        t.first=track.startLBA;
        t.end=next;
        if (selected(t)) checks.push_back(t);
    }
}

inline void SelectTracks(const DiscInfo& disc,JitterResult& r) {
    SelectAudioTracks(disc,r.totalSectors,r.trackChecks,[&](const Cl9pTrackCheck& t) {
        return DisturbanceIn(r,t.first,t.end) || std::any_of(r.samples.begin(),r.samples.end(),[&](const auto& row) {
            return OutsideSilence(row) && Intersects(t,row);
        });
    });
}

inline void MatchTrack(Cl9pTrackCheck& t,const std::vector<AccurateRipPressing>& refs,size_t tracks) {
    t.reference=false;
    t.confidence1=t.confidence2=0;
    for (const auto& record:refs) {
        if (record.size()!=tracks || t.number<1 || size_t(t.number)>tracks) continue;
        const auto& ref=record[t.number-1];
        if (!ref.confidence || !ref.checksum) continue;
        t.reference=true;
        if (!t.calculated) continue;
        // Both full-track versions compare to the main checksum. Never
        // accept the sector-450 probe or sum votes across pressings.
        if (ref.checksum==t.v1) t.confidence1=(std::max)(t.confidence1,unsigned(ref.confidence));
        if (ref.checksum==t.v2) t.confidence2=(std::max)(t.confidence2,unsigned(ref.confidence));
    }
}

struct TrackAudio {
    std::vector<std::vector<BYTE>> rows;
    ~TrackAudio() {
        for (auto& row:rows) SecureZeroMemory(row.data(),row.size());
    }
    // CL9P +6 stereo frames. Sector n supplies the tail of n-1.
    static constexpr unsigned shift=6*4;
    void Add(DWORD n,const BYTE* pcm) {
        if (n) std::memcpy(rows[n-1].data()+AUDIO_SECTOR_SIZE-shift,pcm,shift);
        if (n<rows.size()) std::memcpy(rows[n].data(),pcm+shift,AUDIO_SECTOR_SIZE-shift);
    }
};

// The PCM view is valid only for this visit. Both C2 formats have been compared.
using SectorObserver=std::function<void(DWORD,const BYTE*,const Cl9pPeakReview&)>;
inline bool CheckSelectedTracks(ScsiDrive& drive,const DiscInfo& disc,
                                std::vector<Cl9pTrackCheck>& checks,
                                const std::function<bool()>& unchanged,bool cdr,
                                const SectorObserver& observe={},DWORD progressEnd=999) {
    if (checks.empty()) return true;
    PairedReader reader{drive,disc.leadOutLBA,unchanged,cdr ? &disc : nullptr,{}};
    if (!reader.Current()) return false;
    std::cout << "\n  Checking " << checks.size()
              << " full tracks for C2 and AccurateRip (+6). No audio saved.\n";
    const auto* refs=&disc.accurateRipPressings;
    DiscInfo lookup;
    if (refs->empty() && !disc.accurateRipLookupAttempted) {
        // A refresh may have loaded the TOC without requesting metadata.
        lookup.tracks=disc.tracks;
        lookup.rawTocEntries=disc.rawTocEntries;
        lookup.leadOutLBA=disc.leadOutLBA;
        AccurateRip::Lookup(lookup,lookup.accurateRipPressings);
        if (!reader.Current()) return false;
        refs=&lookup.accurateRipPressings;
    }
    DWORD total=0,done=0;
    for (const auto& t:checks) total+=t.end-t.first;
    for (auto& t:checks) {
        if (!reader.Current()) return false;
        const DWORD length=t.end-t.first;
        MatchTrack(t,*refs,disc.tracks.size());
        TrackAudio audio;
        if (t.reference) {
            try { audio.rows.assign(length,std::vector<BYTE>(AUDIO_SECTOR_SIZE)); }
            catch (const std::bad_alloc&) {
                std::cout << "\n  Insufficient memory for track checksum. Continuing C2.\n";
            }
        }
        auto progress=[&](DWORD count) {
            const DWORD tenths=900+(progressEnd-900)*(done+count)/total;
            std::cout << "\r  " << tenths/10 << '.' << tenths%10 << "%  Track " << t.number
                      << "  C2 / AccurateRip  " << count << '/' << length << " sectors    " << std::flush;
        };
        progress(0);
        const bool full=reader.Visit(t.first,length,[&](DWORD n,const BYTE* pcm,const Cl9pPeakReview& sector) {
            if (observe) observe(t.first+n,pcm,sector);
            ++t.paired;
            t.c2+=sector.c2;
            t.changed+=sector.different;
            t.disputed+=sector.disputed;
            t.tail20+=sector.tail20;
            if (audio.rows.size()==length) audio.Add(n,pcm);
            if (t.paired%512==0 || t.paired==length) progress(t.paired);
        });
        done+=length;
        if (!reader.Current()) return false;
        if (!full || audio.rows.size()!=length || t.changed) continue;
        // Last-track CRCs exclude the last five sectors. Never read lead-out.
        if (t.end<disc.leadOutLBA) {
            if (!reader.Read(t.end,1,0x10,reader.buffers.plain,AUDIO_SECTOR_SIZE)) {
                if (!reader.Current()) return false;
                continue;
            }
            audio.Add(length,reader.buffers.plain);
        }
        if (!reader.Current()) return false;
        t.calculated=AccurateRip::CalculateCRCs(audio.rows,t.number,int(disc.tracks.size()),t.v1,t.v2);
        MatchTrack(t,*refs,disc.tracks.size());
    }
    return reader.Current();
}

inline bool CheckTracks(ScsiDrive& drive,const DiscInfo& disc,JitterResult& r,
                        const std::function<bool()>& unchanged,bool cdr) {
    SelectTracks(disc,r);
    return CheckSelectedTracks(drive,disc,r.trackChecks,unchanged,cdr);
}
} // namespace Cl9pJitter
