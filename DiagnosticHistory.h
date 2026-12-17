#pragma once
#include "Constants.h"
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
};
using SaveReport = std::function<bool(const std::filesystem::path&)>;
bool SaveDiagnostic(const std::wstring& root, bool balance, const History& current,
    const SaveReport& save, std::filesystem::path& path, std::string& comparison);
std::string CompareHistory(const History& previous,const History& current);
std::string HistoryKey(const History& scan);
}
