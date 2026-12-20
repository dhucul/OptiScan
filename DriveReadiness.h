#pragma once
#include "ScsiDrive.h"
#include <algorithm>
#include <chrono>
#include <thread>

namespace DriveReadiness {
constexpr int RetryDelayMs(BYTE sense, BYTE asc) {
    if (sense == 0x06) return 100;                    // Unit attention
    if (sense == 0x02 && asc != 0x3A) return 250;     // Becoming ready
    return 500;
}

// Only pre-write setup supplies a Stop callback. Cleanup and finalization
// must still be able to wait for the drive after the user requests Stop.
inline bool Wait(ScsiDrive& drive, int timeoutSeconds, bool (*stop)() = nullptr) {
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + seconds((std::max)(0, timeoutSeconds));
    // A zero timeout requests one readiness probe.
    do {
        if (stop && stop()) return false;
        BYTE cdb[6]{}, dummy[4]{}, sense{}, asc{}, ascq{};
        const bool ready = drive.SendSCSIWithSense(cdb, sizeof(cdb), dummy, 0,
            &sense, &asc, &ascq, true, stop ? 2 : 60);
        if (stop && stop()) return false;
        if (ready) return true;
        if (steady_clock::now() >= deadline) return false;

        const auto delay = milliseconds(RetryDelayMs(sense, asc));
        if (!stop) {
            std::this_thread::sleep_for(delay);
            continue;
        }
        const auto retryAt = (std::min)(deadline, steady_clock::now() + delay);
        while (steady_clock::now() < retryAt) {
            if (stop()) return false;
            std::this_thread::sleep_until((std::min)(retryAt, steady_clock::now() + milliseconds(50)));
        }
    } while (!stop || steady_clock::now() < deadline);
    return false;
}
}
