#define NOMINMAX
#include "OpticalDrive.h"
#include "SubchannelBurnCheck.h"
#include "InterruptHandler.h"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <set>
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

bool Check::Prepare(const DiscInfo& layout, const std::wstring& path, DWORD total,
    const BurnFidelity::Image* prepared) {
    result.audioSectors=int(total);
    for (const auto& t:layout.tracks) if (t.isAudio && t.endLBA>=initial.size())
        initial.resize(size_t(t.endLBA)+1);
    log<<"Burn check | "<<(result.fullScan ? "full" : "quick")<<" | original raw P-W\n";
    if (prepared) {
        preparedStream=true;
        if (!prepared->CanWriteRaw() || prepared->sectors!=total || prepared->sub.size()!=total) {
            result.fidelity="INCOMPLETE - prepared P-W stream unavailable.";
            return false;
        }
        // Use precisely the program subcode sent to the recorder. Playback
        // normalization and authorized in-memory repairs can differ from disk.
        reference=prepared->sub;
        result.referenceLoaded=true;
        log<<"Reference: prepared raw P-W write stream.\n";
        return true;
    }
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

std::optional<Q> Check::Read(ScsiDrive& drive, DWORD at, bool pause, PW& pw) {
    auto& r=result;
    ++r.totalSampled;
    std::array<BYTE,AUDIO_SECTOR_SIZE> discard{};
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
        observation.sourceDiff=diff;
        ++r.compared;
        if (!(diff&0x80)) ++r.pMatches;
        if (!(diff&0x40)) {
            ++r.qMatches;
            if (!valid) {
                ++r.identicalBadCrc;
                log<<"LBA "<<at<<" | identical Q with invalid CRC in "<<ReferenceLabel()<<" and readback\n";
            }
        }
        if (!(diff&0x3f)) ++r.rwMatches;
        if (!diff) ++r.exactMatches;
        else {
            const auto& expected=reference[at];
            const auto pos=size_t(std::mismatch(pw.begin(),pw.end(),expected.begin()).first-pw.begin());
            log<<"LBA "<<at<<(preparedStream ? " | prepared stream mismatch:" : " | original SUB mismatch:")
               <<((diff&0x80) ? " P" : "")<<((diff&0x40) ? " Q" : "")
               <<((diff&0x3f) ? " R-W" : "")<<" | first different byte "<<pos
               <<" (zero-based), "<<ReferenceLabel()<<"="<<std::hex<<std::setfill('0')<<std::setw(2)<<int(expected[pos])
               <<" read="<<std::setw(2)<<int(pw[pos])<<std::dec<<std::setfill(' ')<<'\n';
            if (diff&0x40) {
                const auto source=BurnFidelity::Extract(expected);
                const bool sourceValid=BurnFidelity::Valid(source);
                if (!sourceValid && !valid) ++r.bothBadCrc;
                else if (!sourceValid) ++r.sourceOnlyBadCrc;
                else if (!valid) ++r.readOnlyBadCrc;
                else ++r.bothValidCrc;
                log<<"LBA "<<at<<" | "<<ReferenceLabel()<<" Q="<<std::hex<<std::setfill('0');
                for (BYTE b:source) log<<std::setw(2)<<int(b);
                log<<" original Q=";
                for (BYTE b:q) log<<std::setw(2)<<int(b);
                log<<std::dec<<std::setfill(' ')<<" | "<<ReferenceLabel()<<" CRC "<<(sourceValid ? "valid" : "invalid")
                   <<" | readback CRC "<<(valid ? "valid" : "invalid")<<'\n';
            }
        }
    }
    return q;
}

void Check::Repeat(ScsiDrive& drive,DWORD at,const PW& pw,bool boundary,bool clean,
    bool& repeated,std::optional<Q>& repeat) {
    auto& observation=initial[at];
    const auto diff=observation.sourceDiff;
    // Confirm plausible differences while the drive is at the requested
    // address. A shifted packet or bad CRC must go through recovery instead.
    const bool confirm=clean && result.referenceLoaded && diff && sourceQuality[at]==SourceQ::Valid;
    if (!observation.activity && !(diff&0x3f) && !confirm &&
        !(boundary && BurnFidelity::Valid(BurnFidelity::Extract(pw)))) return;
    // A cancelled repeat is not evidence that either channel was stable.
    if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
        observation.changed=0xff;
        return;
    }
    repeated=true;
    std::array<BYTE,AUDIO_SECTOR_SIZE> discard{};
    PW again{};
    const bool readable=drive.ReadSector(at,discard.data(),again.data()) && !Empty(again);
    if (readable) {
        repeat=BurnFidelity::Extract(again);
        if (result.referenceLoaded)
            observation.immediateQ=*repeat==BurnFidelity::Extract(reference[at]) ? RepeatQ::Match : RepeatQ::Different;
    }
    observation.changed=readable ? Differences(pw,again) : 0xff;
    observation.repeatedQ=readable && !(observation.changed&0x40);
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

