#pragma once
#include <chrono>

// One deadline per track. A complete boundary earns extra time for the
// remaining independent checks. Further matches never restart the clock.
class PregapBudget {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point start;
    bool candidate = false;
    bool extended = false;
public:
    explicit PregapBudget(Clock::time_point now = Clock::now()) : start(now) {}
    void ObserveBoundary() { candidate = true; }
    bool Extended() const { return extended; }
    bool Expired(Clock::time_point now = Clock::now()) {
        using std::chrono::seconds;
        if (now - start < seconds(15)) return false;
        if (candidate) extended = true;
        return !extended || now - start >= seconds(30);
    }
};
