// ============================================================================
// OpticalDrive.h - Main audio CD copying orchestration
// ============================================================================
#pragma once

#include "DiscTypes.h"
#include "Recording.h"
#include "ScsiDrive.h"
#include "Progress.h"
#include "ConsoleColors.h"
#include <functional>
#include <memory>
#include <string>

enum class PioneerCdCheckScanMode;
struct PioneerCdCheckSummary;
struct SurfaceMapPlot;
namespace WriteDiscInternal { class SourceReview; }
namespace BurnFidelity { enum class Result; struct Image; }
namespace CopyQRecovery { struct Report; }
class RecoveryCheckpoint;
class ArtifactTransaction;

class OpticalDrive {
public:
	OpticalDrive() = default;
	~OpticalDrive() { Close(); }

	// Drive access
    bool Open(wchar_t driveLetter) {
        const bool opened = m_drive.Open(driveLetter);
        if (opened) { m_capabilitiesDetected = false; m_hasAccurateStream = false; }
        return opened;
    }
    void Close() {
        m_drive.Close();
        m_capabilitiesDetected = false;
        m_hasAccurateStream = false;
    }

	// Drive identity / validation forwarders. GetDriveInfo is non-const because
	// the underlying ScsiDrive method is.
	bool GetDriveInfo(std::string& vendor, std::string& model) {
		return m_drive.GetDriveInfo(vendor, model);
	}
	bool IsKnownConfig(DriveSpecificConfig& cfg) const {
		return m_drive.GetDriveSpecificConfig(cfg);
	}
	DriveTier GetDriveTier(std::string* outFamilyName = nullptr) const {
		return m_drive.GetDriveTier(outFamilyName);
	}

	// Configuration menus
	int SelectSpeed();
	int SelectSubchannel();
	int SelectErrorHandling(bool rawImage = false);
	LogOutput SelectLogging(bool* outOk = nullptr);
	int SelectC2Detection();
	int SelectScanSpeed();
	int SelectWriteSpeed();
	int SelectOffset(bool* outOk = nullptr);
	int SelectSecureRipMode(int selectedSpeed = 0);
	SecureRipConfig GetSecureRipConfig(SecureRipMode mode);
	int SelectPregapMode(bool* prepareForWrite = nullptr, bool withSubchannel = false);
	int SelectCacheDefeat();
	int SelectHideCDRMedia();
	int SelectSilentMode();
	int SelectPlextorWriteOptions(bool& outTestWrite, bool& outVariRecEnable, int& outVariRecOffset);

	// TOC reading
	bool ReadTOC(DiscInfo& disc, bool skipPregapScan = false);
	bool ReadFullTOC(DiscInfo& disc);
	bool ReadCDText(DiscInfo& disc);
	bool ReadISRC(DiscInfo& disc);
	bool ReadMCN(DiscInfo& disc);   // Media Catalog Number (UPC/EAN) from Q subchannel
	bool DetectHiddenTrack(DiscInfo& disc);
	bool DetectHiddenLastTrack(DiscInfo& disc);

	// TOC-less disc scan — builds track list from Q subchannel when TOC is bad
	bool ScanDiscWithoutTOC(DiscInfo& disc, int scanSpeed = 4);

	// Disc reading
	bool ReadDisc(DiscInfo& disc, int errorMode,
		std::function<void(int, int)> progress = nullptr);
	bool ReadDiscSecure(DiscInfo& disc, const SecureRipConfig& config,
		SecureRipResult& result, std::function<void(int, int)> progress = nullptr,
		const DiscInfo* cacheLayout = nullptr);
	// Caller already manages a reversible speed request and its readback.
	static constexpr int KeepDriveSpeed = -1;
	bool ReadDiscBurst(DiscInfo& disc, std::function<void(int, int)> progress = nullptr,
		int speedOverride = 0, int errorMode = 2, const DiscInfo* verificationLayout = nullptr);

