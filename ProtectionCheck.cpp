// Menu 19 samples audio CDs for patterns. A command failure alone cannot
// establish intent, and incomplete observations must never count as votes.
#define NOMINMAX
#include "ProtectionCheck.h"
#include "BuildInfo.h"
#include "ArtifactTransaction.h"
#include "BurnFidelity.h"
#include "C2Sampling.h"
#include "InterruptHandler.h"
#include "PioneerVendor.h"
#include "QualityScanPreparation.h"
#include "QuickC2Report.h"
#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>

namespace {
using Coverage = ProtectionCoverage;
using C2Sampling::AudioRanges;
using std::to_string;

void CheckLayout(const DiscInfo& disc, ProtectionCheckResult& result, bool validBounds) {
    auto& rows = result.indicators;
    std::ostringstream toc;
    if (disc.tocSignCorrected)
        rows.push_back({"Firmware", "Corrected signed TOC addresses. This correction has no score."});
    if (disc.tocRepaired) {
        toc << "Original TOC required " << (disc.tocLBAsRecovered ? "recovery" : "clamping") << ". ";
        for (const auto& raw : disc.rawTocEntries) {
            if (raw.originalStartLBA > 382499 || raw.originalEndLBA > 382499)
                toc << "Track " << raw.trackNumber << " raw LBAs " << raw.originalStartLBA
                    << '-' << raw.originalEndLBA << ". ";
        }
        if (disc.rawLeadOutLBA > 404999) toc << "Raw lead-out LBA " << disc.rawLeadOutLBA << ". ";
    }
    if (!disc.leadOutLBA || disc.leadOutLBA > 404999)
        toc << "Unusual lead-out LBA " << disc.leadOutLBA << ". ";
    int audio = 0, data = 0, emphasis = 0;
    bool firstSessionAudio = true;
    std::string gaps;
    int pairs = 0;
    const TrackInfo* previous = nullptr;
    for (const auto& track : disc.tracks) {
        if (track.trackNumber < 1 || track.trackNumber > 99 ||
            (previous && track.trackNumber <= previous->trackNumber))
            toc << "Invalid track number " << track.trackNumber << ". ";
        if (track.startLBA > 382499)
            toc << "Track " << track.trackNumber << " starts at LBA " << track.startLBA << ". ";
        if (track.startLBA > track.endLBA || track.endLBA >= disc.leadOutLBA ||
            (track.isAudio && track.session == 1 && disc.audioLeadOutLBA && track.endLBA >= disc.audioLeadOutLBA))
            toc << "Invalid bounds for track " << track.trackNumber << ". ";
        if (previous && track.startLBA <= previous->endLBA)
            toc << "Track " << track.trackNumber << " overlaps track " << previous->trackNumber << ". ";
        if (track.isAudio) {
            ++audio;
            emphasis += track.hasPreemphasis;
            firstSessionAudio &= track.session == 1;
            if (previous && previous->isAudio && track.session == previous->session &&
                track.startLBA > previous->endLBA) {
                ++pairs;
                const auto gap = track.startLBA - previous->endLBA - 1;
                if (gap > 2250)
                    gaps += "Gap before track " + to_string(track.trackNumber) + " is " +
                        to_string(gap / 75) + " seconds. ";
            }
        }
        else ++data;
        previous = &track;
    }
    const auto issues = toc.str();
    rows.push_back({"Illegal TOC", issues.empty() ? "No unusual entries found." : issues, !issues.empty(), 2});
    rows.push_back({"Sessions", to_string(disc.sessionCount) + " reported.", disc.sessionCount > 2, 1});

    const bool bookends = validBounds && audio && disc.sessionCount >= 2 && !disc.tracks.front().isAudio &&
        !disc.tracks.back().isAudio;
    std::string layout = to_string(audio) + " audio, " + to_string(data) + " data.";
    if (bookends) layout += " Data tracks at both ends of a multisession disc.";
    else if (validBounds && audio && data == 1 && disc.sessionCount == 2 && firstSessionAudio &&
        !disc.tracks.back().isAudio && disc.tracks.back().session == 2)
        layout += " Typical CD-Extra (Enhanced CD) layout.";
    if (data) layout += " Data contents were not inspected.";
    rows.push_back({"Data tracks", layout, bookends, bookends ? 2 : 0});
    rows.push_back({"Pre-emphasis", to_string(emphasis) + " of " + to_string(audio) + " audio tracks.",
        false, 0, audio ? Coverage::Complete : Coverage::Skipped});
    if (!validBounds || disc.tocRepaired || !pairs)
        rows.push_back({"Track gap", !validBounds ? "Unverified track boundaries." :
            disc.tocRepaired ? "Repaired track boundaries." :
            "No adjacent audio tracks in the same session.", false, 0, Coverage::Skipped});
    else
        rows.push_back({"Track gap", gaps.empty() ? "No same-session gap over 30 seconds." : gaps,
            !gaps.empty(), 1});
    result.layoutSummary = to_string(audio) + (audio == 1 ? " audio track" : " audio tracks");
    if (data) result.layoutSummary += ", " + to_string(data) + (data == 1 ? " data track" : " data tracks");
    result.layoutSummary += ", " + to_string(disc.sessionCount) +
        (disc.sessionCount == 1 ? " session." : " sessions.");
    if (validBounds && !std::any_of(rows.begin(), rows.end(), [](const auto& row) { return row.Scores(); }))
        result.layoutSummary += " No suspicious layout found.";
}

// Reuse the C2 scanner's validation of all original track bounds, including
// excluded data tracks. No clamped or unconfirmed pregap address is eligible.
bool Programs(const DiscInfo& disc, AudioRanges& ranges) {
    if ((disc.tocRepaired && !disc.tocLBAsRecovered) || !C2Sampling::Programs(disc, ranges)) return false;
    for (const auto& track : disc.tracks) {
        if (track.session < 1 || track.session > disc.sessionCount ||
            (track.isAudio && track.qIndexes && track.qIndexes->index01LBA < track.startLBA)) return false;
    }
    return true;
}

struct Scan {
    ScsiDrive& drive;
    Diagnostics::QualityMedium medium;
    BalanceProbeEvidence evidence;
    ProtectionCheckResult result;

