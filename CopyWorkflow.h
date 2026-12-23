#pragma once
#include "OpticalDrive.h"
#include <iosfwd>
#include <string>
#include <vector>

enum class CopyVerificationStatus {
	NotPerformed,
	Verified,
	Mismatch,
	Inconclusive
};

void PrintCopyResults(std::ostream& out, OpticalDrive& copier, const DiscInfo& disc,
    const std::wstring& base, CopyVerificationStatus audio, const CopyQRecovery::Report& q,
    const RecoveryRipResult* recovery = nullptr, bool prepared = false);

// Copy Disc option 4 only. Review the selected session before reading audio.
struct PlaybackCopyWarnings {
    std::string unresolved;
    std::string preEmphasis;
};
PlaybackCopyWarnings ReviewPlaybackCopy(const DiscInfo& disc, bool generateSubchannel);
// The caller supplies a disposable image after audio verification.
bool PreparePlaybackCopy(DiscInfo& image, bool generateSubchannel);

namespace DiscCopy {
uint64_t SpaceRequired(const DiscInfo& disc, bool generateSub, const SecureRipConfig& config);
bool MissingAudio(const DiscInfo& disc);
bool MustAbort(const DiscInfo& disc, int errorMode, bool invalidData);
void CorrectOffset(OpticalDrive& drive, DiscInfo& disc);
bool StageLogs(OpticalDrive& drive, const DiscInfo& disc, const CopyQRecovery::Report& q,
	const SecureRipResult* secure, ArtifactTransaction& publication, const std::wstring& base,
	std::vector<std::wstring>& artifacts);
}

bool RunCopyWorkflow(OpticalDrive& copier, DiscInfo& disc,
	const std::wstring& workDir,
	CopyVerificationStatus* outVerificationStatus = nullptr);
// `audioDrive` is updated in place when the user picks a different burner drive
// at the start of the workflow (so callers' cached drive letter stays in sync).
void RunWriteDiscWorkflow(OpticalDrive& copier, const std::wstring& workDir,
	                          wchar_t& audioDrive, int* outStatus = nullptr);
