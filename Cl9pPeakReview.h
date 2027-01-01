#pragma once
#include "LiteOnMeasurementWorkflow.h"
#include "Constants.h"
#include <algorithm>
#include <array>
#include <cstring>

namespace Cl9pJitter {
// A screening threshold in raw controller units, not a physical jitter limit.
// Use the same neighbourhood as the four-scan comparison. Excluding +/-5 s
// keeps longer silent passages out of their own local reference.
constexpr int peakRise=20;
constexpr DWORD referenceSeconds=30;
// Menu 33 can have gaps between rescan groups. Never join distant
// seconds across a gap when computing the reference.
inline std::optional<double> LocalRise(const std::vector<JitterSample>& rows,size_t i) {
    std::array<int,2*(referenceSeconds-5)> ref{};
    size_t n=0;
    for (DWORD d=6;d<=referenceSeconds;++d) {
        if (d<=i && rows[i-d].lba+75*d==rows[i].lba) ref[n++]=rows[i-d].jitter;
        if (i+d<rows.size() && rows[i].lba+75*d==rows[i+d].lba) ref[n++]=rows[i+d].jitter;
    }
    if (n<8) return {};
    std::sort(ref.begin(),ref.begin()+n);
    return rows[i].jitter-(ref[(n-1)/2]+ref[n/2])/2.0;
}
inline size_t SelectPeaks(std::vector<JitterSample>& rows) {
    size_t count=0;
    for (size_t i=0;i<rows.size();++i) {
        auto& row=rows[i];
        row.peak.reset();
        const auto rise=LocalRise(rows,i);
        if (rise && *rise>=peakRise) {
            row.peak.emplace().rise=*rise;
            ++count;
        }
    }
    return count;
}

// Track only the run containing the last stereo frame of the nominal
// second, aligned by +6 for this drive. A pregap or one zero is insufficient.
struct EndSilence {
    static constexpr unsigned perSector=AUDIO_SECTOR_SIZE/4;
    static constexpr unsigned last=75*perSector+6-1;
    unsigned run=0;
    bool found=false;
    void Add(const BYTE* audio,unsigned sector) {
        if (sector<74) return;
        for (unsigned i=0;i<perSector;++i) {
            const auto* v=audio+4*i;
            if (v[0] || v[1] || v[2] || v[3]) run=0;
            else ++run;
            const unsigned at=sector*perSector+i;
            if (at>=last && run>=perSector && at-last<run) found=true;
        }
    }
};

// Both READ CD formats must return the same PCM. Keep even a single
// compact pointer. Only the exact CL9P trailer-only disagreement can
// coexist with a silence label, and it remains separately visible.
inline void ComparePeakSector(Cl9pPeakReview& peak,const BYTE* extended,const BYTE* compact) {
    peak.different |= std::memcmp(extended,compact,AUDIO_SECTOR_SIZE)!=0;
    extended+=AUDIO_SECTOR_SIZE;
    compact+=AUDIO_SECTOR_SIZE;
    const auto nonzero=[](BYTE b){return b!=0;};
    const bool compactBits=std::any_of(compact,compact+C2_POINTER_BYTES,nonzero);
    const bool earlier=std::any_of(extended+2,extended+C2_ERROR_SIZE-1,nonzero);
    const BYTE tail=extended[C2_ERROR_SIZE-1];
    const bool bitmap=earlier || tail;
    if (compactBits || (extended[0] && bitmap)) peak.c2=true;
    else if (!extended[0] && !extended[1] && !earlier && tail==0x20) ++peak.tail20;
    else if (extended[0] || bitmap) peak.disputed=true;
    ++peak.pairedSectors;
}

// Only after FF has stopped and beta controls and speed are restored.
// Each paired read includes at most 16 sectors. Never cross the lead-out.
struct PairedReader {
    ScsiDrive& drive;
    DWORD limit;
    const std::function<bool()>& unchanged;
    const DiscInfo* cdrToc;
    static constexpr DWORD batch=16, ext=AUDIO_SECTOR_SIZE+C2_ERROR_SIZE, compactStride=AUDIO_SECTOR_SIZE+C2_POINTER_BYTES;
    struct Buffers {
        // Round storage to whole 64-byte blocks. READ CD still uses the
        // exact sector strides, and the destructor clears the padding too.
        static constexpr size_t alignment = 64;
        template<size_t bytes>
        using Storage = BYTE[(bytes + alignment - 1) / alignment * alignment];
        alignas(alignment) Storage<3*AUDIO_SECTOR_SIZE> plain;
        alignas(alignment) Storage<batch*ext> extended;
        alignas(alignment) Storage<batch*compactStride> compact;
        ~Buffers() {
            SecureZeroMemory(plain,sizeof plain);
            SecureZeroMemory(extended,sizeof extended);
            SecureZeroMemory(compact,sizeof compact);
        }
    } buffers;
    DWORD* audioRetries=nullptr; // Menu 31 summarizes these after the scan.
    bool Current() const { return !g_interrupt.IsInterrupted() && unchanged() && !g_interrupt.IsInterrupted(); }
    bool Read(DWORD lba,DWORD count,BYTE field,BYTE* data,DWORD size,bool* retryDirect=nullptr) {
        if (!count || count>batch || lba>=limit || count>limit-lba || !Current()) return false;
        BYTE cmd[12]{0xbe,4,0,BYTE(lba>>16),BYTE(lba>>8),BYTE(lba),0,0,BYTE(count),field};
        DWORD got=0;
        ScsiCommandSense sense{};
        const bool ok=drive.SendSCSIWithDetails(cmd,12,data,size,sense,true,20,&got);
        if (!unchanged() || g_interrupt.IsInterrupted()) return false;
        if (ok && got==size && !sense.response) return true;
        // A failed read may concern just the preceding sector. Never retry a
        // partial transfer, deferred error, media change or unrelated failure.
        if (retryDirect && !ok && !got && sense.reportedZeroTransfer && sense.Current() && !sense.malformed &&
            sense.key==3 && sense.asc==0x11) {
            *retryDirect=true;
            if (audioRetries) ++*audioRetries;
            else std::cout << "\n  CD-R boundary read failed. Retrying once from LBA " << lba+1 << ".\n";
            return false;
        }
        std::ostringstream reason;
        reason << "\n  Incomplete audio check at LBA " << lba << " (" << got << '/' << size
               << " bytes, READ CD " << std::hex << unsigned(field);
        if (sense.hasCodes) reason << ", sense " << unsigned(sense.key) << '/'
                                  << unsigned(sense.asc) << '/' << unsigned(sense.ascq);
        std::cout << reason.str() << ").\n";
        return false;
    }
    // CL9P can reject compact reads beginning at CD-R INDEX 01. A local
    // peak can hit a track start on any batch, including after the first.
    bool AtTrackStart(DWORD lba) const {
        return cdrToc && lba && std::any_of(cdrToc->tracks.begin(),cdrToc->tracks.end(),
            [lba](const auto& track){return track.startLBA==lba;});
    }

