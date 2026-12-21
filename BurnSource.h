#pragma once
#include <windows.h>
#include <array>
#include <string>
#include <vector>

struct QTrackIndexes;
namespace CopyQRecovery { struct ProgramEdge; }

// Keep checked inputs open for reading until the recording and readback finish.
// This prevents a replacement between hashing and starting the IMAPI stream.
class BurnSource {
    std::array<HANDLE, 4> files{};
    bool generatedPW = false;
public:
    BurnSource() = default;
    BurnSource(const BurnSource&) = delete;
    BurnSource& operator=(const BurnSource&) = delete;
    ~BurnSource();
    static constexpr const char* IncompletePW =
        "P-W capture incomplete. Q recovery cannot restore missing P or R-W.";
    static constexpr const char* GeneratedPWWarning =
        "This playback image contains generated P/Q. Archival preservation requires original "
        "subchannels. Choose Playback compatibility to write this image.";
    bool HasGeneratedPW() const { return generatedPW; }
    enum class State { CueOnly, Associated, Incomplete, Rejected };
    static bool DeclaresSub(const std::wstring& cue, const std::wstring& sub);
    State Check(const std::wstring& bin, const std::wstring& cue, const std::wstring& sub,
        std::string& reason, std::vector<bool>* repairedSlots = nullptr,
        std::vector<bool>* inferredSlots = nullptr,
        std::vector<QTrackIndexes>* confirmedGaps = nullptr,
        std::vector<CopyQRecovery::ProgramEdge>* programEdges = nullptr,
        std::vector<bool>* vetoedSlots = nullptr);
};
