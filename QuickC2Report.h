#pragma once
#include "ScanResults.h"
#include "BuildInfo.h"
#include "ArtifactTransaction.h"
#include "InterruptHandler.h"
#include <fstream>
#include <iomanip>

namespace QuickC2 {
inline std::string Sense(BYTE key,BYTE asc,BYTE ascq) {
    std::ostringstream out;
    out<<std::hex<<std::uppercase<<std::setfill('0')<<std::setw(2)<<int(key)
       <<'/'<<std::setw(2)<<int(asc)<<'/'<<std::setw(2)<<int(ascq);
    return out.str();
}

inline std::string Sense(const C2ReadTrace::Command& cmd) {
    return Sense(cmd.key,cmd.asc,cmd.ascq);
}

inline const char* CommandStatus(const C2ReadTrace::Command& cmd) {
    if (cmd.shortTransfer) return "Short transfer";
    if (cmd.ok) return cmd.key==1 ? "Recovered" : "Read";
    switch (cmd.key) {
    case 2: return "Drive not ready";
    case 3: return "Medium error";
    case 4: return "Hardware error";
    case 5: return "Command rejected";
    case 6: return "Unit attention";
    case 11: return "Command aborted";
    default: return "Transport or command failure";
    }
}

inline std::string Position(DWORD lba) {
    std::ostringstream out;
    out<<std::setfill('0')<<std::setw(2)<<lba/4500<<':'<<std::setw(2)<<lba/75%60
       <<'.'<<std::setw(3)<<(lba%75*1000+37)/75;
    return out.str();
}

inline std::string SectorCount(DWORD count) {
    auto digits=std::to_string(count);
    for (auto end=digits.size(); end>3; end-=3) digits.insert(end-3,1,',');
    return digits;
}

// The sweep can confirm readability even when pointer detection is unverified.
inline void Summary(std::ostream& out,const BlerResult& result,const char* indent) {
    const auto& scan=result.blerScan ? *result.blerScan : *result.quickC2;
    const bool complete=scan.readable && scan.readable==result.totalSectors && !result.totalReadFailures;
    const auto reporting=scan.ReportingForScan(result.totalC2Errors!=0);
    const bool quiet=complete && !result.totalC2Errors && !scan.Limited() && !scan.recoveredReads;
    const auto flags=out.flags();
    const auto fill=out.fill(' ');
    out<<std::dec<<indent;
    if (scan.mediaFailures)
        out<<"[BAD] The drive could not read some audio sectors.\n";
    else if (!complete)
        out<<"[INCOMPLETE] The drive did not return all the audio.\n";
    else if (scan.conflicts || scan.ProbeConflict())
        out<<"[CAUTION] The drive returned conflicting C2 readings.\n";
    else if (reporting==Reporting::Unreliable)
        out<<"[CAUTION] The drive missed audio changes during C2 validation.\n";
    else if (scan.changedFormat)
        out<<"[CAUTION] The drive switched C2 formats during this scan.\n";
    else if (scan.validationFault)
        out<<"[CAUTION] A read problem limited C2 validation.\n";
    else if (result.totalC2Errors)
        out<<"[CAUTION] The drive flagged audio that needs checking.\n";
    else if (!quiet)
        out<<"[CAUTION] All sectors were read, but the drive reported a warning.\n";
    else
        out<<"[OK] All "<<SectorCount(scan.readable)<<" audio sectors were readable.\n";

    const auto label=[&](const char* name) -> std::ostream& {
        return out<<indent<<std::left<<std::setw(20)<<name<<std::right;
    };
    out<<indent<<'\n';
    if (!quiet)
        label("Sectors read")<<SectorCount(scan.readable)<<" of "<<SectorCount(result.totalSectors)<<'\n';
    label("Audio checked")<<Position(scan.readable)<<'\n';
    label("Read speed")<<(scan.requestedSpeed>0 ? std::to_string(scan.requestedSpeed)+"x" : "Maximum")
        <<" requested";
    if (!scan.speedAccepted) out<<" (failed or rejected)";
    if (scan.speed.Stable()) out<<", ~"<<scan.speed.ActualSpeed()<<"x reported\n";
    else out<<", actual speed unverified\n";
    label("Read failures")<<result.totalReadFailures<<'\n';
    label(scan.unconfirmedPointers ? "C2 pointers counted" : "C2 pointers");
    if (!scan.readable) out<<"No readings available\n";
    else if (quiet || (scan.unconfirmedPointers && !result.totalC2Errors)) out<<"0\n";
    else if (!result.totalC2Errors) out<<"0 reported in the sweep\n";
    else out<<result.totalC2Errors<<" in "<<result.totalC2Sectors
            <<(result.totalC2Sectors==1?" sector":" sectors")<<'\n';
    if (scan.unconfirmedPointers) {
        label("Unconfirmed C2")<<scan.unconfirmedPointers<<" in "<<scan.unconfirmedSectors
            <<(scan.unconfirmedSectors==1?" sector":" sectors")<<'\n';
        out<<indent<<"Unconfirmed pointers are excluded from totals, rates and clusters.\n";
    }
    if (scan.rechecked || scan.differentAudio || scan.unavailable) {
        label("Compact rechecks")<<scan.rechecked<<" matching audio, "<<scan.differentAudio
            <<" changed audio, "<<scan.unavailable<<" unavailable\n";
        if (scan.differentAudio)
            out<<indent<<"Audio changed on reread. Verify the affected sectors independently.\n";
    }
    out<<indent<<'\n';
    label("Drive C2 reporting")<<Name(reporting)<<'\n';
    if (reporting==Reporting::Confirmed) {
        if (quiet) out<<indent<<"[OK] No C2 pointers detected during this scan.\n";
        out<<indent<<(scan.reused ? "Previous validation" : "Validation on this disc")
           <<" matched C2 pointers to audio bytes\n"
           <<indent<<"that changed during independent reads.\n";
        if (quiet && !scan.reused)
            out<<indent<<"Those pointers appeared only in the separate validation reads.\n";
    } else if (reporting==Reporting::Unreliable) {
        out<<indent<<(scan.reused ? "Previous validation" : "Validation on this disc")
           <<" found changes without a C2 pointer.\n"
           <<indent<<"Do not rely on the pointer count. Verify by rereading.\n";
    } else if (reporting==Reporting::Active) {
        if (result.totalC2Errors) out<<indent<<"The drive returned C2 pointers during this scan.\n";
        else if (scan.probe.pointers) out<<indent<<"The preliminary read returned C2 pointers.\n";
        else out<<indent<<(scan.reused ? "Previous validation or scan" : "Validation on this disc")
                <<" detected C2 pointers.\n";
        out<<indent<<"Their accuracy has not been confirmed.\n";
    } else {
        out<<indent<<"This status does not assess the disc's condition.\n";
        if (quiet)
            out<<indent<<"Zero pointers alone can't show whether the drive would\n"
               <<indent<<"flag an audio error.\n";
        else
            out<<indent<<"OptiScan couldn't verify the drive's ability to flag errors.\n";
    }
    if (scan.tested && scan.reused)
        out<<indent<<"A fresh comparison was performed. Earlier evidence was retained.\n";
    if (!scan.validationNote.empty()) out<<indent<<scan.validationNote<<'\n';
    if (!quiet) {
        if (scan.mediaFailures)
            out<<indent<<"Prioritize a verified backup of the affected audio.\n";
        if (scan.otherFailures)
            out<<indent<<"Check the drive and connection before trying again.\n";
        if (scan.conflicts || scan.ProbeConflict())
            out<<indent<<"Counters disagree. The pointer total is uncertain.\n";
        if (result.totalC2Errors)
            out<<indent<<"A C2 pointer marks a suspect audio byte. It does not prove data loss.\n";
        if (scan.ProbeWarning() || scan.ValidationRecovered() || scan.retries || scan.recoveredReads ||
            result.totalC2Errors || scan.unconfirmedPointers)
            out<<indent<<"Use secure extraction and verify the affected audio.\n";
    }
    out.flags(flags);
    result.Advice().Print(out,indent);
    out.fill(fill);
}

inline void Details(std::ostream& out,const BlerResult& result,const char* indent) {
    const auto& scan=result.blerScan ? *result.blerScan : *result.quickC2;
    const auto& probe=scan.probe;
    const auto flags=out.flags();
    const auto precision=out.precision();
    out<<std::dec<<std::fixed<<std::setprecision(2);
    if (scan.ProbeWarning()) {
        out<<indent<<"Preliminary reads (outside scan totals)\n"
           <<indent<<"  Probe LBA "<<probe.lba<<": "<<probe.pointers<<(probe.pointers==1?" C2 pointer":" C2 pointers");
        if (probe.blocks>=0) out<<", D8 blocks "<<probe.blocks;
        if (probe.mmc.reported>=0) out<<", MMC summary "<<probe.mmc.reported<<", bitmap OR "<<probe.mmc.bitmapOr;
        if (scan.ProbeConflict()) out<<" [COUNTERS DISAGREE]";
        out<<'\n'<<indent<<"  Medium errors: "<<probe.mediumErrors
           <<" | Other command faults: "<<probe.faults.size()<<'\n';
        for (const auto& fault : probe.faults)
            out<<indent<<"  LBA "<<fault.at<<"  "<<(fault.shortTransfer ? "Short transfer" : "Command fault")
               <<"  sense "<<std::hex<<int(fault.key)<<'/'<<int(fault.asc)<<'/'<<int(fault.ascq)<<std::dec<<'\n';
        for (const auto& read : probe.recoveries)
            out<<indent<<"  "<<(read.phase==BalanceProbeEvidence::Phase::AudioForm ? "Audio format probe" : "C2 probe")
               <<" at LBA "<<read.at<<" recovered (sense "<<Sense(1,read.asc,read.ascq)<<").\n";
    }
    if (scan.ValidationRecovered()) {
        out<<indent<<"Recovered validation reads (outside scan totals)\n";
        for (const auto& event : scan.validationEvents) {
            for (int i=0;i<event.trace.attempts;++i) {
                const auto& cmd=event.trace.commands[i];
                if (cmd.ok && cmd.key==1)
                    out<<indent<<"  "<<(cmd.AudioOnly() ? "Validation cache read" : "Validation sample")
                       <<" at LBA "<<event.lba<<" recovered (sense "<<Sense(cmd)<<").\n";
            }
        }
    }

    if (scan.readable) {
        if (scan.recoveredReads)
            out<<indent<<"  Included from recovered reads: "<<result.recoveredC2Errors
               <<(result.recoveredC2Errors==1?" pointer":" pointers")<<" in "<<result.recoveredC2Sectors
               <<(result.recoveredC2Sectors==1?" sector\n":" sectors\n");
        if (result.totalC2Errors) {
            out<<indent<<"Average: "<<result.avgC2PerSecond<<" pointers/sec of readable audio\n";
            out<<indent<<"Most pointers in one sector: "<<result.maxC2InSingleSector
               <<" at LBA "<<result.worstSectorLBA<<'\n';
            for (const auto& window : scan.intervals) {
                if (window.lba!=result.worstSecondLBA) continue;
                out<<indent<<"Peak interval: "<<window.errors*75.0/window.sectors<<" pointers/sec ("
                   <<window.errors<<" in "<<window.sectors<<(window.sectors==1?" sector":" sectors")<<" from LBA "<<window.lba<<")\n";
                break;
            }
        }
    }
    if (result.totalReadFailures)
        out<<indent<<"Medium errors: "<<scan.mediaFailures<<" | Device or transfer failures: "<<scan.otherFailures<<'\n';
    if (scan.recoveredReads) out<<indent<<"Recovered reads: "<<scan.recoveredReads<<'\n';
    if (scan.retries) out<<indent<<"Reads with command faults: "<<scan.retries<<'\n';
    if (scan.conflicts) out<<indent<<"Counter conflicts: "<<scan.conflicts<<'\n';
    if (result.consecutiveErrorSectors) {
        out<<indent<<"Longest run of sectors with C2 pointers or medium errors: "<<result.consecutiveErrorSectors<<'\n'
           <<indent<<"Clusters: "<<result.errorClusters.size()<<" | Largest span: "<<result.largestClusterSize<<" sectors\n";
        const auto& z=result.zoneStats;
        out<<indent<<"Flagged / observed by zone (pointers or medium errors)\n"
           <<indent<<"  Inner "<<z.innerErrors<<'/'<<z.innerSectors<<" | Middle "<<z.middleErrors<<'/'<<z.middleSectors
           <<" | Outer "<<z.outerErrors<<'/'<<z.outerSectors<<'\n'
           <<indent<<"Edge concentration: "<<(result.hasEdgeConcentration?"YES":"NO")
           <<" | Progressive pattern: "<<(result.hasProgressivePattern?"YES":"NO")<<'\n';
    }
    out.flags(flags);
    out.precision(precision);
}

inline void Preview(std::ostream& out,const Evidence& scan) {
    if (scan.events.empty()) return;
    // Bound the display only. A late failed read outranks earlier pointers.
    constexpr size_t limit=500;
    std::vector<const Event*> rows;
    rows.reserve(scan.events.size());
    for (const auto& event : scan.events) rows.push_back(&event);
    const size_t shown=(std::min)(limit,rows.size());
    std::partial_sort(rows.begin(),rows.begin()+shown,rows.end(),[](auto a,auto b) {
        if (a->Priority()!=b->Priority()) return a->Priority()>b->Priority();
        if (a->pointers!=b->pointers) return a->pointers>b->pointers;
        return a->lba<b->lba;
    });
    out<<"\n  Sectors with pointers, warnings or failures (showing "<<shown<<" of "<<rows.size();
    if (scan.mediaFailures || scan.otherFailures) out<<", failures first";
    out<<")\n";
    if (rows.size()>shown) out<<"  "<<rows.size()-shown<<" omitted here. The CSV includes all of these sectors.\n";
    out<<"  Track    Disc time      LBA  Pointers  Status\n";
    const auto flags=out.flags();
    out<<std::right;
    for (size_t i=0;i<shown;++i) {
        const auto& e=*rows[i];
        out<<std::setw(7)<<e.track<<"  "<<Position(e.lba)<<std::setw(9)<<e.lba
           <<std::setw(10)<<(e.readable ? std::to_string(e.pointers) : "--")<<"  "<<e.Status();
        if (e.trace.unconfirmed) out<<" ["<<e.trace.unconfirmed<<" unconfirmed]";
        for (int j=0;j<e.trace.attempts;++j) {
            const auto& cmd=e.trace.commands[j];
            if (!cmd.ok || cmd.key) out<<" ["<<CommandStatus(cmd)<<" "<<Sense(cmd)<<"]";
        }
        out<<'\n';
    }
    out.flags(flags);
}

inline bool WriteRows(std::ostream& out,const BlerResult& result,const Evidence& scan) {
    if (!scan.validationEvents.empty())
        out<<"# ValidationCommand rows show independent retries, recoveries and faults outside sweep totals.\n";
    out<<"# Intervals cover readable audio only. Sector rows list pointers, warnings and failures once per LBA.\n"
       <<"# Command rows retain individual attempts. Do not add them to the sector totals.\n"
       <<"# Sector PointerBits excludes UnconfirmedBits. Command rows show the raw result of each read.\n"
       <<"Record,DiscTime,Track,LBA,Sectors,PointerBits,PointersPerSecond,Status,Attempt,Flags,Sense,Blocks,MmcSummary,BitmapOr,UnconfirmedBits\n";
    out<<std::fixed<<std::setprecision(5);
    size_t track=0;
    for (const auto& w : scan.intervals) {
        if (g_interrupt.IsInterrupted() || !out) return false;
        while (track+1<result.tracks.size() && w.lba>=result.tracks[track+1].first) ++track;
        out<<"Interval,"<<Position(w.lba)<<',';
        if (track<result.tracks.size()) out<<result.tracks[track].number;
        out<<','<<w.lba<<','<<w.sectors<<','<<w.errors<<','
           <<w.errors*75.0/w.sectors<<(result.blerScan && w.sectors<75 ? ",Partial" : ",Measured")<<",,,,,,,\n";
    }
    auto commands=[&](const Event& e,const std::string& pos,bool validation) {
        for (int i=0;i<e.trace.attempts;++i) {
            const auto& cmd=e.trace.commands[i];
            out<<(validation ? "ValidationCommand," : "Command,")<<pos<<',';
            if (!validation) out<<e.track;
            out<<','<<e.lba<<','<<e.sectors<<',';
            if (cmd.ok && !cmd.AudioOnly()) out<<cmd.pointers;
            out<<",,"<<CommandStatus(cmd)<<','<<i+1<<",0x"<<std::hex<<int(cmd.flags)<<std::dec
               <<','<<Sense(cmd)<<',';
            if (cmd.blocks>=0) out<<cmd.blocks;
            out<<',';
            if (cmd.mmc.reported>=0) out<<cmd.mmc.reported<<','<<cmd.mmc.bitmapOr;
            else out<<',';
            out<<",\n";
        }
    };
    for (const auto& e : scan.events) {
        if (g_interrupt.IsInterrupted() || !out) return false;
        const auto pos=Position(e.lba);
        out<<"Sector,"<<pos<<','<<e.track<<','<<e.lba<<",1,";
        if (e.readable) out<<e.pointers;
        out<<",,"<<e.Status()<<",,,,,,,";
        if (e.readable) out<<e.trace.unconfirmed;
        out<<'\n';
        commands(e,pos,false);
    }
    for (const auto& e : scan.validationEvents) {
        if (g_interrupt.IsInterrupted() || !out) return false;
        commands(e,Position(e.lba),true);
    }
    return out.good();
}

// No partial output can replace the previous completed report.
inline bool Save(const BlerResult& result,const std::filesystem::path& target) {
    if (!result.quickC2 || result.aborted) return false;
    const auto& scan=*result.quickC2;
    if (!scan.completed || result.mediumChanged || g_interrupt.IsInterrupted()) return false;
    ArtifactTransaction transaction(target);
    std::ofstream out(transaction.Stage(target));
    if (!out) return false;
    out<<"# C2 Error Scan (Quick)\n";
    out<<BuildInfo::Current().csv;
    Summary(out,result,"# ");
    out<<"#\n# Assessment: "<<result.qualityRating<<"\n"
       <<"# Method: "<<result.measurementMethod<<" (single pass)\n"
       <<"# Validation: ";
    if (scan.tested) {
        out<<"tested this scan ("<<(scan.IncompleteValidation() ? "INCOMPLETE" : Name(scan.comparison))<<')';
        if (scan.reused) out<<", prior evidence retained";
    } else out<<(scan.reused ? "previous test" : "no applicable result");
    out<<"\n# Audio sectors read: "<<scan.readable<<" of "<<result.totalSectors<<"\n";
    Diagnostics::PrintQualitySpeed(out,"# ",scan.requestedSpeed,true,scan.speedAccepted);
    Details(out,result,"# ");
    if (!WriteRows(out,result,scan)) return false;
    out.close();
    return out.good() && !g_interrupt.IsInterrupted() && transaction.Commit();
}
} // namespace QuickC2
