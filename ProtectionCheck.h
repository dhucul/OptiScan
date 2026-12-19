#pragma once
#include "OpticalDrive.h"
#include <string>
#include <vector>

enum class ProtectionCoverage { Complete, Skipped, Unavailable, Incomplete };

struct ProtectionIndicator {
    std::string name;
    std::string description;
    bool detected = false;
    int severity = 0; // 0 = informational, 1 = weak, 2 = strong
    ProtectionCoverage coverage = ProtectionCoverage::Complete;
    bool diagnosticOnly = false; // Optional drive observations cannot decide the verdict.

    bool Scores() const {
        return !diagnosticOnly && coverage == ProtectionCoverage::Complete && detected && severity > 0;
    }
};

struct ProtectionCheckResult {
    std::vector<ProtectionIndicator> indicators;
    int detectedCount = 0;
    bool protectionLikely = false;
    std::string verdict, protectionType;
    bool incomplete = false;
    std::string layoutSummary, audioSummary, subchannelSummary;
    std::vector<std::string> readNotes;
};

// A negative speed selects the lowest observed speed inside the monitored session.
// Success means the report was published, even when some checks were unavailable.
bool RunProtectionCheck(OpticalDrive& copier, DiscInfo& disc,
    const std::wstring& workDir, int scanSpeed, bool* warnings = nullptr);

inline void FinalizeProtectionAssessment(ProtectionCheckResult& result) {
    int strong = 0, weak = 0;
    bool errors = false, toc = false, subchannel = false, data = false, sessions = false;
    result.incomplete = false;
    for (const auto& ind : result.indicators) {
        if (ind.diagnosticOnly) continue;
        result.incomplete |= ind.coverage == ProtectionCoverage::Unavailable ||
            ind.coverage == ProtectionCoverage::Incomplete;
        if (!ind.Scores()) continue;
        if (ind.severity >= 2) ++strong;
        else ++weak;
        errors |= ind.name == "Audio error pattern";
        toc |= ind.name == "Illegal TOC";
        subchannel |= ind.name == "Subchannel";
        data |= ind.name == "Data tracks";
        sessions |= ind.name == "Sessions";
    }
    result.detectedCount = strong + weak;
    result.protectionLikely = strong >= 2 || (strong >= 1 && weak >= 2);
    result.protectionType.clear();
    if (result.protectionLikely) {
        result.verdict = "Copy protection is likely. Multiple checks found unusual patterns.";
        if (data && sessions) result.protectionType = "MediaMax / XCP-style layout";
        else if (errors && toc) result.protectionType = "Cactus Data Shield / Key2Audio-style layout";
        else if (errors) result.protectionType = "Error pattern (CDS / MediaClyS-style)";
        else if (subchannel) result.protectionType = "Subchannel-based pattern";
    }
    else if (result.incomplete)
        result.verdict = "Incomplete. Too little usable evidence to assess copy protection.";
    else if (result.detectedCount)
        result.verdict = "Inconclusive. The unusual findings alone do not establish copy protection.";
    else
        result.verdict = "No signs of copy protection found in the samples checked.";
}