// The final clock has already accepted this raw packet. Never realign it
// using the displacement diagnostic or compare inferred CRC bytes.
void Check::CompareValidated(DWORD at,const Q& accepted,const Content& content) {
    auto& r=result;
    const auto quality=sourceQuality[at];
    const auto source=BurnFidelity::Extract(reference[at]);
    if (accepted==source) {
        ++r.validatedQMatches;
        if (initial[at].sourceDiff&0x40) {
            ++r.restoredQMatches;
            log<<"LBA "<<at<<" | validated Q matches "<<ReferenceName()<<" after rereads\n";
        }
    } else if (quality!=SourceQ::Valid) {
        ++r.invalidSourceQDifferences;
        log<<"LBA "<<at<<" | validated Q differs from "<<ReferenceName()<<" with "
           <<(quality==SourceQ::BadCrc ? "invalid CRC" : "timing/layout conflict")<<'\n';
    } else if (content.repeatedQ) {
        ++r.confirmedQDifferences;
        log<<"LBA "<<at<<" | confirmed Q difference vs valid "<<ReferenceName()<<" at requested address\n";
        if ((accepted[0]&15)==1 && (source[0]&15)==1 &&
            !std::equal(accepted.begin()+1,accepted.begin()+6,source.begin()+1)) {
            ++r.confirmedLayoutDifferences;
            // Both clocks were independently validated. Elapsed time at
            // the same LBA gives the signed difference between INDEX 01s.
            const int track=BcdToBin((std::max)(source[1],accepted[1]));
            const bool sameTrack=accepted[1]==source[1];
            const bool program=sameTrack && accepted[2] && source[2];
            const bool countdown=sameTrack && !accepted[2] && !source[2];
            const bool secondary=program && std::equal(accepted.begin()+3,accepted.begin()+6,source.begin()+3);
            if (countdown || secondary) ++r.indexOnlyDifferences;
            DiscAdvice::Start start{track,DiscAdvice::Priority::Active,
                countdown ? "INDEX 00 countdown differs" : secondary ? "secondary index differs" : "track start differs",at};
            if (program && !secondary) {
                auto elapsed=[](const Q& q) {
                    return (BcdToBin(q[3])*60+BcdToBin(q[4]))*75+BcdToBin(q[5]);
                };
                start.shift=elapsed(source)-elapsed(accepted);
            }
            if (!r.SourceProblem() && !secondary) r.starts.Add(start);
            log<<"LBA "<<at<<" | confirmed track, index or relative time difference\n";
        }
    } else {
        ++r.unconfirmedQDifferences;
        log<<"LBA "<<at<<" | Q difference without repeat confirmation\n";
    }
    // P and R-W do not participate in the Q fidelity percentage. Require
    // matching Q on both raw reads and agreement on the channel in question.
    if (!content.repeatedQ || quality!=SourceQ::Valid) return;
    if ((content.sourceDiff&0x80) && !(content.changed&0x80)) {
        ++r.repeatedPDifferences;
        log<<"LBA "<<at<<" | repeated P difference vs "<<ReferenceName()<<'\n';
    }
    if ((content.sourceDiff&0x3f) && !(content.changed&0x3f)) {
        ++r.repeatedRWDifferences;
        log<<"LBA "<<at<<" | repeated R-W difference vs "<<ReferenceName()<<'\n';
    }
}

void Check::Publish(DWORD at,bool pause,const Q& accepted,bool retried,bool inferred,bool timed) {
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
        content.repeatedQ=votes>=2 && !inferred;
        if (first && r.referenceLoaded) content.sourceDiff=Differences(*first,reference[at]);
        if (votes<2) content.changed=0xff;
    }
    ++r.validatedPW;
    if (!inferred) {
        if (!timed || (r.referenceLoaded && sourceQuality[at]==SourceQ::NoTiming)) ++r.timingExcludedQ;
        else if (r.referenceLoaded) CompareValidated(at,accepted,content);
    }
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

void Check::WriteComparison(std::ostream& out) const {
    const auto& r=result;
    if (!r.referenceLoaded || !r.compared) return;
    const int differentSectors=r.compared-r.exactMatches;
    out<<(preparedStream ? "Prepared stream comparison: " : "Original SUB comparison: ")<<differentSectors<<" / "<<r.compared
       <<" sectors differ at the requested address.\n";
    if (differentSectors)
        out<<"  Differences by channel (can overlap): P "<<r.compared-r.pMatches
           <<" | Q "<<r.compared-r.qMatches<<" | R-W "<<r.compared-r.rwMatches<<'\n';
}

