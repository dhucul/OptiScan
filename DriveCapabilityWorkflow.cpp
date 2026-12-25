#define NOMINMAX
#include "MainMenu.h"
#include "LeadAreaToc.h"
#include "DriveSettingsGuard.h"
#include "DriveCapabilityParsing.h"
#include "PioneerVendor.h"
#include <algorithm>
#include <array>

namespace {
using Ranges = std::vector<std::pair<DWORD,DWORD>>;

// Format 0 has no session boundaries. Build a private candidate from the
// format 2 track/session and A2 records, then cross-check every descriptor
// against format 0 using the same validator as the lead-area diagnostic.
bool BoundSessions(ScsiDrive& drive, DiscInfo& disc) {
    std::vector<BYTE> full(16384);
    BYTE cdb[10]{0x43,0,2,0,0,0,0,BYTE(full.size()>>8),BYTE(full.size()),0};
    DWORD bytes=0;
    if (drive.MonitoredReadStopped() ||
        !drive.SendSCSIWithSense(cdb,10,full.data(),DWORD(full.size()),nullptr,nullptr,nullptr,true,10,&bytes)
        || bytes < 4 || bytes > full.size()) return false;
    const size_t length = DriveCapabilityParsing::ReadBE16(full.data())+2u;
    if (length <= 4 || length > bytes || (length-4)%11 || full[2]!=1 || !full[3] || full[3]>99)
        return false;

    disc.sessionCount = full[3];
    std::array<DWORD,100> ends{};
    const int first = disc.tracks.front().trackNumber;
    for (size_t i=4; i<length; i+=11) {
        const BYTE* p=full.data()+i;
        if ((p[1]>>4)!=1) continue;
        const int session=p[0], point=p[3];
        if (!session || session>disc.sessionCount) return false;
        if (point==0xa2) {
            const int frames=(p[8]*60+p[9])*75+p[10];
            if (frames<=150 || p[8]>99 || p[9]>=60 || p[10]>=75) return false;
            ends[session]=frames-150;
        } else if (point>=first && size_t(point-first)<disc.tracks.size()) {
            disc.tracks[point-first].session=session;
        }
    }
    for (auto& t : disc.tracks) {
        const DWORD end=ends[t.session];
        if (end<=t.startLBA) return false;
        t.endLBA=(std::min)(t.endLBA,end-1);
    }
    return LeadArea::CheckFullToc(std::span<const BYTE>(full.data(),length),disc).state ==
        LeadArea::TocState::Matched;
}

// A drive inspection needs only the program boundaries. Do not populate
// the source-disc cache, start a pregap scan, or attempt TOC repair here.
bool ReadAudioRanges(ScsiDrive& drive, Ranges& ranges, DWORD& leadOut) {
    BYTE cdb[10]{0x43,0,0,0,0,0,0,3,0x24,0};
    BYTE data[804]{};
    DWORD bytes = 0;
    if (!drive.SendSCSIWithSense(cdb,10,data,sizeof(data),nullptr,nullptr,nullptr,true,10,&bytes)
        || bytes < 20 || bytes > sizeof(data) || !data[2] || data[3] < data[2] || data[3] > 99)
        return false;
    const DWORD tracks = data[3]-data[2]+1;
    const DWORD length = 4+8*(tracks+1);
    if (bytes < length || DriveCapabilityParsing::ReadBE16(data)+2u != length ||
        data[length-6]!=0xaa) return false;
    const DWORD end = DriveCapabilityParsing::ReadBE32(data+length-4);
    if (!end || end > 450000) return false;
    DiscInfo disc;
    disc.leadOutLBA = end;
    bool needSessions = false;
    for (DWORD i=0; i<tracks; ++i) {
        const BYTE* td = data+4+8*i;
        const DWORD first = DriveCapabilityParsing::ReadBE32(td+4);
        const DWORD next = DriveCapabilityParsing::ReadBE32(td+12);
        if (td[2] != data[2]+i || first >= next || next > end) return false;
        auto& t=disc.tracks.emplace_back();
        t.trackNumber=td[2];
        t.startLBA=first;
        t.endLBA=next-1;
        t.isAudio=!(td[1]&4);
        t.hasPreemphasis=(td[1]&1)!=0;
        needSessions |= t.isAudio && next!=end;
    }
    const bool bounded = !needSessions || BoundSessions(drive,disc);
    for (const auto& t : disc.tracks) {
        if (!t.isAudio) continue;
        // Without session evidence only INDEX 01 is known for a nonfinal
        // track. Never use a speculative end as a seek or hardware target.
        const bool finalTrack = t.trackNumber==data[3];
        const DWORD last = finalTrack ? end-1 : (bounded ? t.endLBA : t.startLBA);
        ranges.emplace_back(t.startLBA,last);
        if (finalTrack) leadOut=end;
    }
    return true;
}
}

