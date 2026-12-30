#pragma once
// Shared policy for the two LiteOn scans. Each mode supplies
// its own command transport, measurements, raw layout and summary.
#include "OpticalDrive.h"
#include "BuildInfo.h"
#include "MainMenu.h"
#include "DriveSettingsGuard.h"
#include "ArtifactTransaction.h"
#include "CdScanInterval.h"
#include <chrono>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace LiteOnMeasurement {
inline bool SameMedium(ScsiDrive& drive, LiteOnMeasurementResult& result, BalanceProbeEvidence& evidence) {
    if (result.mediumChanged) return false;
    Diagnostics::QualityMedium medium{result.identity};
    if (drive.OpenSession()!=result.session || !medium.Check(drive,evidence) ||
        drive.OpenSession()!=result.session || evidence.mediumChanged) {
        result.mediumChanged=true;
        result.reason="Drive or disc changed or became unavailable. Discarding this scan.";
        return false;
    }
    result.identity=medium.expected;
    return true;
}

template<class Mode>
bool Scan(ScsiDrive& drive, const DiscInfo& disc, typename Mode::Result& result, int scanSpeed,
          const Cl9pBetaPrompt& requestBeta={}) {
    result={};
    result.session=drive.OpenSession();
    result.identity=disc.mediaIdentity;
    std::cout << "\n=== CD " << Mode::title << " Scan ===\n";
    const auto audio=Diagnostics::QualityAudioRanges(disc);
    if (audio.empty()) {
        result.reason="No valid audio range in the selected session.";
        return false;
    }
    for (const auto& [first,last] : audio) {
        result.totalSectors+=last-first+1;
        result.totalSeconds+=(last-first+75)/75;
    }

    BalanceProbeEvidence evidence;
    evidence.audioPhase=BalanceProbeEvidence::Phase::Positioning;
    ScopedBalanceReads monitor(drive,&evidence);
    auto current=[&] {
        // A cancelled command may also have delivered the only medium-change
        // notification. Preserve that evidence without issuing another command.
        if (evidence.mediumChanged || !drive.IsOpen() || drive.OpenSession()!=result.session) {
            result.mediumChanged=true;
            return false;
        }
        return !g_interrupt.IsInterrupted() && SameMedium(drive,result,evidence) &&
            !g_interrupt.IsInterrupted();
    };
    if (!current()) return false;
    DriveCapabilities caps;
    const bool identified=drive.ReadDriveMetadata(caps);
    if (!current() || !identified) {
        if (result.reason.empty()) result.reason="Drive identification failed. No measurement probe was sent.";
        return false;
    }
    if (caps.vendor.find("PIONEER")!=std::string::npos) {
        result.reason="The LiteOn measurement probe is unavailable on Pioneer drives.";
        return false;
    }
    if constexpr (requires { result.servoSnapshot; }) {
        if (Cl99Servo::IsIhas124F(caps.model)) {
            if (caps.firmware=="CL9P") {
                // FF status and cleanup still need a media check during cancellation.
                auto unchanged=[&] { return SameMedium(drive,result,evidence); };
                return Mode::ScanIhas(drive,caps,disc,audio,result,current,unchanged);
            }
            auto snapshot=drive.ReadIhasServo(caps,current);
            result.cleanupFailed=snapshot.cleanupFailed;
            if (snapshot.cleanupFailed) Console::Error((snapshot.detail+"\n").c_str());
            if (!current()) return false;
            result.reason=snapshot.detail;
            result.servoSnapshot=std::move(snapshot);
            return result.servoSnapshot->reply.has_value();
        }
    }
    if constexpr (requires { result.cl9pBlocks; }) {
        if (caps.vendor=="ATAPI" && Cl99Servo::IsIhas124F(caps.model) && caps.firmware=="CL9P") {
            auto unchanged=[&] { return SameMedium(drive,result,evidence); };
            return Mode::ScanCl9p(drive,caps,disc,audio,result,unchanged,requestBeta);
        }
    }
    const auto [first,last]=audio.front();
    const bool probed=(drive.*Mode::probe)(first,last,current);
    // A failed command can itself be the first sign of a media change.
    if (!current() || !probed) {
        if (result.reason.empty()) result.reason=(drive.*Mode::state)().detail;
        if (result.reason.empty()) result.reason="Drive support could not be confirmed.";
        return false;
    }
    result.supported=true;
    result.timeOffset=(drive.*Mode::state)().timeOffset;
    Mode::SetFormat(result,drive);
    std::cout << "  " << Mode::Format(result) << ". Raw values have no calibrated units.\n"
              << "  " << result.totalSectors << " audio sectors in " << audio.size()
              << " range(s). Use Cancel to stop.\n";

    const auto saved=drive.CaptureInspectionSpeeds(caps);
    bool requested=false, accepted=false;
    DriveSettingsGuard restore([&] {
        (drive.*Mode::stop)();
        if (!requested) return true;
        if (saved.session!=result.session || !drive.IsOpen() || drive.OpenSession()!=result.session)
            return false;
        // A refused SET may leave the original rates intact. Check them
        // and repair any mismatch before sending another speed request.
        if (!accepted) return drive.VerifyInspectionSpeeds(saved,caps);
        const bool restored=drive.RequestInspectionSpeed(saved,saved.read);
        const bool verified=drive.VerifyInspectionSpeeds(saved,caps);
        if (!restored && verified)
            std::cout << "\n  First speed restore request failed. Original rates verified by readback.\n";
        return verified;
    });

    auto scan=[&] {
        if (!current() || saved.session!=result.session) return false;
        if (saved.CanRestore() && scanSpeed>0 && scanSpeed<CD_SPEED_MAX/CD_SPEED_1X) {
            requested=true;
            accepted=drive.RequestInspectionSpeed(saved,WORD(scanSpeed*CD_SPEED_1X));
            std::cout << "  Requested " << scanSpeed << "x read speed. Command "
                      << (accepted ? "accepted." : "failed or was rejected. Using drive settings.") << "\n";
        } else {
            std::cout << "  Speed unchanged. No reversible speed request available.\n";
        }
        if (!current()) return false;
        WORD read=0, write=0;
        if (drive.GetActualSpeed(read,write) && read && read!=CD_SPEED_MAX) {
            result.measuredSpeedKB=read;
            std::cout << "  Readback " << read << " KB/s (~" << (read+CD_SPEED_1X/2)/CD_SPEED_1X << "x CD).\n";
        } else std::cout << "  Actual read speed unavailable.\n";

        const auto started=std::chrono::steady_clock::now();
        for (const auto& [begin,end] : audio) {
            if (!current() || !(drive.*Mode::start)(begin,end,current)) return false;
            bool done=false;
            DWORD next=begin;
            while (!done) {
                if (!current()) return false;
                typename Mode::Sample sample;
                if (!(drive.*Mode::poll)(sample,done,current) || !current()) return false;
                const auto expected=CdScanInterval::At(next,end);
                if (sample.lba!=next || sample.sectors!=expected.sectors || done!=expected.final) {
                    result.reason="Interval coverage does not match the audio plan.";
                    return false;
                }
                Mode::Record(result,sample);
                result.covered+=sample.sectors;
                result.samples.push_back(sample);
                next+=sample.sectors;
                if (std::chrono::steady_clock::now()-started>std::chrono::minutes(90)) {
                    result.reason="Scan exceeded the 90-minute safety limit.";
                    return false;
                }
                std::ostringstream progress;
                progress << "\r  " << std::fixed << std::setprecision(1)
                         << 100.0*result.covered/result.totalSectors << "%  " << result.covered
                         << "/" << result.totalSectors << " sectors  "
                         << Mode::firstName << '=' << sample.*Mode::first
                         << "  " << Mode::secondName << '=' << sample.*Mode::second << "      ";
                std::cout << progress.str() << std::flush;
            }
        }
        return !result.samples.empty() && result.covered==result.totalSectors;
    };
    const bool measured=scan();
    if (!measured && result.reason.empty()) result.reason=(drive.*Mode::state)().detail;
    result.cleanupFailed=!restore.Finish();
    const bool unchanged=SameMedium(drive,result,evidence);
    if (result.cleanupFailed) Console::Error("Could not verify the original drive speeds after scanning.\n");
    std::cout << "\n";
    if (!measured || result.cleanupFailed || !unchanged || g_interrupt.IsInterrupted()) return false;
    Mode::Finalize(result);
    result.completed=true;
    return true;
}

