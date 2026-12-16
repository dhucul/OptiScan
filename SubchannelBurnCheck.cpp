#define NOMINMAX
#include "OpticalDrive.h"
#include "SubchannelBurnCheck.h"
#include "InterruptHandler.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace SubchannelBurnCheck {
namespace {
bool Empty(const PW& pw) {
    return std::all_of(pw.begin(),pw.end(),[](BYTE b){ return b==0; });
}

BYTE Differences(const PW& a, const PW& b) {
    BYTE mask=0;
    for (size_t i=0;i<a.size();++i) mask|=a[i]^b[i];
    return mask;
}

// Six-bit symbols in four aligned 24-symbol packs. Validate the instruction
// and its operands. This is structural detection, not a parity decoder.
bool GraphicsPack(const BYTE* pack) {
    auto symbol=[&](int i){ return pack[i]&0x3f; };
    if (symbol(0)!=9) return false;
    auto unused=[&](int first) {
        for (int i=first;i<20;++i) if (symbol(i)) return false;
        return true;
    };
    switch (symbol(1)) {
    case 1: return symbol(4)<16 && symbol(5)<16 && unused(6); // memory preset
    case 2: return symbol(4)<16 && unused(5); // border
    case 6: case 38: // normal/XOR tile, with channel bits in the row field
        return (symbol(6)&31)<18 && symbol(7)<50;
    case 20: case 24: // scroll preset/copy
        return symbol(4)<16 && symbol(5)<48 && symbol(6)<48 &&
            (symbol(5)&15)<6 && (symbol(6)&15)<12 && unused(7);
    case 28: // transparency table
        for (int i=4;i<20;++i) if (symbol(i)>15) return false;
        return true;
    case 30: case 31: return true; // all 16 palette symbols are data
    default: return false;
    }
}

Check::Content DescribeContent(const PW& pw,bool pause) {
    Check::Content content;
    content.pOk=std::all_of(pw.begin(),pw.end(),[&](BYTE b){return bool(b&0x80)==pause;});
    content.activity=std::any_of(pw.begin(),pw.end(),[](BYTE b){return (b&0x3f)!=0;});
    if (content.activity)
        for (size_t i=0;i<pw.size();i+=24) if (GraphicsPack(pw.data()+i)) ++content.packs;
    return content;
}
}

bool Check::Prepare(const DiscInfo& layout, const std::wstring& path, DWORD total) {
    result.audioSectors=int(total);
    for (const auto& t:layout.tracks) if (t.isAudio && t.endLBA>=initial.size())
        initial.resize(size_t(t.endLBA)+1);
    log<<"Burn check | "<<(result.fullScan ? "full" : "quick")<<" | original raw P-W\n";
    if (path.empty()) return true;
    const auto name=std::filesystem::path(path).u8string();
    log<<"Source SUB: "<<std::string(name.begin(),name.end())<<'\n';
    // A standalone SUB has no extent map. Never guess offsets for a split
    // rip, omitted gaps, data sessions or files including a lead-in.
    DWORD next=0;
    bool contiguous=true;
    for (const auto& t : layout.tracks) {
        if (!t.isAudio || t.session!=layout.tracks.front().session || t.pregapLBA!=next)
            contiguous=false;
        next=t.endLBA+1;
    }
    if (!contiguous || next!=total || layout.leadOutLBA!=total) {
        result.fidelity="INCOMPLETE - comparison needs contiguous audio from LBA 0 to lead-out in one session.";
        return false;
    }
    std::ifstream in(std::filesystem::path(path),std::ios::binary|std::ios::ate);
    const auto bytes=std::streamoff(total)*SUBCHANNEL_SIZE;
    if (!in || in.tellg()!=bytes) {
        result.fidelity="INCOMPLETE - select a readable raw SUB with exactly "+std::to_string(bytes)+" bytes.";
        return false;
    }
    reference.resize(total);
    if (!in.seekg(0).read(reinterpret_cast<char*>(reference.data()),bytes)) {
        result.fidelity="INCOMPLETE - could not read the entire source SUB.";
        return false;
    }
    result.referenceLoaded=true;
    return true;
}

bool Check::Selected(const TrackInfo& t, DWORD at) const {
    if (result.fullScan || result.audioSectors<=500) return true;
    // About 500 sectors in contiguous windows, plus known boundaries.
    // Never compress holes into adjacent Q positions.
    constexpr DWORD radius=BurnFidelity::QWindowRadius;
    constexpr DWORD width=2*radius+1;
    const DWORD stride=(DWORD(result.audioSectors)*width+499)/500;
    auto closeTo=[&](DWORD edge) {return std::max(at,edge)-std::min(at,edge)<=radius;};
    const DWORD start=t.qIndexes ? t.qIndexes->index01LBA : t.index01LBA ? t.index01LBA : t.startLBA;
    return (at-t.pregapLBA)%stride<width || closeTo(start) || closeTo(t.endLBA) ||
        (t.qIndexes && closeTo(t.qIndexes->index00LBA));
}