    template<class Consume>
    bool Visit(DWORD first,DWORD length,Consume consume) {
        if (!length) return false;
        const DWORD pre=(std::min)(length,2UL);
        for (DWORD pos=0;pos<length;) {
            DWORD skip=AtTrackStart(first+pos) ? 1 : 0;
            const DWORD count=(std::min)(batch-skip,length-pos);
            auto readBatch=[&](bool* retryDirect) {
                const DWORD at=first+pos-skip, request=count+skip;
                // Position with plain audio and retain the first two sectors for comparison.
                return (pos || Read(at,pre+skip,0x10,buffers.plain,(pre+skip)*AUDIO_SECTOR_SIZE,retryDirect)) &&
                       Read(at,request,0x14,buffers.extended,request*ext,retryDirect) &&
                       Read(at,request,0x12,buffers.compact,request*compactStride,retryDirect);
            };
            bool retryDirect=false;
            if (!readBatch(skip ? &retryDirect : nullptr)) {
                if (!retryDirect) return false;
                // Reacquire the whole batch before consuming any of it.
                skip=0;
                if (!readBatch(nullptr)) return false;
            }
            for (DWORD k=0;k<count;++k) {
                const auto* pcm=buffers.compact+(k+skip)*compactStride;
                Cl9pPeakReview sector;
                if (pos+k<pre && std::memcmp(buffers.plain+(k+skip)*AUDIO_SECTOR_SIZE,pcm,AUDIO_SECTOR_SIZE))
                    sector.different=true;
                ComparePeakSector(sector,buffers.extended+(k+skip)*ext,pcm);
                consume(pos+k,pcm,sector);
            }
            pos+=count;
        }
        return true;
    }
};

inline bool CheckPeaks(ScsiDrive& drive,JitterResult& r,const std::function<bool()>& unchanged,
                       const DiscInfo* cdrToc) {
    const size_t total=SelectPeaks(r.samples);
    if (!total) return true;
    std::cout << "\n  Checking " << total << " peak seconds for digital silence and C2. No audio saved.\n";
    PairedReader reader{drive,r.totalSectors,unchanged,cdrToc,{},&r.retries.audio};
    size_t done=0;
    for (auto& row:r.samples) {
        if (!row.peak) continue;
        if (!reader.Current()) return false;
        const auto tenths=830+20*done/total;
        std::cout << "\r  " << tenths/10 << '.' << tenths%10 << "%  Silence / C2 check "
                  << ++done << '/' << total << "  LBA " << row.lba << "    " << std::flush;
        auto& peak=*row.peak;
        EndSilence zeros;
        const DWORD length=(std::min)(76UL,r.totalSectors-row.lba);
        reader.Visit(row.lba,length,[&](DWORD pos,const BYTE* pcm,const Cl9pPeakReview& sector) {
            peak.c2|=sector.c2;
            peak.different|=sector.different;
            peak.disputed|=sector.disputed;
            peak.tail20+=sector.tail20;
            ++peak.pairedSectors;
            zeros.Add(pcm,pos);
        });
        peak.silentEnd=peak.pairedSectors==76 && !peak.different && zeros.found;
    }
    return reader.Current();
}
} // namespace Cl9pJitter