    bool SameDisc() {
        if (!medium.Check(drive, evidence)) evidence.mediumChanged = true;
        return !evidence.mediumChanged;
    }
    bool Active() {
        return !g_interrupt.IsInterrupted() && SameDisc() && !g_interrupt.IsInterrupted();
    }

    void Record(const char* phase, DWORD at, const C2ReadTrace& trace) {
        // Silence may trigger a second command with different selection flags.
        // Matching successful replies are normal and need no warning.
        if (!trace.failures && !trace.Recovered() && !trace.conflictingCounters) return;
        for (int i = 0; i < trace.attempts; ++i) {
            const auto& c = trace.commands[i];
            std::ostringstream note;
            note << phase << " LBA " << at << ", command " << i + 1 << " (flags 0x"
                 << std::hex << int(c.flags) << ") " << QuickC2::CommandStatus(c) << " "
                 << QuickC2::Sense(c);
            result.readNotes.push_back(note.str());
        }
    }
};

bool ProbeC2(Scan& scan, const AudioRanges& ranges) {
    auto& e = scan.evidence;
    // If discovery hits a damaged sector, try a different known audio site.
    // Rejected commands alone do not justify repeated discovery attempts.
    std::set<DWORD> sites;
    for (auto [first, last] : ranges) {
        for (DWORD point : {2u, 1u, 3u}) {
            const DWORD at = first + (last - first) * point / 4;
            if (!sites.insert(at).second) continue;
            if (!scan.Active()) return false;
            const auto errors = e.mediumErrors;
            const bool supported = scan.drive.CheckBalanceC2Support(at, &e);
            if (!scan.Active()) return false;
            if (errors != e.mediumErrors)
                scan.result.readNotes.push_back("C2 probe LBA " + to_string(at) + ", " +
                    to_string(e.mediumErrors - errors) + " medium error(s), last " + QuickC2::Sense(3, e.asc, e.ascq));
            if (supported) {
                if (e.pointers || e.blocks > 0 || e.mmc.Mismatch())
                    scan.result.readNotes.push_back("C2 probe LBA " + to_string(at) + ", " +
                        to_string(e.pointers) + " pointers (excluded from sample totals)." +
                        (e.mmc.Mismatch() ? " Inconsistent MMC summary." : ""));
                return scan.drive.ActiveC2Mode() != C2Mode::NotSupported;
            }
            if (errors == e.mediumErrors || sites.size() >= 3) return false;
        }
    }
    return false;
}

enum class Read { Audio, MediumError, Unavailable };

struct AudioStats {
    std::map<DWORD, Read> samples;
    int recovered = 0;
    bool useC2 = false;
    int attempted = 0, readable = 0, medium = 0;
    int starts = 0, startErrors = 0, affectedTracks = 0;
    int interior = 0, interiorErrors = 0;
    int c2 = 0, pointers = 0, blocks = 0, conflicts = 0;
    bool d8 = false;
};

Read Sample(Scan& scan, DWORD at, AudioStats* c2) {
    std::array<BYTE, AUDIO_SECTOR_SIZE> audio{};
    C2ReadTrace trace;
    if (c2) {
        C2ReadOptions options;
        options.trace = &trace;
        int pointers = 0;
        const bool ok = scan.drive.ReadSectorWithC2Ex(at, audio.data(), nullptr, pointers, nullptr, options);
        scan.Record("C2", at, trace);
        if (!scan.Active()) return Read::Unavailable;
        if (ok && trace.lastSuccess >= 0 && trace.lastSuccess == trace.attempts - 1) {
            ++c2->c2;
            c2->pointers += pointers;
            c2->conflicts += trace.conflictingCounters;
            const auto blocks = trace.commands[trace.lastSuccess].blocks;
            if (blocks >= 0) {
                c2->d8 = true;
                c2->blocks += blocks;
            }
            return Read::Audio;
        }
    }
    // C2 and raw P-W are both optional. Only an unresolved medium error
    // on the plain audio command can enter the pattern comparison.
    const bool ok = scan.drive.ReadSectorAudioOnly(at, audio.data(), &trace);
    scan.Record("Audio", at, trace);
    if (ok) {
        // A successful silent response can still have failed its verification read.
        if (trace.lastSuccess != trace.attempts - 1) return Read::Unavailable;
        if (c2) scan.result.readNotes.push_back("Audio-only retry succeeded at LBA " + to_string(at) + ".");
        return Read::Audio;
    }
    if (!trace.attempts) return Read::Unavailable;
    for (int i = 0; i < trace.attempts; ++i) {
        const auto& c = trace.commands[i];
        if (c.ok || c.key != 3 || c.shortTransfer) return Read::Unavailable;
    }
    return Read::MediumError;
}

bool CollectAudio(Scan& scan, const AudioRanges& ranges, AudioStats& s) {
    s.useC2 = ProbeC2(scan, ranges);
    if (!scan.Active()) return false;
    for (const auto& f : scan.evidence.faults) {
        C2ReadTrace::Command cmd{0, false, f.key, f.asc, f.ascq};
        cmd.shortTransfer = f.shortTransfer;
        scan.result.readNotes.push_back("Discovery LBA " + to_string(f.at) + ", " +
            QuickC2::CommandStatus(cmd) + " " + QuickC2::Sense(cmd));
    }
    for (const auto& r : scan.evidence.recoveries)
        scan.result.readNotes.push_back("Discovery LBA " + to_string(r.at) +
            ", Recovered " + QuickC2::Sense(1, r.asc, r.ascq));

    for (auto [first, last] : ranges) {
        const DWORD length = last - first + 1;
        std::set<DWORD> sites;
        for (DWORD i = 0; i < 5 && i < length; ++i) {
            sites.insert(first + i);
            sites.insert(last - i);
        }
        for (DWORD i = 1; i <= 3; ++i) sites.insert(first + length * i / 4);
        for (const DWORD at : sites) {
            if (!scan.Active()) return false;
            s.samples.emplace(at, Sample(scan, at, s.useC2 ? &s : nullptr));
        }
    }
    return scan.Active();
}

void AssessAudio(Scan& scan, const AudioRanges& ranges, AudioStats& s) {
    auto sample = s.samples.begin();
    for (auto [first, last] : ranges) {
        const auto prior = s.startErrors;
        for (; sample != s.samples.end() && sample->first <= last; ++sample) {
            const auto [at, read] = *sample;
            ++s.attempted;
            if (read == Read::Unavailable) continue;
            const bool error = read == Read::MediumError;
            s.readable += !error;
            s.medium += error;
            if (at - first < 5) {
                ++s.starts;
                s.startErrors += error;
            }
            else if (last - at >= 5) {
                ++s.interior;
                s.interiorErrors += error;
            }
        }
        s.affectedTracks += prior != s.startErrors;
    }
    const bool limited = s.readable == s.recovered || s.readable + s.medium != s.attempted;
    const bool repeated = !limited && s.affectedTracks >= 2 && s.startErrors >= 5 && s.interior >= 5 &&
        2 * s.startErrors > s.starts && s.startErrors * s.interior > 2 * s.interiorErrors * s.starts;
    std::ostringstream summary;
    summary << s.readable << '/' << s.attempted << " readable, " << s.medium
            << (s.medium == 1 ? " unresolved medium error, " : " unresolved medium errors, ")
            << s.attempted - s.readable - s.medium << " other failures. Medium errors at starts "
            << s.startErrors << '/' << s.starts << " and in interiors " << s.interiorErrors << '/' << s.interior << ".";
    if (repeated) summary << " Failures cluster at starts across " << s.affectedTracks << " tracks.";
    else if (s.medium) summary << " Cause undetermined.";
    if (s.recovered) summary << " Later raw reads recovered " << s.recovered
                             << (s.recovered == 1 ? " audio sample." : " audio samples.");
    auto& text = scan.result.audioSummary;
    text = to_string(s.readable) + " of " + to_string(s.attempted) + " sampled sectors readable.";
    if (limited) text += " Read coverage was incomplete.";
    else if (s.medium && !repeated) text += " No clear pattern at track starts.";
    else if (!repeated) text += " No repeated read errors.";
    if (s.recovered) text += " " + to_string(s.recovered) + " recovered on reread.";
    scan.result.indicators.push_back({"Audio error pattern", summary.str(), s.medium != 0, repeated ? 2 : 0,
        limited ? Coverage::Incomplete : Coverage::Complete});

    std::ostringstream c2;
    if (!s.c2) c2 << "unavailable (" << s.c2 << "/" << s.attempted << " samples).";
    else {
        c2 << s.pointers << " in " << s.c2 << '/' << s.attempted << " samples.";
        if (s.d8) c2 << " D8 blocks: " << s.blocks << ".";
        if (s.conflicts) c2 << " Conflicting counters on " << s.conflicts
                            << (s.conflicts == 1 ? " sample." : " samples.");
        if (!s.pointers) c2 << " Zero cannot confirm that the drive reports C2 reliably.";
    }
    scan.result.indicators.push_back({"C2 pointers", c2.str(), s.pointers != 0 || s.conflicts != 0, 0,
        !s.useC2 ? Coverage::Skipped : (s.conflicts || s.c2 != s.attempted) ? Coverage::Incomplete :
        Coverage::Complete, true});
}

constexpr DWORD PregapWindow = 150;

bool ConfirmPregap(Scan& scan, const DiscInfo& disc) {
    const auto& t = disc.tracks.front();
    if (t.trackNumber != 1 || !t.isAudio || (disc.selectedSession && t.session != disc.selectedSession) ||
        t.startLBA < 300 || t.pregapLBA > t.startLBA - PregapWindow) return false;
    const DWORD first = t.startLBA - PregapWindow;
    if (t.qIndexes)
        return t.qIndexes->index01LBA == t.startLBA && t.qIndexes->index00LBA <= first;

    // The prescan verified the transition but need not have found the
    // beginning of hidden audio. Confirm the other end of our two-second
    // window with address-checked Q and the same countdown convention.
    const auto& anchor = disc.track1PregapAnchor;
    if (!anchor || anchor->index01LBA != t.startLBA || t.index01LBA != t.startLBA || !scan.Active())
        return false;
    ScsiDrive::PregapReadStats stats;
    constexpr DWORD count = 3;
    const auto positions = scan.drive.ReadPregapQBlock(first, count, ScsiDrive::PregapRead::RawPW, stats);
    if (positions.size() != count) return false;
    for (DWORD i = 0; i < count; ++i) {
        const auto& q = positions[i];
        if (!q.crcChecked || q.displacement || q.lba != first + i || q.track != 1 || q.index != 0 ||
            (q.control & 4) || q.relativeFrames != anchor->lastCountdown + int(PregapWindow - 1 - i))
            return false;
    }
    return true;
}

bool CheckPregap(Scan& scan, const DiscInfo& disc) {
    const bool confirmed = ConfirmPregap(scan, disc);
    if (!scan.Active()) return false;
    if (!confirmed) {
        scan.result.indicators.push_back({"Pregap", "No eligible confirmed track 1 audio pregap.",
            false, 0, Coverage::Skipped});
        return true;
    }
    const auto& t = disc.tracks.front();
    int readable = 0;
    for (DWORD offset = PregapWindow; offset > 0; offset -= 10) {
        if (!scan.Active()) return false;
        if (Sample(scan, t.startLBA - offset, nullptr) == Read::Audio) ++readable;
    }
    scan.result.indicators.push_back({"Pregap", to_string(readable) +
        "/15 readable in the two seconds before track 1. Does not affect the verdict.", false, 0,
        readable == 15 ? Coverage::Complete : Coverage::Incomplete, true});
    return scan.Active();
}

// Position records carry two BCD clocks. Do not require an expected LBA
// here, since deviation from that clock is precisely what we measure.
std::optional<int> Position(const BurnFidelity::Q& q) {
    if ((q[0] & 0x4f) != 1 || !q[1] || q[6]) return {};
    for (int i : {1, 2, 3, 4, 5, 7, 8, 9})
        if (q[i] >= 0xa0 || (q[i] & 15) > 9) return {};
    if (q[4] >= 0x60 || q[5] >= 0x75 || q[8] >= 0x60 || q[9] >= 0x75) return {};
    return BcdToBin(q[7]) * 4500 + BcdToBin(q[8]) * 75 + BcdToBin(q[9]);
}

bool CheckSubchannel(Scan& scan, const AudioRanges& ranges, AudioStats& audioStats) {
    DWORD total = 0;
    for (auto [first, last] : ranges) total += last - first + 1;
    const DWORD count = std::min<DWORD>(50, total);
    DWORD readable = 0, valid = 0, crc = 0, empty = 0, metadata = 0, invalid = 0, jumps = 0;
    DWORD priorLBA = 0;
    bool clockAdvanced = false;
    int priorTime = 0;
    for (DWORD i = 0; i < count; ++i) {
        if (!scan.Active()) return false;
        DWORD offset = i * total / count;
        DWORD at = 0;
        for (auto [first, last] : ranges) {
            if (offset <= last - first) {
                at = first + offset;
                break;
            }
            offset -= last - first + 1;
        }
        std::array<BYTE, AUDIO_SECTOR_SIZE> audio{};
        BurnFidelity::PW raw{};
        C2ReadTrace trace;
        const bool ok = scan.drive.ReadSectorTraced(at, audio.data(), raw.data(), &trace);
        scan.Record("Raw P-W", at, trace);
        if (!ok || trace.lastSuccess != trace.attempts - 1) continue;
        ++readable;
        const auto q = BurnFidelity::Extract(raw);
        if (q == BurnFidelity::Q{}) { ++empty; continue; }
        if (!BurnFidelity::Valid(q)) { ++crc; continue; }
        if ((q[0] & 15) == 2 || (q[0] & 15) == 3) { ++metadata; continue; }
        const auto time = Position(q);
        if (!time) { ++invalid; continue; }
        // Raw P-W also returns the audio. A complete read with a matching
        // absolute Q address resolves a previous medium error at that site.
        const auto sample = audioStats.samples.find(at);
        if (*time == static_cast<int>(at) + 150 && sample != audioStats.samples.end() &&
            sample->second == Read::MediumError) {
            sample->second = Read::Audio;
            ++audioStats.recovered;
            scan.result.readNotes.push_back("Raw reread recovered audio at LBA " + to_string(at) + ".");
        }
        if (valid) {
            const int elapsed = *time - priorTime;
            const int expected = static_cast<int>(at - priorLBA);
            clockAdvanced |= elapsed > 0;
            if (elapsed <= 0 || std::abs(elapsed - expected) > 150) ++jumps;
        }
        ++valid;
        priorTime = *time;
        priorLBA = at;
    }
    const bool highCRC = 2 * crc > readable;
    // Either signal alone can come from the drive. Require both even for a weak vote.
    const int severity = !highCRC || jumps <= 3 ? 0 : jumps > 5 ? 2 : 1;
    const bool limited = readable < count || empty || invalid || valid < std::min<DWORD>(5, count) || !clockAdvanced;
    std::ostringstream summary;
    summary << readable << '/' << count << " readable, " << valid << " valid positions, "
            << metadata << " metadata, " << crc << " CRC failures, " << empty << " empty, "
            << invalid << " invalid positions, " << jumps << " timing jumps.";
    if (!readable) summary << " Raw P-W reads unavailable.";
    else if (limited) summary << " Insufficient coverage for scoring.";
    else if (!severity && (highCRC || jumps > 3)) summary << " Uncorroborated Q anomaly, no score.";
    auto& text = scan.result.subchannelSummary;
    if (!readable) text = "The drive returned no usable subchannel data. Timing could not be checked.";
    else if (valid >= 2 && !clockAdvanced) text = "The position clock never advanced. Timing could not be verified.";
    else if (limited) text = to_string(valid) + " usable positions in " + to_string(count) +
        " samples. Timing coverage was incomplete.";
    else if (!crc && !jumps) text = to_string(readable) + " samples read. No checksum errors or timing jumps.";
    else {
        text = to_string(crc) + (crc == 1 ? " checksum error and " : " checksum errors and ") +
            to_string(jumps) + (jumps == 1 ? " timing jump in " : " timing jumps in ") + to_string(readable) + " samples.";
        if (!severity) text += " Below the threshold for a protection indicator.";
    }
    scan.result.indicators.push_back({"Subchannel", summary.str(), highCRC || jumps > 3, severity,
        !readable ? Coverage::Unavailable : limited ? Coverage::Incomplete : Coverage::Complete});
    return scan.Active();
}

bool SampleDisc(Scan& scan, const DiscInfo& disc, const AudioRanges& ranges, int speed) {
    DriveDoorLockGuard tray(scan.drive);
    ScopedDriveSpeed restore(scan.drive);
    if (!scan.Active()) return false;
    if (speed < 0) speed = scan.drive.GetLowestHonoredSpeed(false);
    if (!scan.Active()) return false;
    scan.drive.SetSpeed(speed);
    if (!scan.Active()) return false;
    std::cout << "Checking disc layout and sampling audio...\n";
    AudioStats audio;
    if (!CollectAudio(scan, ranges, audio) || !CheckPregap(scan, disc)) return false;
    std::cout << "Checking subchannel timing and checksums...\n";
    if (!CheckSubchannel(scan, ranges, audio)) return false;
    AssessAudio(scan, ranges, audio);
    auto& rows = scan.result.indicators;
    if (!disc.tracks.front().isAudio || (disc.selectedSession && disc.selectedSession != 1)) {
        rows.push_back({"Lead-in", "First audio session not selected.", false, 0, Coverage::Skipped});
        return true;
    }
    const bool first = scan.drive.TestOverread(true);
    if (!scan.Active()) return false;
    const bool read = first || scan.drive.TestOverread(true);
    if (!scan.Active()) return false;
    rows.push_back({"Lead-in", first ? "Read succeeded." : read ?
        "Intermittent access, retry succeeded." : "Both attempts failed. Drive support is unknown.",
        false, 0, read ? Coverage::Complete : Coverage::Unavailable, true});
    return true;
}

bool Measure(Scan& scan, const DiscInfo& disc, const AudioRanges& ranges, int speed) {
    const bool pioneer = PioneerVendor(scan.drive).IsPioneerDrive();
    if (!scan.Active()) return false;
    PioneerPureReadOffGuard pureRead(scan.drive, pioneer);
    if (pioneer && !pureRead.engaged()) {
        std::cout << "Could not confirm Pioneer PureRead is off. Measurements would be unreliable.\n";
        return false;
    }
    const bool completed = scan.Active() && SampleDisc(scan, disc, ranges, speed);
    if (!pureRead.Restore()) {
        std::cout << "Failed to restore Pioneer PureRead settings.\n";
        return false;
    }
    return completed;
}

const char* Label(const ProtectionIndicator& indicator) {
    switch (indicator.coverage) {
    case Coverage::Unavailable: return "[UNAVAILABLE]";
    case Coverage::Incomplete: return "[INCOMPLETE]";
    case Coverage::Skipped: return "[SKIPPED]";
    default: break;
    }
    if (indicator.Scores()) return indicator.severity >= 2 ? "[STRONG]" : "[WEAK]";
    if (indicator.detected) return "[CAUTION]";
    return indicator.severity ? "[OK]" : "[INFO]";
}

void WriteReport(std::ostream& out, const ProtectionCheckResult& result, int session, bool console) {
    const auto verdict = result.protectionLikely ? "YES" : result.incomplete ? "INCOMPLETE" :
        result.detectedCount ? "INCONCLUSIVE" : "NO";
    if (console) out << "\nResult: ";
    else out << "COPY-PROTECTION CHECK REPORT\nProtection likely: " << verdict << '\n';
    out << result.verdict << "\n\n";
    if (!console) out << BuildInfo::Current().log << '\n';
    if (session) out << "Disc layout covers all sessions. Audio samples cover session " << session << ".\n";
    out << "  Disc layout    " << result.layoutSummary << '\n'
        << "  Audio          " << result.audioSummary << '\n'
        << "  Subchannel Q   " << result.subchannelSummary << '\n';

    if (result.detectedCount) {
        out << "\nEvidence of possible copy protection\n";
        for (const auto& row : result.indicators) {
            if (!row.Scores()) continue;
            out << "  " << Label(row) << ' ';
            if (row.name == "Audio error pattern") out << "Read failures cluster at track starts.";
            else if (row.name == "Subchannel") out << "Frequent Q checksum errors coincide with timing jumps.";
            else if (row.name == "Sessions") out << "Unusual session count. " << row.description;
            else out << row.description;
            out << '\n';
        }
        if (!result.protectionType.empty())
            out << "  Heuristic match only: " << result.protectionType << '\n';
        if (result.protectionLikely && result.incomplete)
            out << "  Some checks were incomplete. Only completed checks counted.\n";
    }

    for (const auto& row : result.indicators) {
        if (row.name == "Lead-in" && row.coverage == Coverage::Unavailable && row.diagnosticOnly)
            out << "\n  The optional lead-in read was unavailable. It does not affect this result.\n";
        if (row.name == "C2 pointers" && (row.detected || row.coverage == Coverage::Incomplete))
            out << "\n  C2 pointers: " << row.description << " C2 alone cannot establish copy protection.\n";
        if (console && row.name == "Pregap" && row.coverage != Coverage::Skipped)
            out << "\n  " << (row.coverage == Coverage::Incomplete ? "Pregap read incomplete. " : "Pregap         ")
                << row.description << '\n';
    }
    if (console) {
        if (!result.readNotes.empty())
            out << "\n  Read problems or retries are detailed in the saved report.\n";
        return;
    }

    out << "\nDetailed checks\n";
    for (const auto& row : result.indicators)
        out << Label(row) << ' ' << row.name << ": " << row.description << '\n';
    if (!result.readNotes.empty()) {
        out << "\nRead diagnostics (separate from protection scoring)\n";
        for (const auto& note : result.readNotes) out << "  " << note << '\n';
    }
}
} // namespace