template<class Mode>
bool Save(const typename Mode::Result& r, const std::wstring& filename,
          const std::function<bool()>& mayPublish, OpticalDrive::MeasurementReplace replace) {
    if constexpr (requires { r.servoSnapshot; }) {
        if (r.servoSweep) return Mode::SaveSweep(r,filename,mayPublish,replace);
        if (r.servoSnapshot) return Mode::SaveSnapshot(r,filename,mayPublish,replace);
    }
    if constexpr (requires { r.cl9pBlocks; }) {
        if (r.format==JitterFormat::Cl9pRaw) return Mode::SaveCl9p(r,filename,mayPublish,replace);
    }
    if (r.samples.empty() || r.mediumChanged || !r.totalSectors || r.covered>r.totalSectors ||
        !Mode::PacketSize(r) ||
        (r.completed && (r.covered!=r.totalSectors || r.cleanupFailed || g_interrupt.IsInterrupted())))
        return false;
    ArtifactTransaction stage(filename);
    const auto temp=stage.Stage(filename);
    if (temp.empty()) return false;
    std::ofstream file(temp);
    if (!file) return false;
    file << "# completed=" << (r.completed ? "true" : "false")
         << "\n# experimental=true\n# format=" << Mode::Format(r)
         << "\n# fields=provisional raw values without calibrated units"
         << "\n# packet_layout=zero-based bytes 1-3 binary MSF, " << Mode::layout
         << "\n# msf_offset_frames=" << (r.timeOffset<0 ? "unknown" : std::to_string(r.timeOffset))
         << "\n# sectors_covered=" << r.covered << "\n# sectors_planned=" << r.totalSectors
         << "\n# read_speed_KB_s=" << (r.measuredSpeedKB ? std::to_string(r.measuredSpeedKB) : "unknown")
         << "\n# speed_cleanup_failed=" << (r.cleanupFailed ? "true" : "false") << "\n";
    file << BuildInfo::Current().csv;
    if (!r.reason.empty()) file << "# reason=" << r.reason << "\n";
    file << "lba," << Mode::columns << ",sectors,reported_lba,raw_packet_hex\n";
    const DWORD expectedBytes=Mode::PacketSize(r);
    uint64_t covered=0, next=0;
    for (const auto& sample : r.samples) {
        if (sample.bytes!=expectedBytes || !sample.sectors || sample.sectors>75 ||
            sample.lba<next || sample.reportedLBA<sample.lba ||
            sample.reportedLBA-sample.lba>=sample.sectors) return false;
        covered+=sample.sectors;
        next=uint64_t(sample.lba)+sample.sectors;
        file << sample.lba << ',' << sample.*Mode::first << ',' << sample.*Mode::second << ','
             << sample.sectors << ',' << sample.reportedLBA << ',' << std::hex << std::setfill('0');
        for (DWORD i=0;i<sample.bytes;++i) file << std::setw(2) << int(sample.packet[i]);
        file << std::dec << '\n';
    }
    file.flush();
    file.close();
    if (!file.good() || covered!=r.covered || (mayPublish && !mayPublish()) ||
        (r.completed && g_interrupt.IsInterrupted()))
        return false;
    // The last cancellation check above is the decision to commit. Once
    // replacement succeeds, a late Cancel can only stop subsequent work.
    return replace && replace(temp.c_str(),filename.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)!=0;
}