int OpticalDrive::RunDriveCapabilities() {
    DriveCapabilities caps;
    DriveCharacterization result;
    auto& drive = m_drive;
    const auto session = drive.OpenSession();
    auto initial = drive.ReadMediaIdentity();
    if (!drive.IsOpen() || !drive.ReadDriveMetadata(caps)) {
        if (!g_interrupt.IsInterrupted()) Console::Error("Unable to read a complete drive identity.\n");
        return 1;
    }
    caps.mediaPresent = drive.TestUnitReady();
    // Some drivers expose a generation only after the unit becomes ready.
    // Never adopt an identity partway through sampling an unverified disc.
    if (caps.mediaPresent && !initial) initial = drive.ReadMediaIdentity();
    caps.cdMedia = DriveCapabilityParsing::IsCDProfile(caps.currentMediaProfile);
    if (!caps.mediaPresent) caps.currentMediaType = "No ready media";
    else if (!caps.currentMediaProfile) caps.currentMediaType = "Unknown";

    BalanceProbeEvidence evidence;
    ScopedBalanceReads monitor(drive,caps.mediaPresent ? &evidence : nullptr);
    bool stale = false;
    auto current = [&] {
        if (g_interrupt.IsInterrupted()) return false;
        if (!stale && (!drive.IsOpen() || session != drive.OpenSession() || evidence.mediumChanged ||
            (initial && drive.ReadMediaIdentity() != initial))) {
            stale = true;
            Console::Error("Drive or disc changed. Discarding this inspection.\n");
        }
        return !stale && !g_interrupt.IsInterrupted();
    };
    if (!current()) return 1;
    Ranges audio;
    DWORD leadOut = 0;
    if (caps.mediaPresent && (caps.cdMedia || !caps.currentMediaProfile)) {
        caps.tocAvailable = ReadAudioRanges(drive,audio,leadOut);
        caps.audioPresent = !audio.empty();
        caps.cdMedia |= caps.tocAvailable;
        if (caps.tocAvailable && !caps.currentMediaProfile) caps.currentMediaType = "CD";
        if (current() && !caps.supportsCDText) {
            BYTE cdb[10]{0x43,0,5,0,0,0,0,0,4,0}, header[4]{};
            DWORD bytes = 0;
            caps.supportsCDText = drive.SendSCSIWithSense(cdb,10,header,sizeof(header),
                nullptr,nullptr,nullptr,true,10,&bytes) && bytes==sizeof(header) &&
                DriveCapabilityParsing::ReadBE16(header)>=2;
        }
    }
    if (!current()) return 1;
    const bool pioneer = PioneerVendor(drive).IsPioneerDrive();
    auto model = caps.model;
    for (auto& c : model) if (c>='a' && c<='z') c=char(c-'a'+'A');
    caps.pioneerBDR = pioneer && (model.find("BDR-") != std::string::npos ||
        model.find("BDR_") != std::string::npos);
    if (!current()) return 1;
    ScsiDrive::SpeedSnapshot savedSpeeds;
    DriveSettingsGuard speeds([&] {
        return !caps.speedRestoreFailed && drive.VerifyInspectionSpeeds(savedSpeeds,caps);
    });
    PioneerPureReadOffGuard raw(drive,pioneer && caps.audioPresent);
    if (pioneer && caps.audioPresent && !raw.engaged()) {
        Console::Error("Could not confirm Pioneer PureRead off for the audio tests.\n");
        raw.Restore();
        return 1;
    }
    QuickC2::Reporting reporting = QuickC2::Reporting::Unknown;
    auto inspect = [&]() -> bool {
        if (!current()) return false;
        if (caps.audioPresent) {
            Console::Info("Checking audio reads, C2 formats, subchannel and disc boundaries...\n");
            if (drive.Characterize(audio,leadOut,caps,result,current)) {
                caps.activeCDReadProbesPerformed = true;
                caps.supportsCDDA = true;
                caps.supportsRawRead |= result.readCdAudio;
                caps.supportsSubchannelRaw |= result.rawSubchannelFunctional;
                caps.supportsSubchannelQ = result.formattedQ;
                caps.supportsC2ErrorReporting = result.c2Functional;
                caps.supportsOverreadLeadIn = result.leadInReadableSectors > 0;
                caps.supportsOverreadLeadOut = result.leadOutReadableSectors > 0;
                if (result.c2Functional && current()) reporting = C2Profile(result.c2Mode);
            }
        }
        if (!current()) return false;
        savedSpeeds = drive.ReadDrivePerformance(caps,caps.cdMedia && result.readCdAudio);
        if (caps.speedRestoreFailed) return false;
        if (!current()) return false;
        if (caps.writesCDR && caps.mediaPresent && caps.cdMedia && !ProbeCDTextWritePaths(current))
            return false;
        if (!current()) return false;
        if (pioneer) PioneerVendor(drive).PrintCapabilitiesReport();
        if (!current()) return false;
        if (result.performed) {
            caps.hardwareTested = true;
            // Prefer a confirmed extent when earlier tracks have only a
            // trusted start address. This also gives FE/TE room to seek.
            const auto extent = std::find_if(audio.begin(),audio.end(),
                [](const auto& range) { return range.second>range.first; });
            const auto [first,last] = extent==audio.end() ? audio.front() : *extent;
            caps.qcheck = drive.SupportsQCheck(first,last);
            if (!current()) return false;
            caps.pioneerScan = pioneer && drive.SupportsPioneerScan(audio);
            if (!current()) return false;
            // Error scan preference must not suppress independent servo tests.
            caps.liteOn = !pioneer && drive.SupportsLiteOnScan(first,last,&evidence);
            if (caps.liteOn && current()) {
                caps.liteOnIntervals = drive.LiteOnScanMeasuresCu();
                caps.jitter = drive.SupportsLiteOnJitter(first,last,current);
            }
            if (!pioneer && current() && Cl99Servo::IsIhas124F(caps.model)) {
                caps.servoSnapshot=drive.ReadIhasServo(caps,current);
                if (caps.servoSnapshot->cleanupFailed) {
                    Console::Error((caps.servoSnapshot->detail+"\n").c_str());
                    return false;
                }
            } else if (caps.liteOn && current()) {
                caps.servo=drive.SupportsLiteOnFeTe(first,last,current);
            }
        }
        return current();
    };
    const bool complete = inspect();
    const bool pureReadRestored = raw.Restore();
    const bool speedsRestored = speeds.Finish();
    if (!pureReadRestored)
        Console::Error("Failed to restore Pioneer PureRead after inspection.\n");
    if (!speedsRestored)
        Console::Error("Could not verify restoration of the original drive speeds. Check speeds before continuing.\n");
    if (!pureReadRestored || !speedsRestored || !complete || !current()) return 1;
    bool warnings = false;
    if (result.performed) {
        // With no generation counter, check readiness again and retain any
        // unit attention seen by the transport, including during cleanup.
        if (!drive.TestUnitReady() || !current()) {
            Console::Error("The drive or disc became unavailable. No profile saved.\n");
            return 1;
        }
        if (initial) {
            result.profileSaved = SaveDriveCharacterizationProfile(result,current);
            if (!current()) return 1;
            drive.ApplyCharacterization(result);
        }
        warnings = !result.profileSaved || result.repeatFailed ||
            (result.readCdAudio && !result.stableRepeatedReads) ||
            (result.seekAttempted && !result.matchingSeekReread) ||
            result.c2Inconclusive || reporting == QuickC2::Reporting::Unreliable;
    } else if (caps.audioPresent) {
        warnings = true;
        Console::Warning("Audio tracks found, but active characterization failed. No profile saved.\n");
    }
    PrintDriveCapabilities(caps,result,reporting);
    if (result.performed) {
        PrintDriveCharacterization(result);
        if (!initial)
            Console::Warning("Cannot verify media identity. Observations were neither saved nor applied.\n");
        else if (!result.profileSaved)
            Console::Warning("Profile could not be cached. Check drive identification and profile storage.\n");
    } else if (!caps.audioPresent) {
        if (caps.mediaPresent && caps.cdMedia && !caps.tocAvailable)
            Console::Info("No valid table of contents was available for audio tests.\n");
        else if (caps.tocAvailable)
            Console::Info("The table of contents contains no audio tracks.\n");
        Console::Info("Drive information only. Load a readable audio CD for active audio tests.\n");
    }
    ScsiDrive::DisplayDriveRecommendations(caps,result);
    return warnings ? MenuOutcome::CompletedWithWarnings : 0;
}
