#pragma once
#include "OpticalDrive.h"
#include "BurnFidelity.h"
#include <memory>
#include <string>
#include <vector>
#include <windows.h>

namespace WriteDiscInternal {
    BurnFidelity::Result TryRawPW(ScsiDrive& drive, const std::wstring& bin,
        const std::shared_ptr<BurnFidelity::Image>& image, int speed, bool simulate);
    enum class WriteMethod { RawPW, SAO, ImapiFallback };
    Recording VerifyBurn(ScsiDrive& drive, const std::wstring& bin,
        const BurnFidelity::Image& image, WriteMethod method);

    // Feed SEND CUE SHEET and the SAO write-batch boundaries the very same
    // pauses used by the normalized raw P-W stream. Preserve the input CUE.
    inline void ApplyPlaybackPregaps(const BurnFidelity::Image& image,
        std::vector<OpticalDrive::TrackWriteInfo>& tracks) {
        if (!image.playbackPlanned || image.mode != BurnMode::Playback || tracks.size() != image.tracks.size()) return;
        for (size_t i = 1; i < tracks.size(); ++i) {
            const DWORD edge = image.Expected(image.tracks[i]).edge;
            tracks[i].pregapLBA = edge;
            tracks[i].hasPregap = edge < tracks[i].startLBA;
            tracks[i-1].endLBA = edge - 1;
        }
    }
    std::vector<BYTE> CDTextForRaw(const std::vector<BYTE>& packs);

	// Drive readiness and cache
	bool WaitForDriveReady(ScsiDrive& drive, int timeoutSeconds);
	bool SynchronizeCache(ScsiDrive& drive);

	// Subchannel helpers
	void DeinterleaveSubchannel(const BYTE* raw, BYTE* packed);
	size_t FindTrackForSector(const std::vector<OpticalDrive::TrackWriteInfo>& tracks,
		DWORD binSector, bool& isInPregap);

	// Drive configuration
	bool PrepareDriveForWrite(ScsiDrive& drive, int subchannelMode, bool quiet = false, bool simulate = false);
	bool BuildAndSendCueSheet(ScsiDrive& drive,
		const std::vector<OpticalDrive::TrackWriteInfo>& tracks,
		DWORD totalSectors, int subchannelMode, bool verbose = true, bool quiet = false,
		bool cdTextInLeadIn = false);

	// CD-Text
	bool HasCDTextContent(const std::string& discTitle,
		const std::string& discPerformer,
		const std::vector<OpticalDrive::TrackWriteInfo>& tracks);

	std::vector<BYTE> BuildCDTextPacks(const std::string& discTitle,
		const std::string& discPerformer,
		const std::vector<OpticalDrive::TrackWriteInfo>& tracks);

	bool SendCDTextToDevice(ScsiDrive& drive, const std::vector<BYTE>& packs);
	bool SendCDTextLeadInToDevice(ScsiDrive& drive, const std::vector<BYTE>& packs,
		bool* wroteAnyLeadInFrame = nullptr);
}