void Check::WriteDisplacements(std::ostream& out) const {
    const auto& r=result;
    if (r.displacements.empty()) return;
    out<<"\n=== Q displacement (first reads) ===\n"
       <<r.displacedQ<<" sectors in "<<r.displacements.size()
       <<(r.displacements.size()==1 ? " run" : " runs")<<". Offset is reported minus requested LBA.\n";
    for (const auto& run:r.displacements) {
        out<<"  LBA "<<run.first<<"-"<<run.last<<" | "<<(run.frames>0 ? "+" : "")<<run.frames<<" frames";
        if (r.referenceLoaded) out<<" | Q matches "<<ReferenceLabel()<<" at reported LBA: "
                                  <<run.sourceMatches<<" / "<<run.last-run.first+1;
        out<<'\n';
    }
    if (r.referenceLoaded) {
        int shiftedMatches=0;
        int immediateReads=0, immediateMatches=0, recoveryReads=0, recoveryMatches=0;
        int anyReads=0, anyMatches=0;
        for (const auto& run:r.displacements) {
            shiftedMatches+=run.sourceMatches;
            for (DWORD at=run.first;at<=run.last;++at) {
                const auto immediate=initial[at].immediateQ;
                const auto it=retries.find(at);
                if (immediate==RepeatQ::Unavailable && it==retries.end()) continue;
                ++anyReads;
                if (immediate!=RepeatQ::Unavailable) ++immediateReads;
                if (immediate==RepeatQ::Match) ++immediateMatches;
                bool recoveryMatch=false;
                if (it!=retries.end()) {
                    ++recoveryReads;
                    const auto expected=BurnFidelity::Extract(reference[at]);
                    recoveryMatch=std::any_of(it->second.begin(),it->second.end(),[&](const PW& pw) {
                        return BurnFidelity::Extract(pw)==expected;
                    });
                    if (recoveryMatch) ++recoveryMatches;
                }
                if (immediate==RepeatQ::Match || recoveryMatch) ++anyMatches;
            }
        }
        out<<"Shifted Q matching the "<<ReferenceLabel()<<" at the reported address: "<<shiftedMatches<<" / "<<r.displacedQ<<'\n';
        if (anyReads) {
            out<<"Shifted sectors with at least one Q reread matching the "<<ReferenceLabel()<<" at the requested address: "
               <<anyMatches<<" / "<<anyReads<<" with readable rereads.\n";
            if (immediateReads) out<<"  Immediate P-W repeats: "<<immediateMatches<<" / "<<immediateReads<<" sectors\n";
            if (recoveryReads) out<<"  Recovery passes: "<<recoveryMatches<<" / "<<recoveryReads<<" sectors\n";
        } else out<<"No readable Q rereads for shifted sectors.\n";
    }
    out<<"Diagnostic only. Original errors and same-LBA comparisons are unchanged.\n";
}