bool RunProtectionCheck(OpticalDrive& copier, DiscInfo& disc,
    const std::wstring& workDir, int scanSpeed, bool* warnings) {
    if (warnings) *warnings = false;
    std::cout << "\n=== Copy-Protection Check ===\n";
    Scan scan{copier.GetDriveRef(), {disc.mediaIdentity}, {}, {}};
    ScopedBalanceReads monitor(scan.drive, &scan.evidence, true);
    auto abortScan = [&]() {
        if (scan.evidence.mediumChanged) {
            disc = DiscInfo{};
            std::cout << "Disc changed or unavailable. Refresh the TOC before retrying.\n";
        }
        else if (g_interrupt.IsInterrupted()) std::cout << "Check cancelled.\n";
        std::cout << "No new report published.\n";
        return false;
    };
    if (!scan.Active()) return abortScan();
    auto& result = scan.result;
    AudioRanges ranges;
    const bool validBounds = Programs(disc, ranges);
    CheckLayout(disc, result, validBounds);
    bool completed = true;
    if (!validBounds || ranges.empty()) {
        result.audioSummary = validBounds ? "No audio tracks in the selected sessions." :
            "Track boundaries could not be verified. No sectors were sampled.";
        result.subchannelSummary = "No verified audio range to check.";
        for (const char* name : {"Audio error pattern", "Subchannel", "Lead-in"})
            result.indicators.push_back({name, "No verified audio ranges in the selected layout.",
                false, 0, Coverage::Unavailable});
    }
    else completed = Measure(scan, disc, ranges, scanSpeed);

    // The monitor outlives both guards. Speed restoration and tray release
    // may consume the only unit attention on drives without a counter.
    if (!scan.SameDisc() || !completed || g_interrupt.IsInterrupted()) return abortScan();
    FinalizeProtectionAssessment(result);
    const auto file = std::filesystem::path(workDir) / L"protection_check.txt";
    ArtifactTransaction tx(file);
    std::ofstream staged(tx.Stage(file));
    WriteReport(staged, result, disc.selectedSession, false);
    staged.close();
    if (!scan.Active()) return abortScan();
    if (!staged || !tx.Commit()) {
        std::cout << "Failed to save protection_check.txt. No new report published.\n";
        return false;
    }
    WriteReport(std::cout, result, disc.selectedSession, true);
    std::wcout << L"Report saved to " << file.wstring() << L'\n';
    if (warnings) *warnings = result.incomplete || !result.readNotes.empty() ||
        std::any_of(result.indicators.begin(), result.indicators.end(),
            [](const auto& row) { return (row.detected && !row.Scores()) || row.coverage == Coverage::Incomplete; });
    return true;
}
