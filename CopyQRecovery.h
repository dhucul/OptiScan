#pragma once
#include "CDStructures.h"
#include "PregapCrc.h"
#include <functional>
#include <iosfwd>

class ScsiDrive;
class RecoveryCheckpoint;

namespace CopyQRecovery {
// Physical addresses of inferred INDEX 01 endpoints. A nonzero lead-out
// comes from a separate drive query, never from the size of the image.
struct ProgramEdge {
    DWORD lba, start;
    int track;
    DWORD leadOut = 0;
};
struct Report {
    size_t checked = 0, reads = 0;
    // CRC-only repairs are a subset of recoveries. Multi-bit reconstructions
    // are a subset of CRC-only repairs, tracked separately for each pass.
    std::vector<DWORD> recovered, unresolved;
    std::vector<DWORD> crcOnly, multiBit, resumed, resumedCrcOnly, resumedMultiBit;
    // INDEX 00 reconstructions are included in the corresponding CRC totals.
    std::vector<DWORD> pregap, resumedPregap;
    struct Original { DWORD lba; PregapCrc::Packet packet; };
    std::vector<Original> originals;
    std::vector<ProgramEdge> programEdges; // includes revalidated checkpoint entries
    std::vector<DWORD> subindexes; // INDEX 02..99, including revalidated checkpoint repairs
    // Disputed packets must not be silently corrected by the writer.
    std::vector<DWORD> vetoed;
    std::vector<std::string> passSpeeds;
    // Menu 1 only. In physical capture order, before Q repairs or offset correction.
    std::vector<std::array<BYTE,SUBCHANNEL_SIZE>> originalPW;
    size_t audioChecked=0, timingErrors=0, displaced=0, recoveredDisplaced=0;
    size_t validatedAudio=0, missingClocks=0;
    void PrintCaptureQuality(std::ostream& out,const char* prefix="") const;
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
using ReadLeadOut = std::function<std::optional<DWORD>()>;
std::optional<DWORD> DecodeLeadOut(const std::array<BYTE,12>& toc, int lastTrack);
enum class Status { Complete, Cancelled, InvalidLayout, CheckpointError };

Status Check(DiscInfo& disc, Report& report, const Read& reread, const Stop& stopped,
    RecoveryCheckpoint* checkpoint = nullptr, const ReadLeadOut& leadOut = {});
// The integrity scan owns only Q packets. The copy path still stores
// complete sectors and optionally writes its recovery checkpoint.
struct ScanSector {
    PregapCrc::Packet packet{};
    std::optional<PregapCrc::Packet> boundaryRead;
    bool retry = false;
    bool omitted = false; // Unsampled quick-scan address. Cannot vote or trigger retries.
};
// In a diagnostic, matching address-valid reads can still violate the
// known track, index or clock. Keep trying until the scan accepts a pair.
using AcceptPair = std::function<bool(size_t, const PregapCrc::Packet&)>;
Status CheckScan(const DiscInfo& layout, std::vector<ScanSector>& samples, Report& report,
    const Read& reread, const Stop& stopped, const ReadLeadOut& leadOut, const AcceptPair& accept,
    bool includeData = false);
Status CheckCopy(DiscInfo& disc, Report& report, const Read& reread, const Stop& stopped,
    const ReadLeadOut& leadOut);
inline constexpr unsigned PassCount = 4;
bool Run(ScsiDrive& drive, DiscInfo& disc, Report& report, int maxSpeed,
    RecoveryCheckpoint* checkpoint = nullptr, const Stop& sourceChanged = {});
// A later rescue of the main channel or P/R-W must retain a valid Q at this LBA.
void MergeSubchannel(DWORD lba, BYTE* saved, const BYTE* fresh);
}
