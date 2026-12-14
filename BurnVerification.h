#pragma once
#include "AccurateRip.h"
#include "BurnFidelity.h"
#include <filesystem>
#include <sstream>

namespace BurnFidelity {
enum class Database { Skipped, Unavailable, NoRecords, Inconclusive, Verified, Mismatch };
inline Recording WithDatabase(Recording local, Database reference) {
    if (reference == Database::Mismatch &&
        (local == Recording::Verified || local == Recording::VerifiedWithOffset ||
         local == Recording::Inconclusive))
        return Recording::ReferenceMismatch;
    return local;
}
const char* Describe(Database result);
const char* Describe(Recording result);
std::string Describe(const Audio& audio);
std::filesystem::path SaveBurnLog(const std::filesystem::path& root, const std::string& report);

// Reuse the complete sequential disc read for AccurateRip only when a matching
// TOC has references. The observer never receives the source file.
class BurnAccurateRip {
public:
    using Fetch = std::function<bool(DiscInfo&, std::vector<AccurateRipPressing>&)>;
    explicit BurnAccurateRip(std::ostringstream& details) : log(details) {}
    ObserveAudio Prepare(const Image& image, Match toc, Fetch lookup = AccurateRip::Lookup);
    Database Finish(const Audio& audio);
private:
    std::ostringstream& log;
    DiscInfo disc;
    Database status = Database::Skipped;
    void Capture(DWORD first, DWORD count, const BYTE* data);
};
}