	// Drive-independent recovery rip: rebuilds hard sectors from cross-read
	// consensus (per-byte majority voting + jitter alignment) rather than
	// trusting the drive's C2.  See RecoveryTypes.h for the strategy.
	bool ReadDiscRecovery(DiscInfo& disc, const RecoveryRipConfig& config,
		RecoveryRipResult& result, std::function<void(int, int)> progress = nullptr,
		const std::wstring& checkpointBasePath = L"", RecoveryCheckpoint* retainedCheckpoint = nullptr);
	bool SaveRecoveryReport(const RecoveryRipResult& result, const std::wstring& filename,
        const CopyQRecovery::Report* q = nullptr);

	// Quality scanning
	// scanSpeed is mandatory on the three error-rate scans: it is both the SET
	// CD SPEED value and the basis for the report's peak-confidence gating, so a
	// silent default of 8 would claim archival confidence for a scan that may
	// have run at the drive's 48x floor.
	bool RunBlerScan(const DiscInfo& disc, BlerResult& result, int scanSpeed);
	bool RunQCheckScan(const DiscInfo& disc, QCheckResult& result, int scanSpeed);
	bool RunStandalonePioneerCdCheck(const DiscInfo& disc,
		PioneerCdCheckScanMode mode, PioneerCdCheckSummary& summary);
	// Shared Pioneer CD Check engine used by the standalone utility and all
	// Pioneer quality workflows. Full scans every measurement window; Quick
	// mirrors the Pioneer utility's 0.05 mm radial sampling mode.
	bool RunPioneerCdCheckMeasurement(const DiscInfo& disc,
		PioneerCdCheckScanMode mode, PioneerCdCheckSummary& summary,
		const char* progressLabel = "  CD Check", const std::function<bool()>& speedAllowed = {},
        bool includePregaps = false);
	void PrintQCheckReport(const QCheckResult& result);
	bool SaveQCheckLog(const QCheckResult& result, const std::wstring& filename);
	bool RunJitterScan(const DiscInfo& disc, JitterResult& result, int scanSpeed = 1);
    using MeasurementReplace = decltype(&MoveFileExW);
    int RunJitterWorkflow(DiscInfo& disc, bool& hasTOC, const std::wstring& workDir,
        MeasurementReplace replace = MoveFileExW, const Cl9pBetaPrompt& requestBeta = {});
	void PrintJitterReport(const JitterResult& result);
	bool SaveJitterLog(const JitterResult& result, const std::wstring& filename,
        const std::function<bool()>& mayPublish = {}, MeasurementReplace replace = MoveFileExW);
    bool RunFeTeScan(const DiscInfo& disc, FeTeResult& result, int scanSpeed = 1);
    int RunFeTeWorkflow(DiscInfo& disc, bool& hasTOC, const std::wstring& workDir,
        MeasurementReplace replace = MoveFileExW);
	void PrintFeTeReport(const FeTeResult& result);
    bool SaveFeTeLog(const FeTeResult& result, const std::wstring& filename,
        const std::function<bool()>& mayPublish = {}, MeasurementReplace replace = MoveFileExW);
	bool RunC2Scan(const DiscInfo& disc, BlerResult& result, int scanSpeed);
	void PrintC2ScanReport(const BlerResult& result, const DiscInfo& disc, int scanSpeed);
	void PrintC2Chart(const BlerResult& result, int width = 60, int height = 10);

	// Output
	bool SaveToFile(const DiscInfo& disc, const std::wstring& basePath);
    bool StageImage(const DiscInfo& disc, const std::wstring& basePath,
        ArtifactTransaction& transaction);
	bool SaveBlerLog(const BlerResult& result, const std::wstring& filename);
	void PrintBlerGraph(const BlerResult& result, int width = 60, int height = 10);
	bool SaveReadLog(const DiscInfo& disc, const std::wstring& filename,
        const CopyQRecovery::Report* q = nullptr);
	bool SaveSecureRipLog(const SecureRipResult& result, const std::wstring& filename,
		const std::string& pregapDiagnostics = {});
	bool GenerateCueSheet(const DiscInfo& disc, const std::wstring& audioFilePath,
		const std::wstring& cueOutputPath);

	// BLER Analysis and Reporting
	void AnalyzeBlerResults(BlerResult& result, const std::vector<DWORD>& errorLBAs, int scanSpeed);
	void PrintBlerReport(const DiscInfo& disc, const BlerResult& result);

