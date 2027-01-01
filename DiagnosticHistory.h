#pragma once
#include "Constants.h"
#include "ScanTelemetry.h"
#include "DiscAdvice.h"
#include <vector>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>

namespace Diagnostics {
// Each flag represents a physical address, never a count of read attempts.
enum Evidence : unsigned {
    C2=1, Failure=2, Different=4, Persistent=8, QError=16, Timing=32,
    Sampled=64, QChecked=128, Recovered=256, Confirmed=512, FollowUpIssue=1024, SampleFailure=2048,
    PrimaryUnresolved=4096, ConfirmationFailure=8192, ConfirmationDifference=16384,
    // Balance reports before typed follow-up evidence used only FollowUpIssue.
    FollowUpTiming=32768, FollowUpFailure=65536, FollowUpC2=131072, FollowUpDifferent=262144
};
struct History {
    std::string layout, fingerprint, drive, method, speeds, confirmation;
    unsigned coverage=0;
    bool comparable=false;
    int score=-1, clusters=-1;
    std::map<DWORD,unsigned> sites;
    // Versioned Balance history uses the requested plan to find candidates,
    // then checks every stored min/max interval before comparing evidence.
    std::string balancePlan;
    std::vector<std::pair<WORD,WORD>> speedRanges;
    // The versioned plan identifies each phase and its request in order.
    // Loading a compatible candidate reuses this mapping from the current plan.
    std::vector<int> speedRequests;
    void RecordSpeed(const char* phase,int request,const HardwareSpeedEvidence& e) {
        balancePlan+=std::string(phase)+std::to_string(request)+" ";
        speedRequests.push_back(request);
        speedRanges.emplace_back(e.minimumKB,e.maximumKB);
    }
};
using SaveReport = std::function<bool(const std::filesystem::path&)>;
bool SaveDiagnostic(const std::wstring& root, bool balance, const History& current,
    const SaveReport& save, std::filesystem::path& path, std::string& comparison,
    DiscAdvice::Recommendation* advice = nullptr);
std::string CompareHistory(const History& previous,const History& current,
    DiscAdvice::Recommendation* advice = nullptr);
std::string HistoryKey(const History& scan);
}
