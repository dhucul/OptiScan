#pragma once
#include <utility>

// Explicit Finish reports cleanup failures. The destructor also covers early
// returns and exceptions after a mutating command has been attempted.
template<class Restore>
class DriveSettingsGuard {
    Restore restore;
    bool pending = true;
public:
    explicit DriveSettingsGuard(Restore fn) : restore(std::move(fn)) {}
    DriveSettingsGuard(const DriveSettingsGuard&) = delete;
    DriveSettingsGuard& operator=(const DriveSettingsGuard&) = delete;
    bool Finish() noexcept {
        if (!pending) return true;
        pending = false;
        try { return restore(); }
        catch (...) { return false; }
    }
    ~DriveSettingsGuard() { Finish(); }
};