std::optional<Q> Check::Read(ScsiDrive& drive, DWORD at, bool pause, bool boundary,
    bool& repeated, std::optional<Q>& repeat) {
    auto& r=result;
    ++r.totalSampled;
    std::array<BYTE,AUDIO_SECTOR_SIZE> discard{};
    PW pw{};
    if (!drive.ReadSector(at,discard.data(),pw.data())) {
        ++r.readFailures;
        log<<"LBA "<<at<<" | P-W read failed\n";
        return {};
    }
    if (Empty(pw)) {
        ++r.emptySubchannel;
        log<<"LBA "<<at<<" | zero-filled P-W\n";
        return {};
    }

    const Q q=BurnFidelity::Extract(pw);
    const bool valid=BurnFidelity::Valid(q);
    if (valid) ++r.validQCrc;
    else ++r.invalidQCrc;
    auto& observation=initial[at];
    observation=DescribeContent(pw,pause);

    BYTE diff=0;
    if (r.referenceLoaded) {
        diff=Differences(pw,reference[at]);
        ++r.compared;
        if (!(diff&0x80)) ++r.pMatches;
        if (!(diff&0x40)) ++r.qMatches;
        if (!(diff&0x3f)) ++r.rwMatches;
        if (diff) {
            const auto& expected=reference[at];
            const auto pos=size_t(std::mismatch(pw.begin(),pw.end(),expected.begin()).first-pw.begin());
            log<<"LBA "<<at<<" | original SUB mismatch:"
               <<((diff&0x80) ? " P" : "")<<((diff&0x40) ? " Q" : "")
               <<((diff&0x3f) ? " R-W" : "")<<" | first different byte "<<pos
               <<" (zero-based), source="<<std::hex<<std::setfill('0')<<std::setw(2)<<int(expected[pos])
               <<" read="<<std::setw(2)<<int(pw[pos])<<std::dec<<std::setfill(' ')<<'\n';
            if (diff&0x40) {
                log<<"LBA "<<at<<" | source Q="<<std::hex<<std::setfill('0');
                for (BYTE b:BurnFidelity::Extract(expected)) log<<std::setw(2)<<int(b);
                log<<" original Q=";
                for (BYTE b:q) log<<std::setw(2)<<int(b);
                log<<std::dec<<std::setfill(' ')<<'\n';
            }
        }
    }
    if ((!observation.activity && !(diff&0x3f) && !(boundary && valid)) ||
        g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) return q;
    repeated=true;
    PW again{};
    const bool readable=drive.ReadSector(at,discard.data(),again.data()) && !Empty(again);
    if (readable) repeat=BurnFidelity::Extract(again);
    observation.changed=readable ? Differences(pw,again) : 0xff;
    return q;
}

std::optional<Q> Check::Retry(ScsiDrive& drive,const CopyQRecovery::Target& t,unsigned pass) {
    // Vary command boundaries like the copy reader, but retain all 96 symbols
    // from the requested slot so the Q vote and P/R-W have the same origin.
    const DWORD radius=pass==1 ? 1 : pass==2 ? 3 : 0;
    const DWORD first=t.lba-std::min(radius,t.lba-t.first);
    const DWORD last=t.lba+std::min(radius,t.last-t.lba);
    PW pw{};
    if (!drive.ReadRawPWAt(first,last-first+1,t.lba,pw.data()) || Empty(pw)) return {};
    retries[t.lba].push_back(pw);
    return BurnFidelity::Extract(pw);
}

void Check::Publish(DWORD at,bool pause,const Q& accepted,bool retried,bool inferred) {
    auto& r=result;
    Content content=initial[at];
    if (retried) {
        // Reject stale positions even when their optional channels repeat.
        // CRC-only inference changes exactly the last two Q bytes. Only the
        // unchanged payload can associate those raw rereads with this LBA.
        const PW* first=nullptr;
        int votes=0;
        const auto found=retries.find(at);
        if (found!=retries.end()) {
            for (const auto& pw:found->second) {
                const Q q=BurnFidelity::Extract(pw);
                if (inferred ? !std::equal(q.begin(),q.begin()+10,accepted.begin()) : q!=accepted)
                    continue;
                if (!first) {
                    first=&pw;
                    content=DescribeContent(pw,pause);
                } else content.changed|=Differences(*first,pw);
                ++votes;
            }
        }
        log<<"LBA "<<at<<" | P-W rereads associated with accepted Q: "<<votes<<'\n';
        if (votes<2) content.changed=0xff;
    }
    ++r.validatedPW;
    if (content.changed&0x80) {
        ++r.unstableP;
        log<<"LBA "<<at<<" | P not confirmed\n";
    } else if (content.pOk) ++r.pChannelCorrect;
    else log<<"LBA "<<at<<" | P differs from expected "<<(pause ? "pause" : "program")<<'\n';
    if (content.changed&0x3f) {
        ++r.unstableRW;
        log<<"LBA "<<at<<" | R-W not confirmed\n";
    } else if (content.activity) {
        ++r.rwDataPresent;
        r.cdgPacketsFound+=content.packs;
        log<<"LBA "<<at<<" | R-W repeat matched | structural CD+G packs "<<content.packs<<'\n';
    }
}