void Check::Finish(std::ostream& out) {
    auto& r=result;
    const bool complete=r.execution==SubchannelBurnResult::Execution::Completed;
    const int readable=r.validQCrc+r.invalidQCrc;
    r.qCrcValidPercent=readable ? 100.0*r.validQCrc/readable : 0;
    r.complete=complete && r.totalSampled==r.planned && readable==r.planned &&
        r.validatedPW==r.planned && !r.tracksMissingPositions &&
        !r.unresolved && !r.unstableRW && !r.unstableP;
    r.subchannelBurned=r.rwDataPresent>0;

    out<<"\n=== Subchannel content ===\n"
       <<"Media: "<<(r.mediaTypeName.empty() ? "unknown" : r.mediaTypeName)
       <<"\nScan: "<<(r.fullScan ? "full" : "quick")<<" | Readable P-W: "<<readable<<" / "<<r.planned
       <<" planned | Audio sectors: "<<r.audioSectors
       <<"\nFailed reads: "<<r.readFailures<<" | Zero-filled responses: "<<r.emptySubchannel
       <<"\nOriginal valid Q CRC: "<<r.validQCrc<<" / "<<readable
       <<"\nOriginal valid Q positions: "<<r.validMsfTiming<<" | Valid metadata: "<<r.metadata
       <<"\nQ timing/layout errors: "<<r.timingErrors;
    if (complete) out<<" initial / "<<r.remainingTimingErrors<<" remaining";
    if (!complete || r.validatedPW!=r.planned)
        out<<"\nPartial content assessment: "<<r.validatedPW<<" / "<<r.planned<<" planned sectors Q-validated";
    if (r.validatedPW) {
        out<<"\nP matches expected pause/play state: "<<r.pChannelCorrect<<" / "<<r.validatedPW<<" Q-validated sectors"
           <<"\nUnconfirmed P repeats: "<<r.unstableP
           <<"\nRepeated nonzero R-W sectors: "<<r.rwDataPresent<<" | Unconfirmed repeats: "<<r.unstableRW
           <<"\nCD+G graphics: "<<(r.cdgPacketsFound ? "structure detected" : "unconfirmed")
           <<" ("<<r.cdgPacketsFound<<" repeated packs, parity not tested)\n";
    } else out<<"\nP, R-W and CD+G not assessed (no Q-validated sectors).\n";
    if (r.formattedQVerified) out<<"Fallback Q timing readable. Raw P-W coverage remains incomplete.\n";
    out<<"\n=== Burn fidelity (original reads only) ===\n";
    if (!r.referenceLoaded) {
        r.fidelity="NOT COMPARED - no original SUB selected.";
    } else {
        const bool different=r.exactMatches!=r.compared;
        const bool missingTiming=r.timingExcludedQ || r.sourceTracksMissingPositions;
        r.verified=r.fullScan && r.complete && r.compared==r.audioSectors && !different && !r.affected &&
            !missingTiming && !r.sourceLayoutErrors && !r.sourceCrcErrors;
        if (r.compared!=r.planned) r.fidelity=different
            ? "INCOMPLETE - MISMATCH observed in readable sectors. Some coverage is missing."
            : "INCOMPLETE - insufficient raw comparison coverage.";
        else if (!complete) r.fidelity=different
            ? "INCOMPLETE - MISMATCH observed in original reads. Q analysis interrupted."
            : "INCOMPLETE - original reads match. Q analysis interrupted.";
        else if (different) r.fidelity=preparedStream ? "MISMATCH - first P-W reads differ from the prepared stream." :
            "MISMATCH - original P-W differs from the source SUB.";
        else if (missingTiming) r.fidelity="UNCONFIRMED - insufficient track timing evidence.";
        else if (!r.complete || r.affected) r.fidelity="UNCONFIRMED - initial bytes match but readback has anomalies.";
        else if (r.verified) r.fidelity=preparedStream ? "VERIFIED - every first P-W read matches the prepared stream." :
            "VERIFIED - every original P-W sector matches the source SUB.";
        else r.fidelity="SAMPLED MATCH - use a full scan for verification.";
        auto matches=[&](const char* channel,int count) {
            out<<channel<<" match: "<<count<<" / "<<r.compared;
            if (r.compared) out<<" ("<<std::fixed<<std::setprecision(4)<<100.0*count/r.compared<<"%)";
            out<<'\n';
        };
        matches("P",r.pMatches);
        matches("Q",r.qMatches);
        matches("R-W",r.rwMatches);
        out<<"Q mismatches by CRC status: "<<r.compared-r.qMatches
           <<"\n  Invalid "<<ReferenceLabel()<<" only: "<<r.sourceOnlyBadCrc
           <<"\n  Invalid readback only: "<<r.readOnlyBadCrc
           <<"\n  Both invalid: "<<r.bothBadCrc
           <<"\n  Both valid: "<<r.bothValidCrc
           <<"\nIdentical Q with invalid CRC (included in matches): "<<r.identicalBadCrc<<'\n';
        out<<"Compared "<<r.compared<<" / "<<r.audioSectors<<" audio sectors. Q repairs excluded.\n";
    }
    r.verdict=r.subchannelBurned ? "SUBCHANNELS PRESENT" :
        r.validatedPW ? "Q PRESENT" : "SUBCHANNEL CONTENT UNCONFIRMED";
    r.verdict+=!r.referenceLoaded ? " | NO SOURCE COMPARISON" :
        preparedStream ? (r.verified ? " | PREPARED STREAM VERIFIED" : " | PREPARED STREAM NOT VERIFIED") :
        r.verified ? " | EXACT COPY VERIFIED" : " | EXACT COPY NOT VERIFIED";
    WriteSummary(out);
}

static const char* ExecutionText(const SubchannelBurnResult& r) {
    using Execution=SubchannelBurnResult::Execution;
    switch (r.execution) {
    case Execution::Completed:
        if (!r.HasRawPW()) return "FAILED - no readable raw P-W sectors";
        return r.complete ? "COMPLETED" : "COMPLETED WITH UNRESOLVED CHECKS";
    case Execution::Cancelled: return "CANCELLED by user";
    case Execution::Aborted: return "ABORTED after consecutive failed or empty raw P-W reads";
    case Execution::Failed: return "FAILED during Q analysis";
    case Execution::NotStarted: return "NOT STARTED";
    }
    return "UNKNOWN";
}

