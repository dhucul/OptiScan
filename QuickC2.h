#pragma once
#include <algorithm>
#include "ScsiTypes.h"
#include "ScanTelemetry.h"
#include "ScanQualityRating.h"

namespace QuickC2 {
// READ CD reports suspect audio bytes. A D8 block count and the optional
// MMC summary are independent consistency checks, never extra pointers.
struct Event {
    DWORD lba = 0, sectors = 1; // Validation cache reads may span multiple sectors.
    int track = 0;
    int pointers = 0;
    bool readable = false, medium = false, recovered = false, retryFault = false;
    C2ReadTrace trace;

    void Classify() {
        for (int i=0; i<trace.attempts; ++i) {
            const auto& cmd=trace.commands[i];
            if (cmd.ok) {
                recovered |= cmd.key==1;
                // A second form can replace the first buffer. Preserve the
                // strongest observation without counting the sector twice.
                if (cmd.pointers!=pointers) trace.conflictingCounters=true;
                pointers=(std::max)(pointers,cmd.pointers);
            } else {
                medium |= !cmd.shortTransfer && cmd.key==3;
                const bool unsupported=!cmd.shortTransfer && cmd.key==5 &&
                    (cmd.asc==0x20 || cmd.asc==0x24) && cmd.ascq==0;
                retryFault |= readable && !unsupported;
            }
        }
        // A raw command count must never override the per-position review.
        if (trace.recheck!=C2ReadTrace::Recheck::None) pointers=trace.counted;
    }

    bool Flagged() const {
        return !readable || pointers || recovered || retryFault || trace.conflictingCounters || trace.ChangedFormat();
    }
    const char* Status() const {
        if (!readable) return medium ? "Medium read failure" : "Read unavailable";
        switch (trace.recheck) {
        case C2ReadTrace::Recheck::SameAudio: return "MMC conflict - compact recheck";
        case C2ReadTrace::Recheck::DifferentAudio: return "MMC conflict - audio changed";
        case C2ReadTrace::Recheck::Unavailable: return "MMC conflict - recheck unavailable";
        default: break;
        }
        if (trace.conflictingCounters) return "Counters disagree";
        if (retryFault) return "Read after command fault";
        if (trace.ChangedFormat()) return "C2 format changed";
        if (recovered) return "Drive reported recovery";
        return pointers==1 ? "C2 pointer" : "C2 pointers";
    }
    int Priority() const {
        return !readable ? 3 : trace.conflictingCounters || retryFault || trace.ChangedFormat() ? 2 : pointers ? 1 : 0;
    }
};

// Use one evidence policy for quick, detailed and surface sweeps. Secure
// extraction uses the original bitmap and its own stricter acceptance rules.
template<class Drive>
Event ReadSweepSector(Drive& drive, DWORD lba, int track, BYTE* audio, int* c1 = nullptr) {
    Event event;
    event.lba=lba;
    event.track=track;
    C2ReadOptions options;
    options.trace=&event.trace;
    options.recheckMmc=true;
    BYTE key=0,asc=0,ascq=0;
    event.readable=drive.ReadSectorWithC2Ex(lba,audio,nullptr,event.pointers,
        nullptr,options,&key,&asc,&ascq,c1);
    event.Classify();
    return event;
}

// Only the independent comparison can confirm or disprove detection.
// A positive sweep alone is evidence of activity, never of accuracy.
enum class Reporting { Unknown, Inconclusive, Active, Confirmed, Unreliable };

inline const char* Name(Reporting state) {
    switch (state) {
    case Reporting::Confirmed: return "CONFIRMED";
    case Reporting::Active: return "ACTIVE";
    case Reporting::Unreliable: return "UNRELIABLE";
    default: return "INCONCLUSIVE";
    }
}

struct Evidence {
    // Keep the independent test outcome separate from the evidence we
    // ultimately use. A fresh comparison can retain an earlier result.
    Reporting validation = Reporting::Unknown, comparison = Reporting::Unknown;
    bool tested = false, reused = false, changedFormat = false;
    bool validationPointers = false, validationFault = false;
    std::vector<Event> validationEvents; // diagnostic commands, never sweep counts
    std::string validationNote;
    int requestedSpeed = 0;
    bool speedAccepted = false, completed = false;
    Diagnostics::HardwareSpeedEvidence speed;
    BalanceProbeEvidence probe;
    int mediaFailures = 0, otherFailures = 0, conflicts = 0, retries = 0, recoveredReads = 0;
    int unconfirmedPointers = 0, unconfirmedSectors = 0;
    int rechecked = 0, differentAudio = 0, unavailable = 0;
    DWORD readable = 0;
    std::vector<Event> events;
    // Contiguous measured windows only, split at data tracks and failed
    // reads. Durations are the exact number of sectors, including tails.
    std::vector<ScanQuality::C1Interval> intervals;
    bool ProbeWarning() const { return probe.ReadWarning() || !probe.recoveries.empty(); }
    bool ValidationRecovered() const {
        return std::any_of(validationEvents.begin(),validationEvents.end(),
            [](const Event& event) { return event.trace.Recovered(); });
    }
    bool ProbeConflict() const {
        return probe.mmc.Mismatch() || (probe.blocks>=0 && (probe.blocks>0)!=(probe.pointers>0));
    }
    bool HasActivity() const {
        if (probe.pointers && !ProbeConflict()) return true;
        return std::any_of(events.begin(), events.end(), [](const auto& e) {
            return e.readable && e.pointers && !e.retryFault && !e.trace.conflictingCounters &&
                !e.trace.ChangedFormat();
        });
    }
    bool IncompleteValidation() const { return tested && comparison==Reporting::Unknown; }
    Reporting ReportingForScan(bool pointers) const {
        if (validation==Reporting::Unreliable) return validation;
        if (conflicts || ProbeConflict() || changedFormat) return Reporting::Inconclusive;
        if (validation==Reporting::Confirmed && !IncompleteValidation() && !validationFault) return validation;
        if (pointers || probe.pointers || validationPointers || validation==Reporting::Active) return Reporting::Active;
        return Reporting::Inconclusive;
    }
    bool Limited() const {
        return otherFailures || conflicts || retries || ProbeWarning() || changedFormat ||
            validationFault || ValidationRecovered() || validation==Reporting::Unreliable;
    }
};
} // namespace QuickC2
