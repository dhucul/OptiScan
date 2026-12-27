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
inline size_t SelectPeaks(std::vector<JitterSample>& rows) {
    size_t count=0;
    for (size_t i=0;i<rows.size();++i) {
        auto& row=rows[i];
        row.peak.reset();
        std::array<int,50> ref{};
        size_t n=0;
        for (size_t distance=6;distance<=30;++distance) {
            if (distance<=i) ref[n++]=rows[i-distance].jitter;
            if (i+distance<rows.size()) ref[n++]=rows[i+distance].jitter;
        }
        if (n<8) continue;
        std::sort(ref.begin(),ref.begin()+n);
        const double rise=row.jitter-(ref[(n-1)/2]+ref[n/2])/2.0;
        if (rise>=peakRise) {
            row.peak.emplace().rise=rise;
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
inline bool CheckPeaks(ScsiDrive& drive,JitterResult& r,const std::function<bool()>& unchanged) {
    const size_t total=SelectPeaks(r.samples);
    if (!total) return true;
    std::cout << "\n  Checking " << total << " peak seconds for digital silence and C2. No audio saved.\n";
    constexpr DWORD batch=16, ext=AUDIO_SECTOR_SIZE+C2_ERROR_SIZE, compactStride=AUDIO_SECTOR_SIZE+C2_POINTER_BYTES;
    struct Buffers {
        alignas(64) BYTE plain[2*AUDIO_SECTOR_SIZE];
        alignas(64) BYTE extended[batch*ext];
        alignas(64) BYTE compact[batch*compactStride];
        ~Buffers() {
            SecureZeroMemory(plain,sizeof plain);
            SecureZeroMemory(extended,sizeof extended);
            SecureZeroMemory(compact,sizeof compact);
        }
    } buffers;
    auto current=[&]{ return !g_interrupt.IsInterrupted() && unchanged() && !g_interrupt.IsInterrupted(); };
    auto read=[&](DWORD lba,DWORD count,BYTE field,BYTE* data,DWORD size) {
        if (!current()) return false;
        BYTE cmd[12]{0xbe,4,0,BYTE(lba>>16),BYTE(lba>>8),BYTE(lba),0,0,BYTE(count),field};
        DWORD got=0;
        ScsiCommandSense sense{};
        const bool ok=drive.SendSCSIWithDetails(cmd,12,data,size,sense,true,20,&got);
        if (!unchanged() || g_interrupt.IsInterrupted()) return false;
        if (ok && got==size && !sense.response) return true;
        std::ostringstream reason;
        reason << "\n  Incomplete peak check at LBA " << lba << " (" << got << '/' << size
               << " bytes, READ CD " << std::hex << unsigned(field);
        if (sense.hasCodes) reason << ", sense " << unsigned(sense.key) << '/'
                                  << unsigned(sense.asc) << '/' << unsigned(sense.ascq);
        std::cout << reason.str() << ").\n";
        return false;
    };
    size_t done=0;
    for (auto& row:r.samples) {
        if (!row.peak) continue;
        if (!current()) return false;
        const auto tenths=950+50*done/total;
        std::cout << "\r  " << tenths/10 << '.' << tenths%10 << "%  Silence / C2 check "
                  << ++done << '/' << total << "  LBA " << row.lba << "    " << std::flush;
        auto& peak=*row.peak;
        // A first compact C2 request after a seek can fail on CL9P.
        // Position with an ordinary read and retain it as a third check.
        if (!read(row.lba,2,0x10,buffers.plain,sizeof buffers.plain)) {
            if (!current()) return false;
            continue;
        }
        EndSilence zeros;
        // Even if the offset sector is unavailable, retain any warning
        // from the track itself. A short check cannot certify silence.
        const DWORD length=(std::min)(76UL,r.totalSectors-row.lba);
        for (DWORD pos=0;pos<length;) {
            const DWORD count=(std::min)(batch,length-pos);
            if (!read(row.lba+pos,count,0x14,buffers.extended,count*ext) ||
                !read(row.lba+pos,count,0x12,buffers.compact,count*compactStride)) {
                if (!current()) return false;
                break;
            }
            for (DWORD k=0;k<count;++k) {
                const auto* pcm=buffers.compact+k*compactStride;
                if (pos+k<2 && std::memcmp(buffers.plain+(pos+k)*AUDIO_SECTOR_SIZE,pcm,AUDIO_SECTOR_SIZE))
                    peak.different=true;
                ComparePeakSector(peak,buffers.extended+k*ext,pcm);
                zeros.Add(pcm,pos+k);
            }
            pos+=count;
        }
        peak.silentEnd=peak.pairedSectors==76 && !peak.different && zeros.found;
    }
    return current();
}
} // namespace Cl9pJitter