// Two decimal places can round a few missing sectors on a long CD to 100%.
static int CoveragePrecision(int count,int total) {
    if (count<=0 || count>=total) return 2;
    return std::min(count,total-count)*20000LL<=total ? 4 : 2;
}

void Check::WriteQEvidence(std::ostream& dest,bool detailed) const {
    const auto& r=result;
    const int validated=r.ValidatedQ();
    std::ostringstream out;
    out<<std::left<<std::fixed;
    auto row=[&](const char* label) -> std::ostream& {
        return out<<'\n'<<std::setw(25)<<label;
    };
    auto percent=[&](int count,int total,int precision) {
        if (!total) out<<"NO DATA";
        else out<<std::setprecision(precision)<<100.0*count/total<<"% ("<<count<<" / "<<total<<")";
    };
    out<<"\n\nValidated Q at the requested address";
    if (detailed) out<<"\nIncludes clean reads and accepted reread pairs. Inferred repairs are excluded.";
    row("Validated Q fidelity");
    if (!r.referenceLoaded) out<<"NOT COMPARED";
    else if (!validated) out<<"NO VALIDATED Q";
    else percent(r.validatedQMatches,validated,4);
    row("Validated Q coverage");
    percent(validated,r.planned,CoveragePrecision(validated,r.planned));
    if (r.timingExcludedQ) row("Excluded for timing")<<r.timingExcludedQ<<" sectors";
    if (r.referenceLoaded) {
        row(preparedStream ? "Prepared Q integrity" : "Source SUB integrity")<<(r.sourceCrcErrors || r.sourceLayoutErrors ?
            "QUESTIONABLE" : r.sourceTracksMissingPositions ? "INSUFFICIENT TIMING" : "NO Q PACKET ERRORS DETECTED");
        if (r.sourceTracksMissingPositions) row(preparedStream ? "Untimed prepared tracks" : "SUB tracks lack timing")<<r.sourceTracksMissingPositions;
        if (preparedStream) row("Prepared Q CRC errors")<<r.sourceCrcErrors;
        else if (detailed) out<<"\nSource SUB CRC errors: "<<r.sourceCrcErrors<<" (entire file)";
        else if (r.sourceCrcErrors) row("Source SUB CRC errors")<<r.sourceCrcErrors<<" (entire file)";
        if (r.sourceLayoutErrors) row(preparedStream ? "Prepared layout errors" : "SUB timing/layout errors")
            <<r.sourceLayoutErrors<<(preparedStream ? " (entire stream)" : " (entire file)");
        if (r.identicalBadCrc) row("Shared bad Q CRCs")<<r.identicalBadCrc<<" (first reads)";
        if (r.invalidSourceQDifferences) row(preparedStream ? "Diffs vs bad prepared Q" : "Q diffs vs invalid SUB")<<r.invalidSourceQDifferences;
        if (r.restoredQMatches) row(preparedStream ? "Stream matches on retry" : "Q matched SUB on retry")
            <<r.restoredQMatches<<(r.restoredQMatches==1 ? " sector" : " sectors");
        if (r.unconfirmedQDifferences) row("Unconfirmed Q diffs")<<r.unconfirmedQDifferences;
        if (validated>r.invalidSourceQDifferences+r.unconfirmedQDifferences) {
            const bool recordable=r.Recordable();
            out<<(recordable ? "\nConfirmed burn differences" : "\nConfirmed disc differences")
               <<" ("<<(r.mediaTypeName.empty() ? "disc" : r.mediaTypeName)<<(preparedStream ? " vs prepared P-W" : " vs SUB");
            if (!r.fullScan) out<<", sample";
            if (r.execution!=SubchannelBurnResult::Execution::Completed) out<<", partial";
            out<<")";
            row("  Q differences")<<r.confirmedQDifferences;
            if (r.confirmedLayoutDifferences)
                row("  Of these, layout")<<r.confirmedLayoutDifferences<<" (track, index or relative time)";
            row("  Other channels")<<"P "<<r.repeatedPDifferences<<" | R-W "<<r.repeatedRWDifferences;
        } else row("Confirmed differences")<<"NOT ASSESSED";
        if (detailed)
            out<<"\nConfirmed counts require repeat agreement and a valid "<<ReferenceLabel()<<" Q. Channels can overlap."
               <<"\nA repeatable difference establishes a disc/"<<ReferenceName()<<" discrepancy. Its cause is unknown.";
    }
    dest<<out.str();
}

