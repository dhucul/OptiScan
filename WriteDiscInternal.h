#pragma once
#include "OpticalDrive.h"
#include "BurnFidelity.h"
#include "BurnSource.h"
#include <memory>
#include <string>
#include <vector>
#include <windows.h>

namespace WriteDiscInternal {
    inline DWORD CueEdge(const OpticalDrive::TrackWriteInfo& track) {
        return track.trackNumber == 1 ? 0 : (track.hasPregap ? track.pregapLBA : track.startLBA);
    }

    // No recorder access or fallback prompts. Any Q reconstruction stays in this image.
    BurnFidelity::Image InspectSource(BurnSource& source, const std::wstring& bin,
        const std::wstring& cue, const std::wstring& sub, BurnMode mode, DWORD sectors,
        const std::vector<OpticalDrive::TrackWriteInfo>& tracks, const std::function<bool()>& stopped);

    // Keep the reviewed source locked through drive selection, blanking and write.
    class SourceReview {
        BurnSource source;
        std::wstring bin, cue, sub;
        std::shared_ptr<BurnFidelity::Image> checked;
    public:
        std::shared_ptr<BurnFidelity::Image> Check(const std::wstring& binFile,
            const std::wstring& cueFile, const std::wstring& subFile, BurnMode mode,
            DWORD sectors, const std::vector<OpticalDrive::TrackWriteInfo>& tracks);
    };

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
    // IMAPI takes one contiguous stream per track. Include the first prefix
    // in track 1 and append each internal INDEX 00 to the preceding program.
    // Never bridge a hole left by filtering a data track.
    inline std::vector<OpticalDrive::TrackWriteInfo> ImapiAudioRanges(
        const std::vector<OpticalDrive::TrackWriteInfo>& cue, DWORD sectors) {
        auto streams = cue;
        if (!sectors || cue.empty() || cue.back().endLBA != sectors - 1) return {};
        for (size_t i = 0; i < cue.size(); ++i) {
            const auto& t = cue[i];
            if (!t.isAudio || t.startLBA > t.endLBA || t.endLBA >= sectors) return {};
            const DWORD edge = t.hasPregap ? t.pregapLBA : t.startLBA;
            if (edge > t.startLBA || (i && cue[i-1].endLBA + 1 != edge)) return {};
            if (i) streams[i-1].endLBA = t.startLBA - 1;
            else streams[i].startLBA = 0;
            streams[i].hasPregap = false;
            streams[i].pregapLBA = streams[i].startLBA;
        }
        return streams;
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