	// Disc rot C1 integration
	void AnalyzeC1RotPatterns(const QCheckResult& c1Result,
		DWORD firstLBA, DWORD lastLBA, DiscRotAnalysis& analysis);

	// Offset handling
	int DetectDriveOffset();
	bool DetectDriveOffset(OffsetDetectionResult& result);
	void ApplyOffsetCorrection(DiscInfo& disc, bool splitAtSkippedPregaps = false);

	// Media control
	bool Eject() { return m_drive.Eject(); }

	// Direct drive access (for protection scanning, etc.)
	ScsiDrive& GetDriveRef() { return m_drive; }

	// Enhanced disc rot detection
	bool RunDiscRotScan(DiscInfo& disc, DiscRotAnalysis& result, int scanSpeed, bool deferAdvice = false);
	bool TestReadConsistency(DWORD lba, int passes, int& inconsistentCount,
		const std::vector<std::pair<DWORD, DWORD>>& audioRanges, int bufferSizeKB, bool& cacheCleared);
	void AnalyzeErrorPatterns(const std::vector<DWORD>& errorLBAs, DiscRotAnalysis& result);
	void PrintDiscRotReport(const DiscRotAnalysis& result);
	bool SaveDiscRotLog(const DiscRotAnalysis& result, const std::wstring& filename);

	// Additional disc rot detection
	bool RunSpeedComparisonTest(DiscInfo& disc, std::vector<SpeedComparisonResult>& results,
		SpeedComparisonSummary* summary = nullptr);
	enum class LeadAreaResult { Failed, Completed, CompletedWithWarnings };
	LeadAreaResult CheckLeadAreas(DiscInfo& disc, int scanSpeed = 4);
	bool GenerateSurfaceMap(DiscInfo& disc, const std::wstring& filename, int scanSpeed = 8,
	                       std::shared_ptr<const SurfaceMapPlot>* finalMap = nullptr);

	// Additional error detection methods
	bool RunMultiPassVerification(DiscInfo& disc, std::vector<MultiPassResult>& results,
		int passes = 3, int scanSpeed = 8, MultiPassMode mode = MultiPassMode::Adaptive,
        MultiPassSummary* summary = nullptr, const std::wstring& workDir = {});
	bool AnalyzeAudioContent(DiscInfo& disc, AudioAnalysisResult& result, int scanSpeed = 1);
	bool RunSeekTimeAnalysis(DiscInfo& disc, std::vector<SeekTimeResult>& results);
    // Reports affected sectors from the original scan. Analysis is read-only.
    bool VerifySubchannelIntegrity(const DiscInfo& disc, int& errorCount, int scanSpeed = 8,
        bool* logSaveFailed = nullptr);
	bool RunComprehensiveScan(DiscInfo& disc, ComprehensiveScanResult& result, int speed = 8);
	void PrintComprehensiveReport(const ComprehensiveScanResult& result);
	bool SaveComprehensiveReport(const ComprehensiveScanResult& result, const std::wstring& filename);

	// Subchannel burn verification
    void VerifyPreparedSubchannels(const BurnFidelity::Image& image, bool rawWritten,
        SubchannelBurnResult& result, std::ostream& log, const std::function<bool()>& sameMedium);
	bool VerifySubchannelBurnStatus(const DiscInfo& disc, SubchannelBurnResult& result, int scanSpeed = 8,
		bool fullScan = false, const std::wstring& sourceSub = {}, bool* logSaveFailed = nullptr);

	// Enhanced error checking
	bool ValidateDiscStructure(const DiscInfo& disc, std::vector<std::string>& issues);
	bool VerifyWrittenFile(const std::wstring& filename, const DiscInfo& disc,
		std::vector<DWORD>& mismatchedSectors);
	bool VerifyWrittenArtifacts(const std::wstring& basePath, const DiscInfo& disc,
		std::vector<DWORD>& mismatchedSectors);
	bool CheckDiskSpace(const std::wstring& path, DWORD sectorsNeeded);
	bool RunPreflightChecks(DiscInfo& disc, std::vector<std::string>& warnings);
	ErrorStatistics CalculateErrorStatistics(const DiscInfo& disc);