void Check::WriteConsole(std::ostream& dest) const {
    const auto& r=result;
    const bool finished=r.execution==SubchannelBurnResult::Execution::Completed;
    const bool cancelled=r.execution==SubchannelBurnResult::Execution::Cancelled;
    const int readable=r.validQCrc+r.invalidQCrc;
    const int inferred=r.singleBit+r.multiBit;
    const bool present=r.subchannelBurned || r.validatedPW>inferred;
    const bool different=r.exactMatches!=r.compared;
    std::ostringstream out;
    out<<std::left<<std::fixed;
    auto row=[&](const std::string& label) -> std::ostream& {
        return out<<'\n'<<std::setw(25)<<label;
    };
    constexpr auto rule="==========================================================";
    out<<'\n'<<rule<<"\n             SUBCHANNEL VERIFICATION RESULT\n"<<rule;
    row("Scan status")<<ExecutionText(r);
    row(r.fullScan ? "Sector coverage (full)" : "Sector coverage (quick)")<<readable<<" / "<<r.planned;
    if (r.planned) out<<" ("<<std::setprecision(CoveragePrecision(readable,r.planned))<<100.0*readable/r.planned<<"%)";
    if (r.totalSampled<r.planned) row("Sectors not attempted")<<r.planned-r.totalSampled;
    if (r.recoveryPasses) row("Recovery passes")<<r.recoveryPasses<<" completed";
    if (!readable && r.validatedPW) row("Raw P-W source")<<"REREADS ONLY";
    row("Subchannels present")<<(present ? "YES" : "UNCONFIRMED");
    row("R-W content detected")<<(r.subchannelBurned ? "YES" : !r.complete ? "UNCONFIRMED" :
        r.fullScan ? "NONE OBSERVED" : "NONE IN SAMPLE");
    row("CD+G graphics")<<(r.cdgPacketsFound ? "STRUCTURE ONLY (parity untested)" : "UNCONFIRMED");
    if (r.IncorrectPStates()) row("Incorrect P states")<<r.IncorrectPStates();
    if (r.unstableP) row("Unconfirmed P repeats")<<r.unstableP;
    if (r.unstableRW) row("Unconfirmed R-W repeats")<<r.unstableRW;
    if (r.formattedQVerified) row("Formatted Q timing")<<"READABLE (fallback probe)";
    out<<"\n\nFirst-read P-W comparison";
    row(preparedStream ? "Prepared P-W match" : "Original SUB match");
    if (!r.referenceLoaded) out<<"NOT COMPARED";
    else if (!r.compared) out<<(r.totalSampled ? "NO READABLE FIRST READS" : "NOT ATTEMPTED");
    else out<<std::setprecision(4)<<100.0*r.exactMatches/r.compared<<"% ("<<r.exactMatches<<" / "<<r.compared<<")";
    row(preparedStream ? "Exact stream verified" : "Exact copy verified")<<(!r.referenceLoaded ? "NOT CHECKED" : r.verified ? "YES" : "NO");
    WriteQEvidence(out,false);

    out<<"\n\nDrive readback (Q channel)";
    row("  Valid first reads")<<r.RawQ()-r.recovered;
    if (r.invalidQCrc) row("  First-read CRC errors")<<r.invalidQCrc;
    if (r.readFailures || r.emptySubchannel) row("  Failed / empty reads")<<r.readFailures<<" / "<<r.emptySubchannel;
    row("  Recovered by rereads")<<r.recovered;
    row("  Inferred repairs")<<inferred;
    if (finished) {
        row("  Unresolved")<<r.unresolved;
        if (r.tracksMissingPositions) row("  Tracks missing timing")<<r.tracksMissingPositions;
    } else row("  Unconfirmed at stop")<<r.totalSampled-r.validatedPW;
    if (r.displacedQ) {
        std::map<int,int> counts;
        for (const auto& run:r.displacements) counts[run.frames]+=int(run.last-run.first+1);
        out<<"\nDisplacement detected";
        for (const auto& [frames,count]:counts)
            row("  "+std::string(frames>0 ? "+" : "")+std::to_string(frames)+
                (std::abs(frames)==1 ? " frame" : " frames"))<<count<<" sectors";
        if (r.referenceLoaded) {
            int shifted=0;
            for (const auto& run:r.displacements) shifted+=run.sourceMatches;
            row(preparedStream ? "  Shifted stream matches" : "  Q matches shifted SUB")<<shifted<<" / "<<r.displacedQ;
        }
        row(finished ? "  Recovery success" : "  Recovered before stop")
            <<std::setprecision(CoveragePrecision(r.recoveredDisplacedQ,r.displacedQ))
            <<100.0*r.recoveredDisplacedQ/r.displacedQ<<"% ("
            <<r.recoveredDisplacedQ<<" / "<<r.displacedQ<<")";
    }
    out<<"\n\nFINAL ASSESSMENT\n";
    if (r.subchannelBurned) out<<"Subchannels are present. Repeated reads confirmed R-W data.\n";
    else if (present) out<<"Q data is present.\n";
    else out<<"Raw subchannel content could not be confirmed.\n";
    if (cancelled) {
        out<<"Verification was cancelled.";
        if (r.compared && !different) out<<" All compared sectors matched.";
        out<<'\n';
    }
    if (r.referenceLoaded && r.ValidatedQ() && !r.verified) {
        if (r.validatedQMatches==r.ValidatedQ())
            out<<"All validated Q packets matched the "<<ReferenceName()<<" at the requested address.\n";
        else if (r.invalidSourceQDifferences==r.ValidatedQ()-r.validatedQMatches)
            out<<"All validated Q differences involved suspect "<<ReferenceLabel()<<" packets.\n";
        if (r.confirmedLayoutDifferences)
            out<<"The disc and "<<ReferenceName()<<" have different track, index or elapsed timing.\n";
        if (r.confirmedQDifferences)
            out<<"Repeated reads confirm a Q difference. Its cause is unknown.\n";
        else if (r.repeatedPDifferences || r.repeatedRWDifferences)
            out<<"Repeated differences were confined to "
               <<(r.repeatedPDifferences && r.repeatedRWDifferences ? "P and R-W" :
                    r.repeatedPDifferences ? "P" : "R-W")<<".\n";
    }
    if (r.timingExcludedQ) out<<"Sectors without enough track timing evidence were excluded from Q comparison.\n";
    if (!r.referenceLoaded) out<<"No original SUB was selected for comparison.\n";
    else if (r.verified) out<<(preparedStream ? "The subchannels match the prepared write stream exactly.\n" :
        "The subchannels match the original SUB exactly.\n");
    else if (different) {
        const int count=r.compared-r.exactMatches;
        out<<count<<(count==1 ? " original read differed" : " original reads differed")<<" from the "<<ReferenceName()<<".\n"
           <<"An exact reproduction could not be established.\n";
    } else if (!cancelled) {
        if (!r.compared) out<<"No original reads were available for comparison.\n";
        else if (!finished) out<<"The compared sectors matched, but verification stopped early.\n";
        else if (r.compared<r.planned) out<<"Only the readable sectors could be compared. Those matched.\n";
        else if (!r.complete || r.affected || r.sourceTracksMissingPositions || r.timingExcludedQ) {
            out<<(preparedStream ? "First reads matched. The exact write stream could not be verified.\n" :
                "The original bytes matched. An exact copy could not be verified.\n");
            if (r.tracksMissingPositions) out<<"Too few Q positions to confirm track timing.\n";
            if (r.unstableP || r.unstableRW)
                out<<(r.unstableP && r.unstableRW ? "P and R-W" : r.unstableP ? "P" : "R-W")
                   <<" repeats were not confirmed.\n";
            if (r.identicalBadCrc) out<<"The "<<ReferenceName()<<" and readback share invalid Q checksums.\n";
            if (r.unresolved) out<<"Some Q packets remain unresolved.\n";
            if (r.recovered || inferred) out<<"Some Q packets required rereads or inferred repairs.\n";
        } else out<<"The sample matched. Use a full scan to verify the copy.\n";
    }
    if (r.subchannelBurned || different) out<<"Preserve raw subchannels.\n";
    else if (!r.complete) out<<"Do not skip subchannel extraction based on this result.\n";
    dest<<out.str()<<rule<<'\n';
}

