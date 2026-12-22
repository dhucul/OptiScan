#pragma once
#include "CopyQRecovery.h"
#include "ScsiDrive.h"
#include <algorithm>
#include <map>
#include <iomanip>
#include <iostream>
#include <sstream>

namespace CopyQRecovery {
// 75 raw audio sectors per second. Accept whole-kB/s rounding at the cap.
inline constexpr int64_t BytesPerSecond1x = AUDIO_SECTOR_SIZE * 75;
inline int64_t RateLimit(int limit) {
    return limit > 0 ? (BytesPerSecond1x * limit + 999) / 1000 : CD_SPEED_MAX;
}

// Keep up to four slowest eligible steps. A short list repeats its lowest
// rate, without dropping any of the independent raw-read strategies.
inline std::vector<WORD> PlanRates(std::vector<WORD> rates, WORD initial, int limit) {
    const auto cap = RateLimit(limit);
    std::erase_if(rates, [&](WORD r) {
        return !initial || initial == CD_SPEED_MAX || r < CD_SPEED_1X / 2 ||
            r == CD_SPEED_MAX || r > initial || r > cap;
    });
    std::sort(rates.begin(), rates.end());
    rates.erase(std::unique(rates.begin(), rates.end()), rates.end());
    if (rates.size() > PassCount) rates.resize(PassCount);
    std::reverse(rates.begin(), rates.end());
    return rates;
}

inline std::string RateText(WORD rate) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << rate * 1000.0 / BytesPerSecond1x << "x (" << rate << " kB/s)";
    return out.str();
}

class PassSpeeds {
    ScsiDrive& drive;
    const int limit;
    ScsiDrive::SpeedSnapshot saved{};
    std::optional<MediaIdentity> media;
    std::map<WORD, WORD> requests;
    std::vector<WORD> rates;
    WORD actual = 0;
    unsigned last = PassCount;
    bool changed = false;

public:
    PassSpeeds(ScsiDrive& d, int maxSpeed) : drive(d), limit(maxSpeed) {}
    PassSpeeds(const PassSpeeds&) = delete;
    PassSpeeds& operator=(const PassSpeeds&) = delete;
    ~PassSpeeds() {
        if (!changed || drive.OpenSession() != saved.session) return;
        if (drive.ReadMediaIdentity() != media) {
            std::cerr << "[WARN] Cannot confirm original disc. Skipping Q speed restoration.\n";
            return;
        }
        // Even GOOD status may leave a drive at its last recovery rate.
        // VerifyInspectionSpeeds reads both settings and retries a mismatch.
        drive.RequestInspectionSpeed(saved, saved.read);
        DriveCapabilities restored;
        if (!drive.VerifyInspectionSpeeds(saved, restored))
            std::cerr << "[WARN] Could not verify the pre-recovery drive speed after restoration.\n";
    }

    // Lazy initialization keeps clean images free of drive commands.
    std::string Begin(unsigned pass, const Stop& stopped) {
        if (last == pass || stopped()) return {};
        if (last == PassCount) {
            saved.session = drive.OpenSession();
            // GET PERFORMANCE 03h describes recording profiles, not selectable
            // read settings. Recovery never runs a speculative speed sweep.
            requests = drive.VerifiedReadRates(media);
            if (!requests.empty() && !stopped()) {
                DriveCapabilities caps;
                // Obtain writer evidence before interpreting a zero write rate.
                if (drive.ReadDriveMetadata(caps) && !stopped())
                    saved = drive.CaptureInspectionSpeeds(caps);
                actual = saved.read;
                if (saved.CanRestore()) {
                    for (const auto& setting : requests) rates.push_back(setting.first);
                    rates = PlanRates(std::move(rates), saved.read, limit);
                }
            }
        }
        last = pass;
        if (stopped() || drive.OpenSession() != saved.session) return {};
        if (!rates.empty() && drive.ReadMediaIdentity() != media) rates.clear();
        if (stopped()) return {};
        const WORD target = rates.empty() ? 0 : rates.front();
        const bool request = target && target != actual;
        const WORD command = request ? requests.at(target) : 0;
        const bool rejected = request && !drive.RequestInspectionSpeed(saved, command);
        if (request && !rejected) changed = true;

        // A successful SET is not evidence of speed. Allow a short settling
        // interval and get fresh MODE SENSE data even on a repeated step.
        actual = 0;
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (stopped() || drive.OpenSession() != saved.session) return {};
            WORD read = 0, write = 0;
            if (drive.GetActualSpeed(read, write) && read >= CD_SPEED_1X / 2 && read != CD_SPEED_MAX) {
                actual = read;
                if (!request || rejected || actual == target) break;
            }
            if (attempt < 2) Sleep(80);
        }
        std::ostringstream out;
        if (request) out << "requested " << RateText(command) << (rejected ? " (rejected)" : "");
        else if (!requests.empty() && !saved.CanRestore()) out << "no change (initial settings unavailable)";
        else if (!target) out << "no change (no eligible read rate)";
        else out << "no change";
        out << " | actual read speed " << (actual ? RateText(actual) : "unavailable");
        if (target && actual && actual != target && !rejected) out << " (differs from target)";
        if (actual > RateLimit(limit)) out << " (above configured limit)";
        // Never retry a rejected, clamped or unverified final setting.
        const bool failed = target && (rejected || actual != target);
        if (failed && media) drive.ForgetReadRate(*media, target);
        if (rates.size() > 1 || failed) rates.erase(rates.begin());
        return out.str();
    }
};
}