	// CRC verification
	uint32_t CalculateTrackCRC(const DiscInfo& disc, int trackIndex);
	bool VerifyTrackCRCs(const DiscInfo& disc, std::vector<CRCVerification>& results);
	bool CompareDiscCRCs(const std::vector<std::pair<int, uint32_t>>& originalCRCs,
		const std::vector<std::pair<int, uint32_t>>& copyCRCs);
	int DetectSampleOffset(const std::vector<std::vector<BYTE>>& origSectors,
		const std::vector<std::vector<BYTE>>& copySectors,
		int maxOffsetSamples = 3000);
	void ApplySampleOffset(std::vector<std::vector<BYTE>>& rawSectors, int offsetSamples);

	// Drive capabilities
	bool DetectDriveCapabilities(DriveCapabilities& caps);
	int RunDriveCapabilities();
	void PrintDriveCapabilities(const DriveCapabilities& caps, const DriveCharacterization& result,
		QuickC2::Reporting reporting);
	void PrintDriveCharacterization(const DriveCharacterization& result);
	// No sectors are written. Failure to restore the exact page is fatal.
	bool ProbeCDTextWritePaths(const std::function<bool()>& current);

	// Disc fingerprinting
	bool GenerateDiscFingerprint(const DiscInfo& disc, DiscFingerprint& fingerprint);
	bool CalculateCDDBId(const DiscInfo& disc, CDDBFingerprint& cddb);
	bool CalculateMusicBrainzId(const DiscInfo& disc, MusicBrainzFingerprint& mb);
	bool CalculateAccurateRipId(const DiscInfo& disc, AccurateRipFingerprint& ar);
	bool CalculateAudioFingerprint(const DiscInfo& disc, AudioFingerprint& audio);
	void PrintDiscFingerprint(const DiscFingerprint& fingerprint);
	bool SaveDiscFingerprint(const DiscFingerprint& fingerprint, const std::wstring& filename);

	// C2 validation
	struct C2Validation {
		enum class Status { Aborted, Unavailable, Incomplete, Mismatch, Consistent, Activity };
		Status status = Status::Aborted;
		bool advisory = false;  // Observed positive pointers mapped to independently confirmed changes.
		C2Mode method = C2Mode::NotSupported;
		bool changedFormat = false, mediumChanged = false;
		bool Completed() const { return status == Status::Consistent || status == Status::Activity; }
	};
	C2Validation ValidateC2Accuracy(DiscInfo& disc, bool forRip = false);

	// Display drive-specific recommendations
	std::string GetDriveRecommendation() {
		return m_drive.GetDriveRecommendationText();
	}

	// Chipset / controller identification
	bool DetectChipset(ChipsetInfo& info);
	static void PrintChipsetInfo(const ChipsetInfo& info);

	// ── Disk Writing Operations ─────────────────────────────────────
    // For captured audio images, negotiate raw P-W on the selected recorder.
    // Confirm SAO fallback before writing. Simulation never enters a real IMAPI session.
	Recording WriteDisc(const std::wstring& binFile,
		const std::wstring& cueFile, const std::wstring& subFile,
		int speed, bool usePowerCalibration, bool discAlreadyBlanked = false,
		BurnMode mode = BurnMode::Playback, bool simulate = false,
        WriteDiscInternal::SourceReview* review = nullptr,
        WriteDiscInternal::ErasePolicy erasePolicy = WriteDiscInternal::ErasePolicy::PromptIfNeeded);

	// Report only validated CD-R/CD-RW status. Unknown or inconsistent data fails closed.
	bool CheckRewritableDisk(bool& isFull, bool& isRewritable, bool quiet = false,
		bool* outIsBlank = nullptr);

	// Every caller must confirm the selected target immediately before erasure.
	[[nodiscard]] EraseResult BlankRewritableDisk(bool quickBlank);

	bool PerformPowerCalibration();

	bool VerifyWriteCompletion(const std::wstring& binFile);