template<class Mode>
int Run(OpticalDrive& optical, DiscInfo& disc, bool& hasTOC, const std::wstring& workDir,
        OpticalDrive::MeasurementReplace replace, const Cl9pBetaPrompt& requestBeta={}) {
    auto& drive=optical.GetDriveRef();
    typename Mode::Result result;
    Scan<Mode>(drive,disc,result,1,requestBeta);
    BalanceProbeEvidence evidence;
    ScopedBalanceReads monitor(drive,&evidence);
    auto unchanged=[&] { return SameMedium(drive,result,evidence); };
    const std::filesystem::path folder(workDir);
    bool snapshot=false, sweep=false;
    size_t rows=result.samples.size();
    if constexpr (requires { result.servoSnapshot; }) {
        snapshot=result.servoSnapshot && result.servoSnapshot->reply.has_value();
        sweep=result.servoSweep.has_value();
        if (sweep) rows=result.servoSweep->windows.size();
    }
    if ((result.completed || snapshot) && !g_interrupt.IsInterrupted() && unchanged()) {
        const auto path=folder/(snapshot ? L"fete_snapshot.csv" : sweep ? L"fete_sweep.csv" : Mode::log);
        if (result.completed) Mode::CompareRaw(result,disc,folder);
        const bool saved=Save<Mode>(result,path.wstring(),unchanged,replace);
        if (saved || (!result.mediumChanged && !g_interrupt.IsInterrupted())) {
            (optical.*Mode::print)(result);
            if (!saved) {
                Console::Warning(snapshot ? "Could not save the servo snapshot.\n" :
                                 sweep ? "Could not save the servo sweep.\n" : Mode::saveFailure);
                std::wcout << L"  Requested path  " << path.wstring() << L"\n";
                return MenuOutcome::CompletedWithWarnings;
            }
            Console::Success(snapshot ? "Servo snapshot saved.\n" :
                             sweep ? "Servo sweep saved.\n" : Mode::saved);
            std::wcout << L"  " << path.wstring() << L"\n";
            return 0;
        }
    }

    // Cancellation can arrive after 100% progress but before publication.
    // This path and the completed report above are mutually exclusive.
    if constexpr (requires { Mode::PrintIncompleteSummary(result); })
        Mode::PrintIncompleteSummary(result);
    result.completed=false;
    const bool cancelled=g_interrupt.IsInterrupted();
    bool unsafeCleanup=sweep && result.cleanupFailed;
    if constexpr (requires { result.cl9pBlocks; })
        unsafeCleanup=result.format==JitterFormat::Cl9pRaw && result.cleanupFailed;
    if (!result.mediumChanged && rows && !unsafeCleanup && unchanged()) {
        if (cancelled) result.reason="Cancelled.";
        const auto path=folder/(sweep ? L"fete_sweep_partial.csv" : Mode::partial);
        const bool saved=Save<Mode>(result,path.wstring(),unchanged,replace);
        if (!result.mediumChanged) {
            if constexpr (requires { Mode::PlotPartial(result); })
                Mode::PlotPartial(result);
            Console::Warning(saved ? "Incomplete measurements saved separately.\n" :
                                     Mode::partialFailure);
            std::wcout << L"  " << path.wstring() << L"\n";
        }
    }
    if (result.mediumChanged) {
        disc={};
        hasTOC=false;
        Console::Error("Drive or disc changed or became unavailable. Rescan the disc before continuing.\n");
    } else if (cancelled) {
        Console::Warning(Mode::cancelled);
    } else {
        if (!rows) {
            if (!result.supported) std::cout << "  " << Mode::support << " support remains unconfirmed on this drive.\n";
            std::cout << "  No " << Mode::fields << " measurements were collected.\n"
                      << "  This probe cannot determine disc quality.\n";
        } else {
            std::cout << "  Incomplete scan. " << rows << " samples, ";
            if constexpr (requires { result.cl9pBlocks; }) {
                if (result.format==JitterFormat::Cl9pRaw)
                    std::cout << rows << "/" << result.totalSeconds << " whole CD seconds verified.\n";
                else std::cout << result.covered << "/" << result.totalSectors << " sectors measured.\n";
            } else std::cout << result.covered << "/" << result.totalSectors
                             << (sweep ? " Q sectors traversed.\n" : " sectors measured.\n");
        }
        if (!result.reason.empty()) std::cout << "  " << result.reason << "\n";
    }
    return g_interrupt.IsInterrupted() ? 2 : 1;
}
} // namespace LiteOnMeasurement