void Check::Finish(bool complete, std::ostream& out) {
    auto& r=result;
    const int readable=r.validQCrc+r.invalidQCrc;
    r.qCrcValidPercent=readable ? 100.0*r.validQCrc/readable : 0;
    r.complete=complete && r.totalSampled==r.planned && readable==r.planned &&
        r.validatedPW==r.planned && !r.tracksMissingPositions &&
        !r.unresolved && !r.unstableRW && !r.unstableP;
    r.subchannelBurned=r.rwDataPresent>0;
    if (!r.complete) r.verdict="INCOMPLETE - Do not skip subchannel extraction based on this result.";
    else if (r.subchannelBurned) r.verdict="R-W content was observed; preserve raw subchannels when extracting.";
    else r.verdict=r.fullScan ? "No R-W activity observed in the audio program area."
        : "No R-W activity observed. This sampling result cannot establish absence elsewhere.";

    out<<"\n=== Subchannel content ===\n"
       <<"Media: "<<(r.mediaTypeName.empty() ? "unknown" : r.mediaTypeName)
       <<"\nScan: "<<(r.fullScan ? "full" : "quick")<<" | Readable P-W: "<<readable<<" / "<<r.planned
       <<" planned | Audio sectors: "<<r.audioSectors
       <<"\nFailed reads: "<<r.readFailures<<" | Zero-filled responses: "<<r.emptySubchannel
       <<"\nOriginal valid Q CRC: "<<r.validQCrc<<" / "<<readable
       <<"\nP matches expected pause/play state: "<<r.pChannelCorrect<<" / "<<r.validatedPW<<" Q-validated sectors"
       <<"\nUnconfirmed P repeats: "<<r.unstableP
       <<"\nOriginal valid Q positions: "<<r.validMsfTiming<<" | Valid metadata: "<<r.metadata
       <<"\nQ timing/layout errors: "<<r.timingErrors;
    if (complete) out<<" initial / "<<r.remainingTimingErrors<<" remaining";
    out<<"\nRepeated nonzero R-W sectors: "<<r.rwDataPresent<<" | Unconfirmed repeats: "<<r.unstableRW
       <<"\nCD+G graphics: "<<(r.cdgPacketsFound ? "structure detected" : "unconfirmed")
       <<" ("<<r.cdgPacketsFound<<" repeated packs, parity not tested)\n";
    if (r.formattedQVerified) out<<"Fallback Q timing readable. Raw P-W coverage remains incomplete.\n";
    out<<r.verdict<<"\n\n=== Burn fidelity (original reads only) ===\n";
    if (!r.referenceLoaded) {
        r.fidelity="NOT COMPARED - no original SUB selected.";
    } else {
        const bool different=r.pMatches!=r.compared || r.qMatches!=r.compared || r.rwMatches!=r.compared;
        r.verified=r.fullScan && r.complete && r.compared==r.audioSectors && !different && !r.affected;
        if (!complete || r.compared!=r.planned) r.fidelity=different
            ? "INCOMPLETE - MISMATCH observed in readable sectors. Some coverage is missing."
            : "INCOMPLETE - insufficient raw comparison coverage.";
        else if (different) r.fidelity="MISMATCH - original P-W differs from the source SUB.";
        else if (!r.complete || r.affected) r.fidelity="UNCONFIRMED - initial bytes match but readback has anomalies.";
        else if (r.verified) r.fidelity="VERIFIED - every original P-W sector matches the source SUB.";
        else r.fidelity="SAMPLED MATCH - use a full scan for verification.";
        auto matches=[&](const char* channel,int count) {
            out<<channel<<" match: "<<count<<" / "<<r.compared;
            if (r.compared) out<<" ("<<std::fixed<<std::setprecision(4)<<100.0*count/r.compared<<"%)";
            out<<'\n';
        };
        matches("P",r.pMatches);
        matches("Q",r.qMatches);
        matches("R-W",r.rwMatches);
        out<<"Compared "<<r.compared<<" / "<<r.audioSectors<<" audio sectors. Q repairs excluded.\n";
    }
    out<<r.fidelity<<'\n';
}
}