	// ── Production Write Implementation ───────────────────────────
	struct TrackWriteInfo {
		int trackNumber;
		DWORD startLBA;
		DWORD endLBA;
		DWORD pregapLBA;
		bool isAudio;
		bool hasPregap;        // INDEX 00 from the CUE or validated playback timing
		int dataMode;          // 0=audio, 1=MODE1/2352, 2=MODE2/2352
		std::string isrcCode;
		std::string title;     // CD-Text: track title from CUE TITLE command
		std::string performer; // CD-Text: track performer from CUE PERFORMER command
		bool preEmphasis = false;
	};

    bool LoadWriteSource(const std::wstring& binFile, const std::wstring& cueFile,
        const std::wstring& subFile, std::vector<TrackWriteInfo>& tracks,
        DWORD& totalSectors, std::string& discTitle, std::string& discPerformer,
        std::string& discMCN, bool printLayout = true);
    bool ValidatePreparedImage(const std::wstring& bin, const std::wstring& cue) {
        std::vector<TrackWriteInfo> tracks;
        DWORD sectors = 0;
        std::string title, performer, catalog;
        return LoadWriteSource(bin, cue, L"", tracks, sectors, title, performer, catalog);
    }

	bool ParseCueSheet(const std::wstring& cueFile,
		std::vector<TrackWriteInfo>& tracks);
	// Overload that also extracts disc-level CD-Text metadata and MCN
	bool ParseCueSheet(const std::wstring& cueFile,
		std::vector<TrackWriteInfo>& tracks,
		std::string& discTitle, std::string& discPerformer,
		std::string& discMCN, bool printLayout = true, DWORD imageSectors = MAXDWORD);

	bool WriteAudioSectors(const std::wstring& binFile,
		const std::wstring& subFile,
		const std::vector<TrackWriteInfo>& tracks,
		DWORD totalSectors,
		bool hasSubchannel,
		bool needsDeinterleave = false,
		int subchannelMode = 0,
		const std::string& discMCN = "");

	bool VerifyWrittenDisc(const std::vector<TrackWriteInfo>& tracks);

	// IMAPI2 fallback path used when the drive rejects raw-SCSI CUE SHEET writes.
	BurnFidelity::Result WriteDiscIMAPI(const std::wstring& binFile,
		const std::vector<TrackWriteInfo>& tracks,
		DWORD totalSectors, int speed);

	// Disc balance / wobble detection
	bool CheckDiscBalance(DiscInfo& disc, int& balanceScore, std::string* savedReport = nullptr,
        Diagnostics::History* history = nullptr);

private:
    bool RecheckC2(QCheckResult& result, int bufferKB, Diagnostics::QualityMedium& medium,
        BalanceProbeEvidence& evidence, const DiscRot::AudioRanges& audio, int speedLimitKB=0);
	bool RunSubchannelScan(const DiscInfo& disc, int& errorCount, int speed,
		SubchannelBurnResult* burn, const std::wstring& sourceSub, bool* logSaveFailed,
		MultiPassQ* multi = nullptr, const BurnFidelity::Image* prepared = nullptr,
        const std::function<bool()>& sameMedium = {});
	ScsiDrive m_drive;
	// A missing serial number limits reuse to this open device handle.
	struct C2History {
		uint64_t session = 0;
		std::string identity;
		std::array<QuickC2::Reporting, 4> results{};
	} m_c2History;
	QuickC2::Reporting C2Profile(C2Mode method);
	void RememberC2(const C2Validation& result, QuickC2::Evidence* scan, bool forRip = false);
	C2Validation MeasureC2(const DiscInfo& disc, bool forRip, QuickC2::Evidence* scan,
		const std::optional<MediaIdentity>& expected);
    bool CollectC2Sectors(const DiscInfo& disc, BlerResult& result, int scanSpeed, bool detailed,
        const DiscRot::AudioRanges& ranges, Diagnostics::QualityMedium& medium, BalanceProbeEvidence& evidence);
    bool RunC2Sweep(const DiscInfo& disc, BlerResult& result, int scanSpeed, bool detailed);
    bool CheckScanReporting(const DiscInfo& disc, QuickC2::Evidence& scan,
		Diagnostics::QualityMedium& medium, BalanceProbeEvidence& evidence);
	bool m_hasAccurateStream = false;            // Cached from DetectDriveCapabilities
	bool m_capabilitiesDetected = false;         // Whether capabilities have been queried

