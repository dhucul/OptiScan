#pragma once
#include "CDStructures.h"
#include "PregapCrc.h"
#include <functional>
#include <iosfwd>

class ScsiDrive;
class RecoveryCheckpoint;

namespace CopyQRecovery {
struct Report {
    size_t checked = 0, reads = 0;
    std::vector<DWORD> recovered, unresolved;
    void PrintSummary(std::ostream& out) const;
    void Write(std::ostream& out) const;
};

// Physical disc coordinates, independent of how the image splits pregaps.
struct Target {
    DWORD lba, first, last;
    bool audio;
};
using Read = std::function<std::optional<PregapCrc::Packet>(const Target&, unsigned pass)>;
using Stop = std::function<bool()>;
enum class Status { Complete, Cancelled, InvalidLayout, CheckpointError };

Status Check(DiscInfo& disc, Report& report, const Read& reread, const Stop& stopped,
    RecoveryCheckpoint* checkpoint = nullptr);
int RetrySpeed(WORD initialKBps, unsigned pass, int maxSpeed = 0);
bool Run(ScsiDrive& drive, DiscInfo& disc, Report& report, int maxSpeed,
    RecoveryCheckpoint* checkpoint = nullptr);
// A later rescue of the main channel or P/R-W must retain a valid Q at this LBA.
void MergeSubchannel(DWORD lba, BYTE* saved, const BYTE* fresh);
}