void Check::WriteSummary(std::ostream& out) const {
    const auto& r=result;
    const bool complete=r.execution==SubchannelBurnResult::Execution::Completed;
    const int readable=r.validQCrc+r.invalidQCrc;
    out<<"\n=== Subchannel check summary ===\nScan execution: "<<ExecutionText(r);
    out<<"\nSector coverage ("<<(r.fullScan ? "full" : "quick")<<"): "<<readable<<" / "<<r.planned
       <<" planned sectors readable";
    if (r.planned) out<<" ("<<std::fixed<<std::setprecision(CoveragePrecision(readable,r.planned))
                      <<100.0*readable/r.planned<<"%)";
    if (r.totalSampled<r.planned) out<<"\nSectors not attempted: "<<r.planned-r.totalSampled;
    if (!readable && r.validatedPW) out<<"\nRaw P-W source: REREADS ONLY";
    out<<"\nRecovery passes: ";
    if (!r.recoveryPasses && !r.affected && complete) out<<"not needed";
    else if (!r.recoveryPasses && r.totalSampled<r.planned) out<<"not started";
    else {
        out<<r.recoveryPasses<<" / "<<CopyQRecovery::PassCount<<" completed";
        if (complete && r.recoveryPasses<CopyQRecovery::PassCount) out<<" (no further passes needed)";
    }
    out<<"\n\nBurn fidelity: "<<r.fidelity<<'\n';
    WriteComparison(out);
    if (r.referenceLoaded) {
        if (r.compared)
            out<<"Exact P-W sector matches: "<<r.exactMatches<<" / "<<r.compared<<" ("
               <<std::fixed<<std::setprecision(4)<<100.0*r.exactMatches/r.compared<<"% of compared sectors)\n";
        else out<<"Exact P-W sector matches: "<<(r.totalSampled ? "no readable first reads" : "no sectors attempted")<<'\n';
    }
    WriteQEvidence(out,true);
    out<<'\n';
    if (!complete) out<<"Q analysis incomplete. ";
    else if (r.unresolved || r.tracksMissingPositions) out<<"Q analysis finished with unresolved checks.\n  ";
    else out<<"Q analysis complete. ";
    const int inferred=r.singleBit+r.multiBit;
    const int readValid=r.RawQ();
    if (r.totalSampled) {
        out<<readValid<<" / "<<r.totalSampled<<" attempted sectors had valid Q without CRC inference.\n"
           <<"  Valid on first read: "<<readValid-r.recovered<<" | Recovered by matching rereads: "<<r.recovered
           <<"\n  Inferred CRC repairs: "<<inferred<<" ("<<r.singleBit<<" single-bit, "<<r.multiBit<<" multi-bit)";
        if (complete) {
            out<<" | Unresolved: "<<r.unresolved<<'\n';
            if (r.unresolved) {
                out<<"  Unresolved CRC errors: "<<r.remainingCrcErrors
                   <<" | Unresolved timing/layout errors: "<<r.remainingTimingErrors<<'\n';
                const int other=r.unresolved-r.remainingCrcErrors-r.remainingTimingErrors;
                if (other) out<<"  Other unresolved Q sectors (missing or disputed reads): "<<other<<'\n';
            }
        } else out<<" | Unconfirmed at interruption: "<<r.totalSampled-r.validatedPW<<'\n';
    } else out<<"No sectors attempted.\n";
    if (r.tracksMissingPositions) out<<"Tracks with insufficient Q positions: "<<r.tracksMissingPositions<<'\n';
    if (r.displacedQ) {
        std::set<int> offsets;
        for (const auto& run:r.displacements) offsets.insert(run.frames);
        out<<"Detected Q displacement:";
        for (int frames:offsets) out<<" "<<(frames>0 ? "+" : "")<<frames;
        out<<" frames\nDisplacement recovery"<<(complete ? "" : " before interruption")<<": "
           <<r.recoveredDisplacedQ<<" / "<<r.displacedQ<<" ("<<std::fixed
           <<std::setprecision(CoveragePrecision(r.recoveredDisplacedQ,r.displacedQ))
           <<100.0*r.recoveredDisplacedQ/r.displacedQ<<"%) by matching rereads\n";
    }
    out<<'\n';
    if (r.IncorrectPStates()) out<<"Incorrect P states: "<<r.IncorrectPStates()<<'\n';
    if (r.unstableP) out<<"Unconfirmed P repeats: "<<r.unstableP<<'\n';
    if (r.unstableRW) out<<"Unconfirmed R-W repeats: "<<r.unstableRW<<'\n';
    if (r.subchannelBurned)
        out<<"R-W content: DETECTED | Sectors with repeated nonzero R-W data: "<<r.rwDataPresent<<".\n";
    else if (!r.complete) out<<"R-W content: UNCONFIRMED\n";
    else out<<"R-W content: No R-W activity observed in "<<(r.fullScan ? "the audio program area." :
        "the sampled windows. This sampling result cannot establish absence elsewhere.")<<'\n';
    out<<"CD+G graphics: "<<(r.cdgPacketsFound ? "STRUCTURE DETECTED (parity not tested)" : "UNCONFIRMED")
       <<"\n\nFINAL VERDICT: "<<r.verdict<<'\n';
    if (r.subchannelBurned || (r.referenceLoaded && r.exactMatches!=r.compared))
        out<<"Recommendation: Preserve raw subchannels.\n";
    else if (!r.complete) out<<"Recommendation: Do not skip subchannel extraction based on this result.\n";
}
}