	// Ensure drive capabilities have been queried at least once
	void EnsureCapabilitiesDetected();

	// Internal constants
	static constexpr int MAX_RETRIES = 5;
	static constexpr int RETRY_SPEED_REDUCTION = 4;

	// Internal reading methods
	bool ReadSectorWithRetry(DWORD lba, BYTE* data, int sectorSize, bool isAudio,
		bool includeSubchannel, int& retryCount, bool detectC2, int* c2Errors);
	bool ReadSectorSecure(DWORD lba, BYTE* data, int sectorSize, bool isAudio,
		const SecureRipConfig& config, SecureSectorResult& result,
		const std::function<bool()>& prepareReread);
	// Recovery-rip per-sector consensus rescue. Rebuilds the 2352-byte audio
	// payload of one hard sector into audioOut by aligned per-byte voting.
	bool RescueSectorConsensus(DWORD lba, BYTE* audioOut, const RecoveryRipConfig& cfg,
		DWORD maxLBA, bool c2TieBreak, RecoverySectorResult& sr,
		int coordinateOffsetSamples = 0, const std::function<bool()>& prepareReread = {});
	bool DefeatDriveCache(DWORD currentLBA, DWORD maxLBA = 0);
	bool FlushDriveCache();
	uint32_t HashSector(const BYTE* data, int size);
	uint32_t CalculateSectorHash(const BYTE* data);

	// Shared utility
	DWORD CalculateTotalAudioSectors(const DiscInfo& disc) const;

	// Pioneer vendor-scan fallback for the per-sector C2 scans (display options
	// 7 "C2 Error Scan" and 8 "BLER Scan"). On Pioneer BD burners (e.g. BDR-S13U)
	// the per-sector READ CD C2 area reads all-zero. The 0x3B/0x3C path supplies
	// BLER and diagnostic E22, but verified C2/E32 remains marked unavailable
	// unless the separate CD Check cross-check succeeds. Distinguish a backend
	// that does not apply from one that was selected but failed, so callers never
	// fall through to a known-unreliable all-zero C2 path after a vendor failure.
	enum class PioneerQualityFallbackResult { NotApplicable, Completed, Failed };
	PioneerQualityFallbackResult RunPioneerVendorQualityFallback(const DiscInfo& disc, BlerResult& result,
		int scanSpeed, const char* featureLabel);

	// Pioneer CU cross-check for the vendor quality scan (option 6). The Pioneer
	// 0x3B/0x3C vendor scan reports C1 (BLER) and the E22 second-stage counter
	// but no uncorrectable (E32/CU) figure. This runs the separate Pioneer CD
	// Check (0xE6+0x300000) protocol over the same audio range to obtain a real
	// uncorrectable measurement, filling the pioneerCdCheck* fields of `result`.
	// Returns true only when the CD Check produced valid data. Returns immediately on
	// non-Pioneer drives and on Pioneer firmware that dropped the protocol (e.g.
	// BDR-S13U: the start command fails fast). Cancellable via ESC/Ctrl+C.
	bool RunPioneerCdCheckCrosscheck(const DiscInfo& disc, QCheckResult& result);

	// Disc rot analysis helpers
	void ClassifyZone(DWORD lba, DWORD firstLBA, DWORD lastLBA, int c2Errors, DiscZoneStats& zones);
	int CalculateClusterTolerance(int scanSpeed);
	void DetectErrorClusters(const std::vector<DWORD>& errorLBAs, std::vector<ErrorCluster>& clusters, int scanSpeed = 8);
	std::string AssessRotRisk(const DiscRotAnalysis& result);

	// Fingerprint helpers
	int CDDBSum(int n);
	std::string Base64Encode(const BYTE* data, size_t length);
	void SHA1Hash(const BYTE* data, size_t length, BYTE* output);

	// BLER Report Helpers
	void PrintBlerZoneStats(const BlerResult& result);
	void PrintBlerClusters(const BlerResult& result);
	void PrintBlerWorstSectors(const BlerResult& result);
	void PrintBlerDensityDistribution(const BlerResult& result);
};
