#define NOMINMAX
#include "../AccurateRip.h"
#include "../ImageSource.h"
#include "../BurnSource.h"
#include "../ArtifactTransaction.h"
#include "../WriteDiscInternal.h"
#include "../BurnFidelity.h"
#include "../CopyQRecovery.h"
#include "../CopyWorkflow.h"
#include "../InterruptHandler.h"
#include "../OpticalDrive.h"
#include "../DiscCrcComparison.h"
#include "../DriveCapabilityParsing.h"
#include "../Preservation.h"
#include "../RecoveryCheckpoint.h"
#include "../ScanResults.h"
#include <windows.h>
#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

// Defined in CueSheetImportTests.cpp; returns its own failure count.
int RunCueSheetImportTests();
int RunAuditRegressionTests();
int RunBurnFidelityTests();
int RunCopyQRecoveryTests(const std::wstring& checkpointPath);
int RunWriteRetryTests(const std::filesystem::path& temp);
int RunScanQualityTests();
int RunDiscRotTests();
int RunDiagnosticEvidenceTests(const std::filesystem::path& temp);
int RunMenuDiagnosticTests(const std::filesystem::path& folder);
bool RunSecureCapture(OpticalDrive& drive, DiscInfo& disc, int successfulAttempt);
int RunBalanceAssessmentTests();
int RunHardwareSweepTests();
int RunSpeedReportTests();
int RunScanConsistencyTests();
int RunScanPreparationTests();

namespace {

int failures = 0;

void Check(bool condition, const char* message) {
	if (condition) {
		std::cout << "[PASS] " << message << "\n";
	}
	else {
		std::cerr << "[FAIL] " << message << "\n";
		failures++;
	}
}

std::array<uint32_t, 256> BuildEdcTable() {
	std::array<uint32_t, 256> table{};
	uint32_t index = 0;
	for (uint32_t& entry : table) {
		uint32_t value = index++;
		for (int bit = 0; bit < 8; ++bit)
			value = (value >> 1) ^ ((value & 1) ? 0xD8018001u : 0u);
		entry = value;
	}
	return table;
}

uint32_t Edc(const BYTE* data, size_t size) {
	static auto table = BuildEdcTable();
	uint32_t result = 0;
	for (size_t i = 0; i < size; ++i)
		result = (result >> 8) ^ table[(result ^ data[i]) & 0xFF];
	return result;
}

void PutLe32(BYTE* data, uint32_t value) {
	data[0] = static_cast<BYTE>(value);
	data[1] = static_cast<BYTE>(value >> 8);
	data[2] = static_cast<BYTE>(value >> 16);
	data[3] = static_cast<BYTE>(value >> 24);
}

void PutBe16(BYTE* data, uint16_t value) {
	data[0] = static_cast<BYTE>(value >> 8);
	data[1] = static_cast<BYTE>(value);
}

void PutBe32(BYTE* data, uint32_t value) {
	data[0] = static_cast<BYTE>(value >> 24);
	data[1] = static_cast<BYTE>(value >> 16);
	data[2] = static_cast<BYTE>(value >> 8);
	data[3] = static_cast<BYTE>(value);
}

std::vector<std::vector<BYTE>> MakeAudioSectors(size_t sectorCount) {
	return std::vector<std::vector<BYTE>>(
		sectorCount, std::vector<BYTE>(AUDIO_SECTOR_SIZE, 0));
}

void PutAudioFrame(std::vector<std::vector<BYTE>>& sectors,
	size_t frameIndex, uint32_t value) {
	constexpr size_t framesPerSector = AUDIO_SECTOR_SIZE / 4;
	const size_t sector = frameIndex / framesPerSector;
	const size_t byteOffset = (frameIndex % framesPerSector) * 4;
	PutLe32(sectors[sector].data() + byteOffset, value);
}

uint32_t GetAudioFrame(const std::vector<std::vector<BYTE>>& sectors,
	size_t frameIndex) {
	constexpr size_t framesPerSector = AUDIO_SECTOR_SIZE / 4;
	const size_t sector = frameIndex / framesPerSector;
	const size_t byteOffset = (frameIndex % framesPerSector) * 4;
	const BYTE* data = sectors[sector].data() + byteOffset;
	return static_cast<uint32_t>(data[0]) |
		(static_cast<uint32_t>(data[1]) << 8) |
		(static_cast<uint32_t>(data[2]) << 16) |
		(static_cast<uint32_t>(data[3]) << 24);
}

void FillDeterministicAudio(std::vector<std::vector<BYTE>>& sectors,
	uint32_t seed) {
	constexpr size_t framesPerSector = AUDIO_SECTOR_SIZE / 4;
	uint32_t state = seed;
	for (size_t frame = 0; frame < sectors.size() * framesPerSector; ++frame) {
		state ^= state << 13;
		state ^= state >> 17;
		state ^= state << 5;
		PutAudioFrame(sectors, frame, state);
	}
}

uint32_t CalculateFrame450Reference(
	const std::vector<std::vector<BYTE>>& sectors) {
	constexpr size_t framesPerSector = AUDIO_SECTOR_SIZE / 4;
	constexpr size_t frame450Start = 450 * framesPerSector;
	uint32_t checksum = 0;
	for (size_t i = 0; i < framesPerSector; ++i) {
		checksum += GetAudioFrame(sectors, frame450Start + i) *
			static_cast<uint32_t>(i + 1);
	}
	return checksum;
}

void BuildEccTables(std::array<BYTE, 256>& forward,
	std::array<BYTE, 256>& backward) {
	for (int i = 0; i < 256; ++i) {
		int value = i << 1;
		if (value & 0x100) value ^= 0x11D;
		forward[i] = static_cast<BYTE>(value);
		backward[i ^ value] = static_cast<BYTE>(i);
	}
}

void Ecc(const BYTE* source, int majorCount, int minorCount,
	int majorMult, int minorInc, BYTE* destination) {
	static std::array<BYTE, 256> forward{};
	static std::array<BYTE, 256> backward{};
	static bool initialized = false;
	if (!initialized) {
		BuildEccTables(forward, backward);
		initialized = true;
	}
	int size = majorCount * minorCount;
	for (int major = 0; major < majorCount; ++major) {
		int index = (major >> 1) * majorMult + (major & 1);
		BYTE a = 0, b = 0;
		for (int minor = 0; minor < minorCount; ++minor) {
			BYTE value = source[index];
			index += minorInc;
			if (index >= size) index -= size;
			a ^= value;
			b ^= value;
			a = forward.at(a);
		}
		a = backward.at(static_cast<BYTE>(forward.at(a) ^ b));
		destination[major] = a;
		destination[major + majorCount] = a ^ b;
	}
}

std::array<BYTE, AUDIO_SECTOR_SIZE> MakeMode1Sector(DWORD lba) {
	std::array<BYTE, AUDIO_SECTOR_SIZE> sector{};
	sector[0] = 0;
	std::fill(sector.begin() + 1, sector.begin() + 11, static_cast<BYTE>(0xFF));
	sector[11] = 0;
	DWORD absolute = lba + 150;
	sector[12] = BinToBcd(static_cast<BYTE>(absolute / (60 * 75)));
	sector[13] = BinToBcd(static_cast<BYTE>((absolute / 75) % 60));
	sector[14] = BinToBcd(static_cast<BYTE>(absolute % 75));
	sector[15] = 1;
	for (int i = 16; i < 2064; ++i)
		sector[i] = static_cast<BYTE>((i * 17 + 31) & 0xFF);
	PutLe32(sector.data() + 2064, Edc(sector.data(), 2064));
	Ecc(sector.data() + 12, 86, 24, 2, 86, sector.data() + 2076);
	Ecc(sector.data() + 12, 52, 43, 86, 88, sector.data() + 2248);
	return sector;
}

std::array<BYTE, AUDIO_SECTOR_SIZE> MakeMode2Sector(DWORD lba, bool form2) {
	std::array<BYTE, AUDIO_SECTOR_SIZE> sector{};
	sector[0] = 0;
	std::fill(sector.begin() + 1, sector.begin() + 11, static_cast<BYTE>(0xFF));
	sector[11] = 0;
	DWORD absolute = lba + 150;
	sector[12] = BinToBcd(static_cast<BYTE>(absolute / (60 * 75)));
	sector[13] = BinToBcd(static_cast<BYTE>((absolute / 75) % 60));
	sector[14] = BinToBcd(static_cast<BYTE>(absolute % 75));
	sector[15] = 2;
	sector[16] = 1;       // File number.
	sector[17] = 2;       // Channel number.
	sector[18] = form2 ? 0x28 : 0x08; // Data, plus Form 2 when requested.
	sector[19] = 0;
	std::copy_n(sector.begin() + 16, 4, sector.begin() + 20);

	const int payloadEnd = form2 ? 2348 : 2072;
	for (int i = 24; i < payloadEnd; ++i)
		sector[i] = static_cast<BYTE>((i * 29 + 7) & 0xFF);

	if (form2) {
		PutLe32(sector.data() + 2348, Edc(sector.data() + 16, 2332));
	}
	else {
		PutLe32(sector.data() + 2072, Edc(sector.data() + 16, 2056));
		auto eccSource = sector;
		std::fill(eccSource.begin() + 12, eccSource.begin() + 16,
			static_cast<BYTE>(0));
		Ecc(eccSource.data() + 12, 86, 24, 2, 86,
			eccSource.data() + 2076);
		Ecc(eccSource.data() + 12, 52, 43, 86, 88,
			eccSource.data() + 2248);
		std::copy(eccSource.begin() + 2076, eccSource.end(),
			sector.begin() + 2076);
	}
	return sector;
}

std::array<BYTE, AUDIO_SECTOR_SIZE> MakeMode2FormlessSector(DWORD lba) {
	std::array<BYTE, AUDIO_SECTOR_SIZE> sector{};
	sector[0] = 0;
	std::fill(sector.begin() + 1, sector.begin() + 11, static_cast<BYTE>(0xFF));
	sector[11] = 0;
	DWORD absolute = lba + 150;
	sector[12] = BinToBcd(static_cast<BYTE>(absolute / (60 * 75)));
	sector[13] = BinToBcd(static_cast<BYTE>((absolute / 75) % 60));
	sector[14] = BinToBcd(static_cast<BYTE>(absolute % 75));
	sector[15] = 2;
	for (int i = 16; i < AUDIO_SECTOR_SIZE; ++i)
		sector[i] = static_cast<BYTE>((i * 37 + 11) & 0xFF);
	return sector;
}

DiscInfo MakeDisc() {
	DiscInfo disc;
	TrackInfo track;
	track.trackNumber = 1;
	track.startLBA = 0;
	track.pregapLBA = 0;
	track.endLBA = 1;
	track.isAudio = true;
	disc.tracks.push_back(track);
	disc.leadOutLBA = 2;
	disc.includeSubchannel = true;
	return disc;
}

} // namespace

std::array<BYTE, AUDIO_SECTOR_SIZE> RecoveryMode1Sector(DWORD lba) {
	return MakeMode1Sector(lba);
}

// This linear integration harness deliberately keeps several small sector
// fixtures alive together.  Its ~25 KB stack frame is bounded and nonrecursive.
#pragma warning(suppress: 6262)
int main() {
	std::cout << std::unitbuf;
	std::cerr << std::unitbuf;

	QCheckResult qcheckStability;
	Check(ClassifyQCheckC2Stability(qcheckStability) ==
		QCheckC2Stability::NoActivity,
		"Q-Check classifies a C2-clean primary pass as no observed activity");
	qcheckStability.totalC2 = 12;
	Check(ClassifyQCheckC2Stability(qcheckStability) ==
		QCheckC2Stability::RecheckIncomplete,
		"Q-Check retains primary C2 when verification is unavailable");
	qcheckStability.c2RecheckCompleted = true;
	Check(ClassifyQCheckC2Stability(qcheckStability) ==
		QCheckC2Stability::RecheckIncomplete,
		"Q-Check does not accept a sample-less verification pass as clean");
	qcheckStability.c2RecheckSamples.push_back(QCheckSample{});
	Check(ClassifyQCheckC2Stability(qcheckStability) ==
		QCheckC2Stability::RecheckIncomplete,
		"Q-Check does not accept unknown coverage as a clean verification pass");
	qcheckStability.graphSectors = 75;
	qcheckStability.c2RecheckSamples.front().measuredSectors = 75;
	Check(ClassifyQCheckC2Stability(qcheckStability) ==
		QCheckC2Stability::RecheckCountersUnverified,
		"Full coverage alone cannot verify an all-zero decoder recheck");
	qcheckStability.c2RecheckSamples.front().c1 = qcheckStability.c2RecheckTotalC1 = 1;
	Check(ClassifyQCheckC2Stability(qcheckStability) ==
		QCheckC2Stability::RecheckUnverified,
		"Full coverage without established cache eviction cannot establish a clean recheck");
	qcheckStability.recheckStartupCacheCleared = true;
    qcheckStability.startupCacheCleared = true;
    Check(ClassifyQCheckC2Stability(qcheckStability)==QCheckC2Stability::ConditionsUnverified,
        "Q-Check requires speed evidence and primary coverage before claiming intermittence");
    qcheckStability.samples.push_back({0,0,12,0,0,75});
    for (int i=0;i<2;++i) {
        qcheckStability.speed.Record(true,1764);
        qcheckStability.recheckSpeed.Record(true,1764);
    }
	Check(ClassifyQCheckC2Stability(qcheckStability) ==
		QCheckC2Stability::Intermittent,
		"Q-Check treats a clean verification pass as intermittent");
	qcheckStability.c2RecheckTotal = 3;
	Check(ClassifyQCheckC2Stability(qcheckStability) ==
		QCheckC2Stability::LocationUnknown,
		"C2 totals without measured locations cannot establish a repeat in the same window");
	// Exercise geometric overlap independently of complete pass coverage.
	qcheckStability.c2RecheckSamples.front().c2 = 3;
	qcheckStability.c2RecheckSamples.front().lba = 74;
	Check(CompareQCheckC2Windows(qcheckStability) ==
		QCheckC2Stability::Reproducible,
		"A one-sector intersection counts as overlapping C2 windows");
	qcheckStability.c2RecheckSamples.front().lba = 75;
	Check(ClassifyQCheckC2Stability(qcheckStability) ==
		QCheckC2Stability::DifferentWindows,
		"Adjacent C2 windows do not overlap");
	qcheckStability.c2RecheckTotalCU = 1;
	Check(ClassifyQCheckC2Stability(qcheckStability) ==
		QCheckC2Stability::Unrecoverable,
		"Q-Check gives verification-pass CU the highest severity");
	QCheckResult partialRecheckC2;
	partialRecheckC2.totalC2 = 4;
	partialRecheckC2.c2RecheckAttempted = true;
	partialRecheckC2.c2RecheckTotal = 2;
	partialRecheckC2.samples.push_back({75, 0, 4, 0, 0, 10});
	partialRecheckC2.c2RecheckSamples.push_back({75, 0, 2, 0, 0, 10});
	Check(ClassifyQCheckC2Stability(partialRecheckC2) ==
		QCheckC2Stability::OverlapUnverified,
		"Q-Check retains overlapping C2 without claiming repeatability on an incomplete pass");
	QCheckResult partialRecheckCU;
	partialRecheckCU.totalC2 = 4;
	partialRecheckCU.c2RecheckAttempted = true;
	partialRecheckCU.c2RecheckTotalCU = 1;
	Check(ClassifyQCheckC2Stability(partialRecheckCU) ==
		QCheckC2Stability::Unrecoverable,
		"Q-Check retains CU from an incomplete verification pass");

	// MMC Mode Page 2Ah: exercise the corrected DVD masks, C2/R-W/Q
	// distinction, changer mechanism values, and speed descriptor offsets.
	std::vector<BYTE> mode2A(40, 0);
	mode2A[0] = 0x2A;
	mode2A[1] = 38;
	mode2A[2] = 0x20; // DVD-RAM read alone still means the drive reads DVD.
	mode2A[3] = 0x24; // DVD-RAM write + test write.
	mode2A[4] = 0xC1; // BUF + multisession + hardware audio play.
	mode2A[5] = 0x1F; // C2 + corrected R-W + raw R-W + accurate + CD-DA.
	mode2A[6] = static_cast<BYTE>((4 << 5) | 0x09); // individual changer, eject, lock.
	mode2A[7] = 0x03;
	PutBe16(mode2A.data() + 8, 8467);
	PutBe16(mode2A.data() + 12, 4096);
	PutBe16(mode2A.data() + 14, 2822);
	PutBe16(mode2A.data() + 18, 8467);
	PutBe16(mode2A.data() + 20, 1764);
	PutBe16(mode2A.data() + 28, 706);
	PutBe16(mode2A.data() + 30, 2);
	PutBe16(mode2A.data() + 34, 706);
	PutBe16(mode2A.data() + 38, 8467);
	DriveCapabilities modeCaps;
	Check(DriveCapabilityParsing::ParseModePage2A(
		mode2A.data(), mode2A.size(), modeCaps),
		"Mode Page 2Ah parses a normalized complete response");
	Check(modeCaps.readsDVD && modeCaps.writesDVDRAM,
		"DVD capability includes the distinct DVD-RAM bits");
	Check(modeCaps.supportsC2ErrorReporting
		&& modeCaps.supportsSubchannelRaw
		&& modeCaps.supportsSubchannelDeinterleaved
		&& !modeCaps.supportsSubchannelQ,
		"Mode Page 2Ah does not mislabel corrected R-W as formatted Q");
	Check(modeCaps.loadingMechanism == 4 && modeCaps.isChanger,
		"MMC loading mechanism 4 is an individual-disc changer");
	Check(modeCaps.supportedWriteSpeeds == std::vector<int>({ 706, 8467 }),
		"Mode Page 2Ah uses its 4-byte write-speed descriptors");
	Check(modeCaps.maxWriteSpeedKB == 8467 && modeCaps.currentWriteSpeedKB == 706,
		"Mode Page 2Ah keeps maximum and selected write-speed fields distinct");

	// GET CONFIGURATION Feature 0000h: profile list is the authoritative
	// whole-drive media capability source, independent of current media.
	const std::vector<WORD> profileCodes = {
		0x0008, 0x0009, 0x000A, 0x0010, 0x0011, 0x0012,
		0x001A, 0x0040, 0x0041, 0x0043
	};
	std::vector<BYTE> profileResponse(12 + profileCodes.size() * 4, 0);
	PutBe32(profileResponse.data(), static_cast<uint32_t>(profileResponse.size() - 4));
	PutBe16(profileResponse.data() + 6, 0x0008);
	profileResponse[11] = static_cast<BYTE>(profileCodes.size() * 4);
	for (size_t i = 0; i < profileCodes.size(); ++i)
		PutBe16(profileResponse.data() + 12 + i * 4, profileCodes[i]);
	DriveCapabilities profileCaps;
	Check(DriveCapabilityParsing::ParseProfileListResponse(
		profileResponse.data(), profileResponse.size(), profileCaps),
		"GET CONFIGURATION Profile List parses successfully");
	Check(profileCaps.currentMediaProfile == 0x0008
		&& profileCaps.currentMediaType == "CD-ROM",
		"Current MMC profile identifies loaded media");
	Check(profileCaps.writesCDR && profileCaps.writesCDRW
		&& profileCaps.writesDVD && profileCaps.writesDVDRAM
		&& profileCaps.writesBD && profileCaps.readsBD,
		"Profile List supplies complete CD, DVD, DVD-RAM, and BD capabilities");

	DriveCapabilities retainedProfileCaps;
	retainedProfileCaps.currentMediaProfile = 0x0040;
	retainedProfileCaps.currentMediaType = "BD-ROM";
	std::vector<BYTE> truncatedProfileResponse = profileResponse;
	truncatedProfileResponse.resize(13);
	Check(!DriveCapabilityParsing::ParseProfileListResponse(
		truncatedProfileResponse.data(), truncatedProfileResponse.size(),
		retainedProfileCaps),
		"Truncated Profile List response is rejected");
	Check(retainedProfileCaps.currentMediaProfile == 0x0040
		&& retainedProfileCaps.currentMediaType == "BD-ROM",
		"Rejected Profile List response does not partially replace current media");
	Check(DriveCapabilityParsing::MediaProfileName(0x001A) == "DVD+RW"
		&& DriveCapabilityParsing::MediaProfileName(0x0043) == "BD-RE",
		"MMC profile names preserve plus-format and Blu-ray distinctions");
	Check(DriveCapabilityParsing::WriteSpeedBaseKB(0x0008) == 176
		&& std::string(DriveCapabilityParsing::WriteSpeedFamilyName(0x0008)) == "CD",
		"A mounted CD-ROM supplies the CD x-rate base for reported write speeds");

	// Feature-specific bits: presence of CD Mastering alone does not imply SAO,
	// and Real-Time Streaming is not a buffer-underrun flag.
	BYTE cdReadFeature[8] = { 0x00, 0x1E, 0, 4, 0x03, 0, 0, 0 };
	BYTE taoFeature[8] = { 0x00, 0x2D, 0, 4, 0x44, 0, 0, 0 };
	BYTE masteringFeature[8] = { 0x00, 0x2E, 0, 4, 0x7D, 0, 0, 0 };
	DriveCapabilities featureCaps;
	Check(DriveCapabilityParsing::ApplyFeatureDescriptor(
		cdReadFeature, sizeof(cdReadFeature), 0x001E, featureCaps)
		&& featureCaps.supportsRawRead && featureCaps.supportsC2ErrorReporting
		&& featureCaps.supportsCDText,
		"CD Read feature uses CD-Text bit 0 and C2 bit 1");
	Check(DriveCapabilityParsing::ApplyFeatureDescriptor(
		taoFeature, sizeof(taoFeature), 0x002D, featureCaps)
		&& featureCaps.supportsWriteTAO && featureCaps.supportsTestWrite
		&& featureCaps.supportsBufferUnderrunProtection,
		"TAO feature parses test-write and BUF flags");
	Check(DriveCapabilityParsing::ApplyFeatureDescriptor(
		masteringFeature, sizeof(masteringFeature), 0x002E, featureCaps)
		&& featureCaps.supportsWriteSAO && featureCaps.supportsWriteRAW
		&& featureCaps.supportsWriteCDText,
		"CD Mastering feature parses SAO, RAW, and R-W flags");

	// GET PERFORMANCE Type 03h: each descriptor is 16 bytes and the write
	// speed is the final 32-bit field. 0x7300 in End LBA would display as 167x
	// if the old 4-byte parser walked into the descriptor interior.
	const std::vector<int> expectedSpeeds = { 706, 1764, 2822, 4234, 5645, 7056, 8467 };
	std::vector<BYTE> performance(
		DriveCapabilityParsing::GET_PERFORMANCE_HEADER_SIZE
		+ expectedSpeeds.size() * DriveCapabilityParsing::WRITE_SPEED_DESCRIPTOR_SIZE, 0);
	PutBe32(performance.data(), static_cast<uint32_t>(performance.size() - 4));
	for (size_t i = 0; i < expectedSpeeds.size(); ++i) {
		const size_t offset = DriveCapabilityParsing::GET_PERFORMANCE_HEADER_SIZE
			+ i * DriveCapabilityParsing::WRITE_SPEED_DESCRIPTOR_SIZE;
		PutBe32(performance.data() + offset + 4, 0x00007300); // not a speed
		PutBe32(performance.data() + offset + 8, 8467);      // read speed
		PutBe32(performance.data() + offset + 12,
			static_cast<uint32_t>(expectedSpeeds[i]));
	}
	std::vector<int> parsedSpeeds;
	Check(DriveCapabilityParsing::ParseWriteSpeedDescriptors(
		performance.data(), performance.size(), parsedSpeeds)
		&& parsedSpeeds == expectedSpeeds,
		"GET PERFORMANCE returns only its 32-bit write-speed fields");
	Check(std::find(parsedSpeeds.begin(), parsedSpeeds.end(), 0x7300)
		== parsedSpeeds.end(),
		"GET PERFORMANCE does not turn End LBA into bogus 167x speed");

	const BYTE crcInput[] = "123456789";
	Check(PreservationCRC32(crcInput, 9) == 0xCBF43926u,
		"CRC32 matches the canonical vector");
	{
		const std::vector<std::pair<int, uint32_t>> original = {
			{ 1, 0x11111111u }, { 2, 0x22222222u }
		};
		const std::vector<std::pair<int, uint32_t>> copyWithExtra = {
			{ 1, 0x11111111u }, { 2, 0x22222222u }, { 3, 0x33333333u }
		};
		const DiscCrcComparisonSummary summary =
			AnalyzeDiscCrcSets(original, copyWithExtra);
		Check(summary.matched == 2 && summary.extraOnCopy == 1 &&
			!summary.Identical(),
			"Disc CRC comparison rejects a copy with an extra track");
	}

	auto arV2Vector = MakeAudioSectors(1);
	PutAudioFrame(arV2Vector, 1, 0xFFFFFFFFu);
	uint32_t arV1 = 0, arV2 = 0;
	Check(AccurateRip::CalculateCRCs(arV2Vector, 2, 3, arV1, arV2) &&
		arV1 == 0xFFFFFFFEu && arV2 == 0xFFFFFFFFu,
		"AccurateRip V2 folds the high product word into the V1 checksum");

	auto arFirstBoundary = MakeAudioSectors(6);
	PutAudioFrame(arFirstBoundary, 2938, 1); // Position 2,939: excluded.
	PutAudioFrame(arFirstBoundary, 2939, 1); // Position 2,940: included.
	Check(AccurateRip::CalculateCRCs(
		arFirstBoundary, 1, 2, arV1, arV2) &&
		arV1 == 2940u && arV2 == 2940u,
		"AccurateRip excludes exactly the first 2,939 frames of track 1");

	auto arLastBoundary = MakeAudioSectors(6);
	PutAudioFrame(arLastBoundary, 587, 1); // Position 588: included.
	PutAudioFrame(arLastBoundary, 588, 1); // Position 589: excluded.
	Check(AccurateRip::CalculateCRCs(
		arLastBoundary, 2, 2, arV1, arV2) &&
		arV1 == 588u && arV2 == 588u,
		"AccurateRip excludes exactly the final 2,940 frames of the last track");

	// Build two contiguous canonical tracks, then model an uncorrected drive
	// capture by moving the complete audio stream 667 stereo frames later. The
	// first track is deliberately only 451 sectors long, so its shifted
	// Frame450 probe has to cross into the next track's contiguous audio.
	constexpr size_t arTrackSectors = 451;
	constexpr size_t arFramesPerSector = AUDIO_SECTOR_SIZE / 4;
	constexpr size_t arVerificationOffset = 667;
	auto arReferenceTrack1 = MakeAudioSectors(arTrackSectors);
	auto arReferenceTrack2 = MakeAudioSectors(arTrackSectors);
	FillDeterministicAudio(arReferenceTrack1, 0x12345678u);
	FillDeterministicAudio(arReferenceTrack2, 0x9ABCDEF0u);

	uint32_t arTrack1V1 = 0, arTrack1V2 = 0;
	uint32_t arTrack2V1 = 0, arTrack2V2 = 0;
	const bool arReferencesCalculated =
		AccurateRip::CalculateCRCs(
			arReferenceTrack1, 1, 2, arTrack1V1, arTrack1V2) &&
		AccurateRip::CalculateCRCs(
			arReferenceTrack2, 2, 2, arTrack2V1, arTrack2V2);
	Check(arReferencesCalculated,
		"AccurateRip offset fixture full-track references are calculable");

	std::vector<std::vector<BYTE>> arCanonicalDisc;
	arCanonicalDisc.reserve(arTrackSectors * 2);
	arCanonicalDisc.insert(arCanonicalDisc.end(),
		arReferenceTrack1.begin(), arReferenceTrack1.end());
	arCanonicalDisc.insert(arCanonicalDisc.end(),
		arReferenceTrack2.begin(), arReferenceTrack2.end());
	auto arCapturedDisc = MakeAudioSectors(arCanonicalDisc.size());
	const size_t arDiscFrames = arCanonicalDisc.size() * arFramesPerSector;
	for (size_t source = 0; source + arVerificationOffset < arDiscFrames;
		++source) {
		PutAudioFrame(arCapturedDisc, source + arVerificationOffset,
			GetAudioFrame(arCanonicalDisc, source));
	}

	DiscInfo arOffsetDisc;
	TrackInfo arTrack1;
	arTrack1.trackNumber = 1;
	arTrack1.startLBA = 0;
	arTrack1.pregapLBA = 0;
	arTrack1.endLBA = static_cast<DWORD>(arTrackSectors - 1);
	arTrack1.isAudio = true;
	TrackInfo arTrack2 = arTrack1;
	arTrack2.trackNumber = 2;
	arTrack2.startLBA = static_cast<DWORD>(arTrackSectors);
	arTrack2.pregapLBA = arTrack2.startLBA;
	arTrack2.endLBA = static_cast<DWORD>(arTrackSectors * 2 - 1);
	arOffsetDisc.tracks = { arTrack1, arTrack2 };
	arOffsetDisc.leadOutLBA = static_cast<DWORD>(arTrackSectors * 2);
	arOffsetDisc.audioLeadOutLBA = arOffsetDisc.leadOutLBA;
	arOffsetDisc.pregapMode = PregapMode::Include;
	arOffsetDisc.rawSectors = std::move(arCapturedDisc);

	AccurateRipPressing arPressing(2);
	arPressing[0].confidence = 11;
	arPressing[0].checksum = arTrack1V1;
	arPressing[0].frame450Checksum =
		CalculateFrame450Reference(arReferenceTrack1);
	arPressing[0].hasFrame450Checksum = true;
	arPressing[1].confidence = 13;
	arPressing[1].checksum = arTrack2V1;
	arPressing[1].frame450Checksum =
		CalculateFrame450Reference(arReferenceTrack2);
	arPressing[1].hasFrame450Checksum = true;
	std::vector<AccurateRipPressing> arPressings{ arPressing };

	DiscInfo arExactDisc = arOffsetDisc;
	arExactDisc.rawSectors = arCanonicalDisc;
	Check(AccurateRip::VerifyCRCs(arExactDisc, arPressings) ==
		AccurateRipVerificationResult::Verified,
		"AccurateRip matches structured full-track references at offset zero");

	Check(AccurateRip::VerifyCRCs(arOffsetDisc, arPressings) ==
		AccurateRipVerificationResult::Verified,
		"AccurateRip uses Frame450 evidence across a track boundary to verify at +667 samples");

	constexpr size_t arExtendedVerificationOffset = 2000;
	auto arExtendedCapturedDisc = MakeAudioSectors(arCanonicalDisc.size());
	for (size_t source = 0;
		source + arExtendedVerificationOffset < arDiscFrames; ++source) {
		PutAudioFrame(arExtendedCapturedDisc,
			source + arExtendedVerificationOffset,
			GetAudioFrame(arCanonicalDisc, source));
	}
	DiscInfo arExtendedOffsetDisc = arOffsetDisc;
	arExtendedOffsetDisc.rawSectors = std::move(arExtendedCapturedDisc);
	Check(AccurateRip::VerifyCRCs(arExtendedOffsetDisc, arPressings) ==
		AccurateRipVerificationResult::Verified,
		"AccurateRip searches the full five-sector offset window");

	auto arLegacyPressings = arPressings;
	for (auto& pressing : arLegacyPressings) {
		for (auto& reference : pressing) {
			reference.frame450Checksum = 0;
			reference.hasFrame450Checksum = false;
		}
	}
	Check(AccurateRip::VerifyCRCs(arExactDisc, arLegacyPressings) ==
		AccurateRipVerificationResult::Verified,
		"AccurateRip verifies legacy records directly at offset zero");
	Check(AccurateRip::VerifyCRCs(arOffsetDisc, arLegacyPressings) ==
		AccurateRipVerificationResult::Inconclusive,
		"AccurateRip reports shifted legacy records without probes as inconclusive");

	auto arZeroDisc = arExactDisc;
	arZeroDisc.rawSectors = MakeAudioSectors(arCanonicalDisc.size());
	auto arZeroChecksumPressings = arPressings;
	for (auto& pressing : arZeroChecksumPressings) {
		for (auto& reference : pressing) reference.checksum = 0;
	}
	Check(AccurateRip::VerifyCRCs(arZeroDisc, arZeroChecksumPressings) ==
		AccurateRipVerificationResult::Inconclusive,
		"AccurateRip rejects zero-checksum sentinel records instead of verifying silent audio");

	auto arZeroConfidencePressings = arPressings;
	for (auto& pressing : arZeroConfidencePressings) {
		for (auto& reference : pressing) reference.confidence = 0;
	}
	Check(AccurateRip::VerifyCRCs(arExactDisc, arZeroConfidencePressings) ==
		AccurateRipVerificationResult::Inconclusive,
		"AccurateRip rejects checksum records with zero confidence");

	auto arInvalidThenValid = arPressings;
	auto arInvalidPressing = arPressing;
	for (auto& reference : arInvalidPressing) reference.checksum = 0;
	arInvalidThenValid.insert(arInvalidThenValid.begin(), arInvalidPressing);
	Check(AccurateRip::VerifyCRCs(arOffsetDisc, arInvalidThenValid) ==
		AccurateRipVerificationResult::Verified,
		"AccurateRip ignores sentinel records when a usable pressing is also present");

	auto arFrame450Only = arPressings;
	uint32_t wrongFullTrackChecksum = arTrack2V1 ^ 0xA5A5A5A5u;
	while (wrongFullTrackChecksum == arTrack2V1 ||
		wrongFullTrackChecksum == arTrack2V2) {
		++wrongFullTrackChecksum;
	}
	arFrame450Only[0][1].checksum = wrongFullTrackChecksum;
	std::ostringstream arPartialLog;
	std::streambuf* partialCoutBuffer = std::cout.rdbuf(arPartialLog.rdbuf());
	const auto arPartialResult =
		AccurateRip::VerifyCRCs(arOffsetDisc, arFrame450Only);
	std::cout.rdbuf(partialCoutBuffer);
	Check(arPartialResult ==
		AccurateRipVerificationResult::Mismatch,
		"AccurateRip does not verify from Frame450 evidence without every full-track checksum");
	Check(arPartialLog.str().find(
		"Full-track CRCs at offset +667 matched 1/2") != std::string::npos &&
		arPartialLog.str().find(
			"[OK - AR v1, record #1, confidence 11, offset +667]") !=
			std::string::npos &&
		arPartialLog.str().find("[MISMATCH at offset +667]") !=
			std::string::npos,
		"AccurateRip reports genuine per-track matches at the strongest candidate offset");

	// Make every Frame450 candidate equally strong while preserving exactly one
	// full-track match at +667. The work cap must report Inconclusive rather than
	// declaring a mismatch before that offset is reached.
	constexpr size_t arAmbiguousTrackSectors = 500;
	constexpr size_t arSearchRadius = 3 * arFramesPerSector - 1;
	constexpr size_t arFrame450Start = 450 * arFramesPerSector;
	constexpr size_t arAmbiguousBandStart =
		arFrame450Start - arSearchRadius - arVerificationOffset;
	constexpr size_t arAmbiguousBandEnd =
		arFrame450Start + arSearchRadius - arVerificationOffset +
		arFramesPerSector;
	auto arAmbiguousCanonical = MakeAudioSectors(arAmbiguousTrackSectors);
	for (size_t frame = arAmbiguousBandStart;
		frame < arAmbiguousBandEnd; ++frame) {
		PutAudioFrame(arAmbiguousCanonical, frame, 1u);
	}
	uint32_t arAmbiguousV1 = 0, arAmbiguousV2 = 0;
	Check(AccurateRip::CalculateCRCs(
		arAmbiguousCanonical, 1, 1, arAmbiguousV1, arAmbiguousV2),
		"AccurateRip tied-candidate fixture checksum is calculable");
	Check(CalculateFrame450Reference(arAmbiguousCanonical) == 173166u,
		"AccurateRip tied-candidate fixture has a non-sentinel Frame450 checksum");

	auto arAmbiguousCaptured = MakeAudioSectors(arAmbiguousTrackSectors);
	const size_t arAmbiguousFrames =
		arAmbiguousTrackSectors * arFramesPerSector;
	for (size_t source = 0;
		source + arVerificationOffset < arAmbiguousFrames; ++source) {
		PutAudioFrame(arAmbiguousCaptured, source + arVerificationOffset,
			GetAudioFrame(arAmbiguousCanonical, source));
	}
	DiscInfo arAmbiguousDisc;
	TrackInfo arAmbiguousTrack;
	arAmbiguousTrack.trackNumber = 1;
	arAmbiguousTrack.startLBA = 0;
	arAmbiguousTrack.pregapLBA = 0;
	arAmbiguousTrack.endLBA =
		static_cast<DWORD>(arAmbiguousTrackSectors - 1);
	arAmbiguousTrack.isAudio = true;
	arAmbiguousDisc.tracks = { arAmbiguousTrack };
	arAmbiguousDisc.leadOutLBA =
		static_cast<DWORD>(arAmbiguousTrackSectors);
	arAmbiguousDisc.audioLeadOutLBA = arAmbiguousDisc.leadOutLBA;
	arAmbiguousDisc.pregapMode = PregapMode::Include;
	arAmbiguousDisc.rawSectors = std::move(arAmbiguousCaptured);
	AccurateRipPressing arAmbiguousPressing(1);
	arAmbiguousPressing[0].confidence = 9;
	arAmbiguousPressing[0].checksum = arAmbiguousV1;
	arAmbiguousPressing[0].frame450Checksum =
		CalculateFrame450Reference(arAmbiguousCanonical);
	arAmbiguousPressing[0].hasFrame450Checksum = true;

	std::ostringstream arAmbiguousLog;
	std::streambuf* previousCoutBuffer = std::cout.rdbuf(arAmbiguousLog.rdbuf());
	const auto arAmbiguousResult = AccurateRip::VerifyCRCs(
		arAmbiguousDisc, { arAmbiguousPressing });
	std::cout.rdbuf(previousCoutBuffer);
	Check(arAmbiguousResult == AccurateRipVerificationResult::Inconclusive,
		"AccurateRip reports a capped tied-candidate search as inconclusive");
	Check(arAmbiguousLog.str().find(
		"best shared offset 0 samples matched 1/1") != std::string::npos,
		"AccurateRip diagnostic tie-breaking prefers the closest shared offset");

	DiscInfo mixedModeIds;
	TrackInfo mixedAudio;
	mixedAudio.trackNumber = 1;
	mixedAudio.startLBA = 0;
	mixedAudio.pregapLBA = 0;
	mixedAudio.endLBA = 999;
	mixedAudio.isAudio = true;
	TrackInfo mixedData;
	mixedData.trackNumber = 2;
	mixedData.startLBA = 1000;
	mixedData.pregapLBA = 1000;
	mixedData.endLBA = 1999;
	mixedData.isAudio = false;
	mixedData.session = 2;
	mixedModeIds.tracks = { mixedAudio, mixedData };
	mixedModeIds.audioLeadOutLBA = 1000;
	mixedModeIds.leadOutLBA = 2000;
	Check(AccurateRip::CalculateDiscID1(mixedModeIds) == 2000u &&
		AccurateRip::CalculateDiscID2(mixedModeIds) == 4001u &&
		AccurateRip::CalculateCDDBID(mixedModeIds) == 0x08001A02u,
		"AccurateRip mixed-mode IDs use overall lead-out and physical CDDB track count");

	auto mode1 = MakeMode1Sector(1234);
	auto valid = ValidateRawDataSector(mode1.data(), 1234);
	Check(valid.mode == RawDataMode::Mode1, "Mode 1 is detected");
	Check(valid.syncValid && valid.addressValid && valid.edcValid &&
		valid.eccValid && valid.valid, "Mode 1 sync/MSF/EDC/ECC validate");
	mode1[100] ^= 0x40;
	auto corrupt = ValidateRawDataSector(mode1.data(), 1234);
	Check(!corrupt.edcValid && !corrupt.eccValid && !corrupt.valid,
		"Corrupt raw sector fails EDC and ECC");

	auto mode2Form1 = MakeMode2Sector(2345, false);
	auto validForm1 = ValidateRawDataSector(mode2Form1.data(), 2345);
	Check(validForm1.mode == RawDataMode::Mode2Form1 &&
		validForm1.subheaderValid && validForm1.edcValid &&
		validForm1.eccValid && validForm1.valid,
		"Mode 2 Form 1 subheader/EDC/ECC validate");

	auto mode2Form2 = MakeMode2Sector(3456, true);
	auto validForm2 = ValidateRawDataSector(mode2Form2.data(), 3456);
	Check(validForm2.mode == RawDataMode::Mode2Form2 &&
		validForm2.subheaderValid && validForm2.edcValid &&
		!validForm2.eccPresent && validForm2.valid,
		"Mode 2 Form 2 subheader/EDC validate without ECC");
	mode2Form2[20] ^= 0x01;
	auto corruptForm2 = ValidateRawDataSector(mode2Form2.data(), 3456);
	Check(!corruptForm2.subheaderValid && !corruptForm2.edcValid &&
		!corruptForm2.valid,
		"Corrupt Mode 2 Form 2 subheader and payload fail validation");

	auto mode2Formless = MakeMode2FormlessSector(4567);
	auto validFormless = ValidateRawDataSector(mode2Formless.data(), 4567);
	Check(validFormless.mode == RawDataMode::Mode2Formless &&
		validFormless.subheaderValid && !validFormless.edcPresent &&
		!validFormless.eccPresent && validFormless.valid,
		"Original formless Mode 2 validates without XA EDC/ECC");
	DiscInfo formlessDisc = MakeDisc();
	formlessDisc.tracks[0].isAudio = false;
	formlessDisc.tracks[0].endLBA = 0;
	formlessDisc.leadOutLBA = 1;
	formlessDisc.includeSubchannel = false;
	auto mode2FormlessAtZero = MakeMode2FormlessSector(0);
	formlessDisc.rawSectors.emplace_back(
		mode2FormlessAtZero.begin(), mode2FormlessAtZero.end());
	DataValidationSummary formlessSummary;
	Check(ValidateDataTracks(formlessDisc, formlessSummary) &&
		formlessSummary.validSectors == 1 &&
		formlessSummary.mode2FormlessSectors == 1 &&
		formlessSummary.invalidSubheader == 0 &&
		formlessDisc.tracks[0].mode == 2,
		"Formless Mode 2 is summarized as valid Mode 2 without XA errors");

	std::filesystem::path temp = std::filesystem::temp_directory_path() /
		(L"OptiScanPreservationTests-" + std::to_wstring(GetCurrentProcessId()));
	std::filesystem::create_directories(temp);
	{
		OpticalDrive reader;
		DiscInfo scanned;
		scanned.pregapDiagnostics = "Track 2: verified\n    Q scan: 4 commands\n";
		scanned.readLog.emplace_back(75, 2, 1.0);
		const auto standard = temp / "standard.log";
		const auto secure = temp / "secure.log";
		auto readText = [](const std::filesystem::path& file) {
			std::ifstream in(file);
			std::ostringstream text;
			text << in.rdbuf();
			return text.str();
		};
		const std::string header = "# Track 2: verified\n#     Q scan: 4 commands\n";
		Check(reader.SaveReadLog(scanned, standard.wstring()) &&
			readText(standard).find(header) != std::string::npos &&
			readText(standard).find("LBA,Track,ReadTimeMs\n75,2,1.00") != std::string::npos,
			"Standard log keeps pregap details in comments and sector rows intact");
        scanned.readLog.clear();
        const CopyQRecovery::Report crcReport{100, 6, {11}, {27}};
        Check(reader.SaveReadLog(scanned, standard.wstring(), &crcReport) &&
            readText(standard).find("# Q CRC recovered LBA 11") != std::string::npos &&
            readText(standard).find("# Q CRC unresolved LBA 27") != std::string::npos,
            "Burst copies log both Q outcomes even without sector timing rows");
		SecureRipResult result{};
		result.log.phaseStats.emplace_back();
		Check(reader.SaveSecureRipLog(result, secure.wstring(), scanned.pregapDiagnostics) &&
			readText(secure).find(header) != std::string::npos,
			"Secure log includes the same pregap details");

		DiscInfo image;
		image.includeSubchannel = false;
		image.leadOutLBA = 30;
		image.cdText.albumTitle = "Q index test";
		for (int i = 0; i < 3; ++i) {
			TrackInfo track;
			track.trackNumber = i + 1;
			track.startLBA = track.pregapLBA = track.index01LBA = static_cast<DWORD>(i * 10);
			track.endLBA = track.startLBA + 9;
			image.tracks.push_back(track);
		}
		image.tracks[1].qIndexes = QTrackIndexes{10,13};
		for (DWORD sector = 0; sector < image.leadOutLBA; ++sector)
			image.rawSectors.emplace_back(AUDIO_SECTOR_SIZE, static_cast<BYTE>(sector));
		const auto base = (temp / L"dual.disc").wstring();
		const auto companion = temp / L"dual.disc_subchannel.cue";
		Check(reader.SaveToFile(image, base) && !std::filesystem::exists(companion),
			"A confirmed Q difference produces only the TOC CUE");
		const auto primaryText = readText(base + L".cue");
		Check(primaryText.find("TRACK 02 AUDIO\n    INDEX 01 00:00:10") != std::string::npos &&
			primaryText.find("INDEX 00") == std::string::npos && primaryText.find("PREGAP ") == std::string::npos,
			"A Q gap at the TOC start cannot move INDEX 01 or insert silence");
		Check(primaryText.find("FILE \"dual.disc.bin\" BINARY") != std::string::npos &&
			primaryText.find("TITLE \"Q index test\"") != std::string::npos &&
			primaryText.find("TRACK 03 AUDIO\n    INDEX 01 00:00:20") != std::string::npos,
			"The image reference, metadata and following offset are preserved");
		{
			std::ifstream bin(temp / L"dual.disc.bin", std::ios::binary);
			bool unchanged = true;
			for (const auto& sector : image.rawSectors) {
				std::vector<BYTE> bytes(sector.size());
				bin.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
				unchanged = unchanged && bin.good() && bytes == sector;
			}
			Check(unchanged && bin.peek() == EOF, "Q markers neither duplicate nor drop any audio sectors");
		}
		const auto artifacts = CollectPreservationArtifacts(base, image);
		Check(artifacts == std::vector<std::wstring>{base + L".bin", base + L".cue"},
			"Preservation expects only the BIN and one CUE when SUB is off");
		const auto wave = temp / L"wave.cue";
		const auto waveCompanion = temp / L"wave_subchannel.cue";
		Check(reader.GenerateCueSheet(image, L"disc.wav", wave.wstring()) &&
			!std::filesystem::exists(waveCompanion) &&
			readText(wave).find("INDEX 01 00:00:10") != std::string::npos,
			"Standalone WAVE output uses one TOC sheet");
		image.tracks[1].session = 2;
		image.selectedSession = 1;
		Check(reader.GenerateCueSheet(image, L"disc.wav", wave.wstring()) &&
			readText(wave).find("TRACK 02") == std::string::npos && !std::filesystem::exists(waveCompanion),
			"Excluded sessions do not contribute Q markers");
		image.selectedSession = 0;
		image.tracks[1].session = 1;
		for (const auto& indexes : {QTrackIndexes{10,20}, QTrackIndexes{9,15}, QTrackIndexes{13,13},
			QTrackIndexes{15,13}, QTrackIndexes{13,15}}) {
			image.tracks[1].qIndexes = indexes;
			Check(reader.SaveToFile(image, base) && readText(base + L".cue") == primaryText &&
				!std::filesystem::exists(companion) &&
				std::filesystem::file_size(base + L".bin") == 30 * AUDIO_SECTOR_SIZE,
				"Invalid or displaced Q indexes cannot alter the CUE or image length");
		}

		// Simulate a pre-fix image. Cleanup must commit with the replacement image.
		const std::string lateText = "REM Subchannel indexes. Disc IDs refer to the original TOC.\n"
			"FILE \"dual.disc.bin\" BINARY\n  TRACK 01 AUDIO\n    INDEX 01 00:00:00\n";
		std::ofstream(companion) << lateText;
		std::wstring resolved;
		std::string error;
		bool legacy = false;
		Check(ResolveCueImage(companion.wstring(), resolved, error, &legacy) && legacy &&
			ResolveCueImage(base + L".cue", resolved, error, &legacy) && !legacy,
			"Image selection flags a legacy subchannel header and clears the warning for the TOC sheet");
		image.rawSectors[0][0] = 42;
		image.cdText.albumTitle = "Replacement";
		HANDLE lock = CreateFileW(companion.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, 0, nullptr);
		Check(lock != INVALID_HANDLE_VALUE, "Lock the old companion against removal");
		if (lock != INVALID_HANDLE_VALUE) {
			const bool saved = reader.SaveToFile(image, base);
			CloseHandle(lock);
			Check(!saved && readText(companion) == lateText && readText(base + L".cue") == primaryText &&
				std::ifstream(base + L".bin", std::ios::binary).get() == 0,
				"Locked companion rolls back the entire BIN and CUE replacement");
		}
		Check(reader.SaveToFile(image, base) && !std::filesystem::exists(companion) &&
			std::ifstream(base + L".bin", std::ios::binary).get() == 42 &&
			readText(base + L".cue").find("Replacement") != std::string::npos &&
			CollectPreservationArtifacts(base, image).size() == 2,
			"Reusing the same basename retires the previously generated companion");
		std::ofstream(waveCompanion) << lateText;
		Check(reader.GenerateCueSheet(image, L"disc.wav", wave.wstring()) &&
			!std::filesystem::exists(waveCompanion),
			"Standalone WAVE overwrite retires its previous companion");
		for (auto layout : {PregapMode::Skip, PregapMode::Separate}) {
			image.pregapMode = layout;
			std::ofstream(companion) << lateText;
			Check(reader.SaveToFile(image, base) && !std::filesystem::exists(companion) &&
				CollectPreservationArtifacts(base, image).size() == 2,
				"Noncontinuous overwrite retires the old continuous-image companion");
		}
		image.pregapMode = PregapMode::Include;
		std::ofstream(companion) << "REM My own indexes\nFILE \"dual.disc.bin\" BINARY\n";
		const auto custom = readText(companion);
		std::ofstream(waveCompanion) << "REM Custom WAVE indexes\n";
		image.rawSectors[0][0] = 99;
		Check(reader.SaveToFile(image, base) && readText(companion) == custom &&
			std::ifstream(base + L".bin", std::ios::binary).get() == 99 &&
			CollectPreservationArtifacts(base, image).size() == 2,
			"Custom CUE survives an overwrite without being claimed by the manifest");
		Check(ResolveCueImage(companion.wstring(), resolved, error, &legacy) && !legacy,
			"A filename suffix alone does not trigger the legacy warning");
		Check(reader.GenerateCueSheet(image, L"other.wav", wave.wstring()) &&
			readText(waveCompanion) == "REM Custom WAVE indexes\n" &&
			readText(wave).find("other.wav") != std::string::npos,
			"Custom WAVE companion survives a single-sheet update");

		image.includeSubchannel = true;
		for (auto& sector : image.rawSectors) sector.resize(RAW_SECTOR_SIZE, 0x55);
		const auto raw = (temp / L"raw").wstring();
		Check(reader.SaveToFile(image, raw) && !std::filesystem::exists(raw + L"_subchannel.cue") &&
			std::filesystem::file_size(raw + L".sub") == 30 * SUBCHANNEL_SIZE &&
			CollectPreservationArtifacts(raw, image) == std::vector<std::wstring>{
				raw + L".bin", raw + L".cue", raw + L".sub"},
			"Raw SUB capture preserves one CUE and three manifest artifacts");


        {
            // Round trip a copy with real raw symbols through the image writer.
            auto repaired = image;
            // The displaced CUE cases above end with a gap at 13..14.
            // This independent capture starts Track 2's elapsed clock at 10.
            repaired.tracks[1].qIndexes = QTrackIndexes{10,10};
            auto position = [](DWORD at) {
                BurnFidelity::Q q{};
                BuildPositionQ(q.data(),0,BYTE(at/10+1),1,0,0,BYTE(at%10),0,2,BYTE(at));
                return q;
            };
            std::vector<BYTE> expectedSub, expectedBin;
            for (DWORD at=0; at<30; ++at) {
                auto& sector = repaired.rawSectors[at];
                BurnFidelity::PW pw{};
                pw.fill(0xad);
                BurnFidelity::Overlay(pw,position(at));
                expectedSub.insert(expectedSub.end(),pw.begin(),pw.end());
                expectedBin.insert(expectedBin.end(),sector.begin(),sector.begin()+AUDIO_SECTOR_SIZE);
                if (at==12) pw[37] ^= 0x40;
                std::copy(pw.begin(),pw.end(),sector.begin()+AUDIO_SECTOR_SIZE);
            }
            CopyQRecovery::Report report;
            const auto status = CopyQRecovery::Check(repaired,report,
                [&](const CopyQRecovery::Target& t, unsigned) { return position(t.lba); },
                [] { return false; });
            const auto output = (temp / L"crc-recovered").wstring();
            auto bytes = [](const std::wstring& file) {
                std::ifstream in(std::filesystem::path(file), std::ios::binary);
                return std::vector<BYTE>(std::istreambuf_iterator<char>(in), {});
            };
            Check(status == CopyQRecovery::Status::Complete && report.reads==2 &&
                report.recovered==std::vector<DWORD>{12} && reader.SaveToFile(repaired,output) &&
                bytes(output+L".bin")==expectedBin && bytes(output+L".sub")==expectedSub,
                "Saved SUB contains the confirmed repair with every original main-channel and P/R-W byte intact");

            using Audio = CopyVerificationStatus;
            auto results = [&](Audio audio, const CopyQRecovery::Report& q,
                               const RecoveryRipResult* recovery = nullptr) {
                std::ostringstream out;
                PrintCopyResults(out, reader, repaired, output, audio, q, recovery);
                return out.str();
            };
            PreservationManifestContext saved;
            saved.workflow = "Full-disc copy";
            saved.artifacts = CollectPreservationArtifacts(output, repaired);
            auto updateManifest = [&] { return WritePreservationManifest(repaired, saved, output + L".manifest.json"); };
            saved.qRecovery = &report;
            Check(updateManifest(), "Review a saved BIN, CUE, SUB and preservation manifest");
            Check(readText(output + L".manifest.json").find(R"("12":"01020100040200000212019c")") != std::string::npos,
                "The manifest retains all 12 original bytes before a valid reread replaces damaged data");
            {
                auto neighborImage = repaired;
                neighborImage.rawSectors[14][AUDIO_SECTOR_SIZE+83] ^= 0x40;
                auto invalidQ = position(14);
                invalidQ[10] ^= 0x10;
                CopyQRecovery::Report neighbors;
                const auto checked = CopyQRecovery::Check(neighborImage,neighbors,
                    [&](const CopyQRecovery::Target&,unsigned){return invalidQ;},[] {return false;});
                saved.qRecovery = &neighbors;
                Check(checked==CopyQRecovery::Status::Complete && reader.SaveToFile(neighborImage,output) &&
                    bytes(output+L".sub")==expectedSub && bytes(output+L".bin")==expectedBin &&
                    updateManifest() && results(Audio::Verified,neighbors).find("[OK] Burn suitability")!=std::string::npos,
                    "A CRC-only repair reaches the saved SUB, file hashes and archival writer without changing the BIN");
                const auto json = readText(output + L".manifest.json");
                Check(json.find(R"("crc_only_repaired_lbas": [14])")!=std::string::npos &&
                    json.find(R"("original_q_hex": {"14":"01020100000400000214bcdf"})")!=std::string::npos,
                    "The manifest associates the physical LBA with the exact original packet and damaged CRC");

                neighborImage.rawSectors[16][AUDIO_SECTOR_SIZE+86] ^= 0x40;
                neighborImage.rawSectors[16][AUDIO_SECTOR_SIZE+95] ^= 0x40;
                invalidQ=position(16);
                invalidQ[10]^=2;
                invalidQ[11]^=1;
                const auto reconstructed = CopyQRecovery::Check(neighborImage,neighbors,
                    [&](const CopyQRecovery::Target&,unsigned){return invalidQ;},[] {return false;});
                Check(reconstructed==CopyQRecovery::Status::Complete && neighbors.unresolved.empty() &&
                    reader.SaveToFile(neighborImage,output) && bytes(output+L".sub")==expectedSub &&
                    bytes(output+L".bin")==expectedBin && updateManifest() &&
                    results(Audio::Verified,neighbors).find("[OK] Burn suitability")!=std::string::npos,
                    "Multi-bit reconstruction reaches the saved SUB and passes burn suitability without changing audio");
                const auto inferred = readText(output + L".manifest.json");
                Check(inferred.find(R"("recovered_lbas": [16])")!=std::string::npos &&
                    inferred.find(R"("crc_only_repaired_lbas": [16])")!=std::string::npos &&
                    inferred.find(R"("inferred_multi_bit_crc_lbas": [16])")!=std::string::npos &&
                    inferred.find(R"("original_q_hex": {"16":"01020100000600000216ca1f"})")!=std::string::npos,
                    "The manifest records the inferred LBA and all 12 original bytes including both damaged CRC bytes");
                saved.qRecovery = &report;
            }
            {
                auto capture=repaired;
                const auto running=[] {return false;};
                const auto prefix=(temp / L"subindexes").wstring();
                const auto manifest=prefix+L".manifest.json";
                auto expected=expectedSub;
                std::array<BurnFidelity::Q,30> packets{};
                for (DWORD at=13;at<20;++at) {
                    auto q=position(at);
                    q[2]=at<16 ? 2 : 0x99;
                    SubchannelFillCRC(q.data());
                    BurnFidelity::PW pw{};
                    pw.fill(0xad);
                    BurnFidelity::Overlay(pw,q);
                    std::copy(pw.begin(),pw.end(),expected.begin()+at*SUBCHANNEL_SIZE);
                    if (at==14) q[11]^=1;
                    if (at==17) { q[10]^=0x90; q[11]^=0x05; }
                    packets[at]=q;
                    BurnFidelity::Overlay(pw,q);
                    std::copy(pw.begin(),pw.end(),capture.rawSectors[at].begin()+AUDIO_SECTOR_SIZE);
                }
                CopyQRecovery::Report history;
                Check(CopyQRecovery::Check(capture,history,
                    [&](const CopyQRecovery::Target& t,unsigned){return packets[t.lba];},running)
                    ==CopyQRecovery::Status::Complete && history.crcOnly==std::vector<DWORD>{14,17} &&
                    history.multiBit==std::vector<DWORD>{17} && reader.SaveToFile(capture,prefix) &&
                    bytes(prefix+L".sub")==expected && bytes(prefix+L".bin")==expectedBin,
                    "Higher-index single and multi-bit repairs save only the changed checksum bits");
                PreservationManifestContext ctx;
                ctx.qRecovery=&history;
                ctx.artifacts=CollectPreservationArtifacts(prefix,capture);
                auto inspect=[&](BurnMode mode) {
                    std::vector<OpticalDrive::TrackWriteInfo> layout;
                    DWORD count=0;
                    std::string title,performer,catalog;
                    BurnSource source;
                    if (!reader.LoadWriteSource(prefix+L".bin",prefix+L".cue",prefix+L".sub",
                        layout,count,title,performer,catalog,false)) return BurnFidelity::Image{};
                    return WriteDiscInternal::InspectSource(source,prefix+L".bin",prefix+L".cue",prefix+L".sub",
                        mode,count,layout,running);
                };
                for (bool resumed : {false,true}) {
                    if (resumed) {
                        history.resumed=std::move(history.recovered);
                        history.resumedCrcOnly=std::move(history.crcOnly);
                        history.resumedMultiBit=std::move(history.multiBit);
                    }
                    Check(WritePreservationManifest(capture,ctx,manifest),"Publish subindex repair history");
                    const auto json=readText(manifest);
                    for (DWORD at : {14u,17u}) {
                        std::string hex;
                        constexpr char digits[]="0123456789abcdef";
                        for (BYTE b : packets[at]) { hex+=digits[b>>4]; hex+=digits[b&15]; }
                        Check(json.find("\""+std::to_string(at)+"\":\""+hex+"\"")!=std::string::npos &&
                            json.find(R"("subindex_crc_reconstructed_lbas": [14, 17])")!=std::string::npos,
                            "Manifest preserves the original higher-index packet and its physical LBA");
                    }
                    for (auto mode : {BurnMode::Archival,BurnMode::Playback}) {
                        const auto writer=inspect(mode);
                        Check(writer.ready && writer.sub.size()==30 && !writer.repaired &&
                            BurnFidelity::Extract(writer.sub[14])[2]==2 && BurnFidelity::Extract(writer.sub[17])[2]==0x99,
                            "Both burn modes revalidate higher indexes and preserve INDEX 02 and 99");
                    }
                }
                // Remove the only intact vote to the left of each index.
                for (DWORD vote : {13u,16u}) {
                    history.resumed.push_back(vote);
                    Check(WritePreservationManifest(capture,ctx,manifest) && !inspect(BurnMode::Archival).ready &&
                        !inspect(BurnMode::Playback).ready && bytes(prefix+L".sub")==expected,
                        "A manifest repair cannot support either a single-bit or multi-bit subindex inference");
                    history.resumed.pop_back();
                }
                for (DWORD target : {13u,14u,17u,19u}) {
                    BurnFidelity::Image staged;
                    staged.mode=BurnMode::Archival;
                    staged.sectors=30;
                    for (int i=0;i<3;++i) staged.tracks.emplace_back(i+1,10*i,10*i);
                    staged.sub.resize(30);
                    for (DWORD at=0;at<30;++at)
                        std::copy_n(expected.begin()+at*SUBCHANNEL_SIZE,SUBCHANNEL_SIZE,staged.sub[at].begin());
                    staged.sub[target][95]^=0x40;
                    const auto before=staged.sub;
                    const bool ok=target==14 || target==17;
                    Check(staged.Analyze(running)==ok && staged.repaired==unsigned(ok) && (ok || staged.sub==before),
                        "Standalone writer repairs require intact higher-index positions on both sides");
                }
                // A plausible one-bit fix would silently move the first
                // INDEX 03 position to INDEX 01. No manifest is involved.
                for (auto mode : {BurnMode::Archival,BurnMode::Playback}) {
                    BurnFidelity::Image transition;
                    transition.mode=mode;
                    transition.sectors=30;
                    for (int i=0;i<3;++i) transition.tracks.emplace_back(i+1,10*i,10*i);
                    transition.sub.resize(30);
                    for (DWORD at=0;at<30;++at) {
                        auto q=position(at);
                        if (at>=13 && at<20) {
                            q[2]=3;
                            if (at>13) SubchannelFillCRC(q.data());
                        }
                        BurnFidelity::Overlay(transition.sub[at],q);
                    }
                    const auto before=transition.sub;
                    Check(!transition.Analyze(running) && !transition.repaired && transition.sub==before &&
                        transition.reason.find("index change")!=std::string::npos,
                        "Writer cannot replace INDEX 03 with INDEX 01 to make the checksum pass");
                }

                // Verify both recorded and proposed repairs against the scan,
                // including a manifest with no previously recovered packets.
                for (bool staged : {false,true}) {
                    auto snapshot=capture;
                    if (staged) snapshot.rawSectors[14][AUDIO_SECTOR_SIZE+95]^=0x40;
                    history={};
                    history.checked=30;
                    if (staged) history.unresolved={14};
                    else history.recovered=history.crcOnly=history.subindexes={14};
                    Check(reader.SaveToFile(snapshot,prefix),"Save an independent higher-index writer fixture");
                    ctx.artifacts=CollectPreservationArtifacts(prefix,snapshot);
                    for (const auto& scan : {QTrackIndexes{10,10},QTrackIndexes{10,11},QTrackIndexes{11,11}}) {
                        snapshot.tracks[1].qIndexes=scan;
                        const bool agree=scan.index01LBA==10;
                        Check(WritePreservationManifest(snapshot,ctx,manifest) &&
                            inspect(BurnMode::Archival).ready==agree && inspect(BurnMode::Playback).ready==agree,
                            "The writer checks scanned INDEX 01 for staged and saved subindexes, even without a pregap");
                    }
                }
                auto disputed=capture;
                disputed.rawSectors[14][AUDIO_SECTOR_SIZE+95]^=0x40;
                auto other=packets[14];
                other[2]=3;
                SubchannelFillCRC(other.data());
                Check(CopyQRecovery::Check(disputed,history,
                    [&](const CopyQRecovery::Target&,unsigned pass){return pass ? packets[14] : other;},
                    running)==CopyQRecovery::Status::Complete && history.unresolved==std::vector<DWORD>{14} &&
                    history.vetoed==history.unresolved && reader.SaveToFile(disputed,prefix),
                    "A contrary valid read blocks copy-time correction of a one-bit subindex error");
                ctx.artifacts=CollectPreservationArtifacts(prefix,disputed);
                Check(WritePreservationManifest(disputed,ctx,manifest) &&
                    readText(manifest).find(R"("reconstruction_veto_lbas": [14])")!=std::string::npos,
                    "The manifest records the physical LBA where the writer must honor conflicting evidence");
                const auto original=bytes(prefix+L".sub");
                for (auto mode : {BurnMode::Archival,BurnMode::Playback,BurnMode::RawAsSaved}) {
                    auto writer=inspect(mode);
                    const bool asSaved=mode==BurnMode::RawAsSaved;
                    Check(!writer.CanWriteRaw() && !writer.repaired && writer.sub.size()==30 &&
                        BurnFidelity::Extract(writer.sub[14])==packets[14] &&
                        (asSaved ? writer.ConfirmAsSaved([](const auto&){return true;}) :
                            writer.reason.find("rejected Q reconstruction")!=std::string::npos) &&
                        writer.CanWriteRaw()==asSaved && bytes(prefix+L".sub")==original,
                        "Only confirmed Raw P-W as saved can retain a disputed Q packet");
                }
            }
            {
                auto chain = repaired;
                // At LBA 6 the two independent votes are 0 and 8. Only 8 is
                // close enough to support 7, unless the writer reuses repair 6.
                for (DWORD at : {1u,2u,3u,4u,5u,9u}) {
                    BurnFidelity::Q catalog{};
                    EncodeMCN(catalog.data(),"0075677229726",BYTE(at));
                    BurnFidelity::PW symbols{};
                    BurnFidelity::Overlay(symbols,catalog);
                    std::copy(symbols.begin(),symbols.end(),chain.rawSectors[at].begin()+AUDIO_SECTOR_SIZE);
                }
                chain.rawSectors[6][AUDIO_SECTOR_SIZE+83] ^= 0x40;
                chain.rawSectors[6][AUDIO_SECTOR_SIZE+95] ^= 0x40;
                chain.rawSectors[7][AUDIO_SECTOR_SIZE+47] ^= 0x40;
                auto damagedSix = position(6);
                damagedSix[10] ^= 0x10;
                damagedSix[11] ^= 1;
                CopyQRecovery::Report history;
                Check(CopyQRecovery::Check(chain,history,
                    [&](const CopyQRecovery::Target& t,unsigned)->std::optional<BurnFidelity::Q> {
                        if (t.lba==6) return damagedSix;
                        return {};
                    },[] {return false;})==CopyQRecovery::Status::Complete &&
                    history.multiBit==std::vector<DWORD>{6} && history.unresolved==std::vector<DWORD>{7},
                    "Copy recovers only the first member of a sparse pair of damaged Q packets");

                const auto prefix = (temp / L"crc-history").wstring();
                const auto evidenceFile = prefix+L".manifest.json";
                auto publish = [&](bool missingArtifact=false) {
                    ArtifactTransaction files(prefix);
                    if (!reader.StageImage(chain,prefix,files)) return false;
                    PreservationManifestContext ctx;
                    ctx.qRecovery = &history;
                    ctx.workflow = "Full-disc copy";
                    ctx.artifacts = CollectPreservationArtifacts(files.NamedPath(prefix).wstring(),chain);
                    const auto logFile = files.StageNamed(prefix+L".log").wstring();
                    if (!reader.SaveReadLog(chain,logFile,&history)) return false;
                    ctx.artifacts.push_back(logFile);
                    if (missingArtifact) ctx.artifacts.push_back(prefix+L".missing");
                    return PublishPreservationSet(files,chain,ctx,evidenceFile);
                };
                Check(!publish(true) && !std::filesystem::exists(prefix+L".bin") &&
                    !std::filesystem::exists(prefix+L".sub") && !std::filesystem::exists(prefix+L".cue") &&
                    !std::filesystem::exists(prefix+L".log") && !std::filesystem::exists(evidenceFile),
                    "Failure hashing a staged artifact publishes neither corrected data nor incomplete history");
                Check(publish() && readText(evidenceFile).find(R"("crc_only_repaired_lbas": [6])")!=std::string::npos &&
                    readText(evidenceFile).find("crc-history.sub")!=std::string::npos &&
                    readText(evidenceFile).find(".optiscan-stage-")==std::string::npos,
                    "The image, original Q packets and log publish together under the final filenames");
                const auto beforeBin = bytes(prefix+L".bin"), beforeSub = bytes(prefix+L".sub");
                const auto beforeCue = bytes(prefix+L".cue"), beforeLog = bytes(prefix+L".log");
                const auto beforeManifest = bytes(evidenceFile);
                auto replacement = chain;
                replacement.cdText.albumTitle = "replacement";
                replacement.rawSectors[0][0] ^= 1;
                replacement.rawSectors[0][AUDIO_SECTOR_SIZE] ^= 1;
                std::swap(chain,replacement);
                ++history.reads;
                HANDLE locked = CreateFileW(evidenceFile.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,
                    OPEN_EXISTING,0,nullptr);
                const bool blocked = locked!=INVALID_HANDLE_VALUE && !publish();
                if (locked!=INVALID_HANDLE_VALUE) CloseHandle(locked);
                Check(blocked && bytes(prefix+L".bin")==beforeBin && bytes(prefix+L".sub")==beforeSub &&
                    bytes(prefix+L".cue")==beforeCue && bytes(prefix+L".log")==beforeLog &&
                    bytes(evidenceFile)==beforeManifest,
                    "A locked manifest rolls back the corrected SUB, BIN, CUE and log on overwrite");
                std::swap(chain,replacement);
                --history.reads;
                auto inspectChain = [&](BurnMode mode) {
                    std::vector<OpticalDrive::TrackWriteInfo> layout;
                    DWORD count = 0;
                    std::string title, performer, catalog;
                    BurnSource source;
                    if (!reader.LoadWriteSource(prefix+L".bin",prefix+L".cue",prefix+L".sub",
                        layout,count,title,performer,catalog,false)) return BurnFidelity::Image{};
                    return WriteDiscInternal::InspectSource(source,prefix+L".bin",prefix+L".cue",prefix+L".sub",
                        mode,count,layout,[] {return false;});
                };
                auto disallowChain = [&] {
                    const auto checked = inspectChain(BurnMode::Archival);
                    return !checked.ready && checked.reason=="unconfirmed Q damage at LBA 7" &&
                        !checked.repaired && !inspectChain(BurnMode::Playback).ready;
                };
                Check(disallowChain(), "A copy-time CRC repair cannot become the second vote for an archival or playback repair");
                auto rawImage = inspectChain(BurnMode::RawAsSaved);
                Check(rawImage.ConfirmAsSaved([](const auto&){return true;}) && rawImage.CanWriteRaw() &&
                    !rawImage.repaired && bytes(prefix+L".sub")==beforeSub,
                    "Repair history leaves explicit as-saved recording available and byte-exact");
                history.resumed = std::move(history.recovered);
                history.resumedCrcOnly = std::move(history.crcOnly);
                history.resumedMultiBit = std::move(history.multiBit);
                Check(publish() && disallowChain() &&
                    readText(evidenceFile).find(R"("checkpoint_inferred_multi_bit_crc_lbas": [6])")!=std::string::npos,
                    "A resumed inferred CRC is recorded and cannot support a later writer-side repair");
                history.resumedMultiBit.clear();
                history.resumedCrcOnly.clear();
                Check(publish() && disallowChain(), "A checkpoint reread is excluded from independent writer votes");
                history.resumed.clear();
                history.originals.clear();
                Check(publish() && inspectChain(BurnMode::Archival).ready &&
                    inspectChain(BurnMode::Archival).repaired==1,
                    "Two independently captured votes still allow a unique archival repair");
            }
            // The final frame is 64 sectors away from the inferred position.
            // Test saved streams as well as corrections that are still staged.
            {
                const auto file=(temp / L"countdown-whole.sub").wstring();
                const auto running=[] { return false; };
                for (bool zeroLast : {false,true}) {
                    for (bool conflict : {false,true}) {
                        for (bool staged : {false,true}) {
                            std::vector<BurnFidelity::PW> symbols(120);
                            for (DWORD at=0;at<120;++at) {
                                BurnFidelity::Q q{};
                                const bool pause=at>=10 && at<100;
                                const bool zero=zeroLast != (conflict && at>=93);
                                const DWORD rel=pause ? 100-at-DWORD(zero) : at<10 ? at : at-100;
                                BuildPositionQ(q.data(),0,at<10 ? 1 : 2,pause ? 0 : 1,0,BYTE(rel/75),BYTE(rel%75),
                                    0,BYTE((at+150)/75),BYTE((at+150)%75));
                                if (at==99 && staged) q[11]^=1;
                                BurnFidelity::Overlay(symbols[at],q);
                            }
                            std::ofstream stream(std::filesystem::path(file),std::ios::binary);
                            stream.write(reinterpret_cast<const char*>(symbols.data()),120*SUBCHANNEL_SIZE);
                            stream.close();
                            std::vector<bool> history(120);
                            history[35]=true;
                            for (auto mode : {BurnMode::Archival,BurnMode::Playback}) {
                                BurnFidelity::Image writer;
                                writer.mode=mode;
                                writer.sectors=120;
                                writer.tracks.emplace_back(1,0,0);
                                writer.tracks.emplace_back(2,100,10);
                                const bool ready=writer.Load(file,running,history,history);
                                if (conflict)
                                    Check(!ready && !writer.CanWriteRaw() && !writer.repaired && writer.sub==symbols &&
                                        writer.reason.find("contradicts inferred CRC at LBA 35")!=std::string::npos,
                                        "Both writer modes reject a distant conflicting countdown before applying fixes");
                                else
                                    Check(ready && writer.repaired==unsigned(staged),
                                        "Both countdown conventions permit consistent archival and playback corrections");
                            }
                        }
                    }
                }

                // After a shifted gap, a program inference must not cross
                // the observed transition to find support at the TOC.
                std::vector<BurnFidelity::PW> symbols(120);
                for (DWORD at=0;at<120;++at) {
                    BurnFidelity::Q q{};
                    const DWORD rel=at<10 ? at : at<100 ? 100-at : at-100;
                    BuildPositionQ(q.data(),0,at<10 ? 1 : 2,at>=10 && at<100 ? 0 : 1,
                        0,BYTE(rel/75),BYTE(rel%75),0,BYTE((at+150)/75),BYTE((at+150)%75));
                    BurnFidelity::Overlay(symbols[at],q);
                }
                std::ofstream stream(std::filesystem::path(file),std::ios::binary);
                stream.write(reinterpret_cast<const char*>(symbols.data()),120*SUBCHANNEL_SIZE);
                stream.close();
                std::vector<bool> history(120);
                history[102]=true;
                BurnFidelity::Image shiftedWriter;
                shiftedWriter.mode=BurnMode::Archival;
                shiftedWriter.sectors=120;
                shiftedWriter.tracks.emplace_back(1,0,0);
                shiftedWriter.tracks.emplace_back(2,10,10);
                Check(shiftedWriter.Load(file,running,history,history) &&
                    shiftedWriter.tracks[1].index01==100 && shiftedWriter.tracks[1].toc==10,
                    "The writer bounds inference at the captured INDEX 01 without moving the TOC");
            }
            // The physical start of track 2 can differ from its CUE start.
            // Persist both single- and multi-bit endpoints through the real
            // BIN/SUB/manifest reader, including previous checkpoint repairs.
            for (bool gap : {false,true}) {
                auto capture=repaired;
                capture.tracks[1].qIndexes=QTrackIndexes{10,gap ? 13ul : 10ul};
                const std::vector<DWORD> targets{0,9,gap ? 13ul : 19ul,29};
                std::array<BurnFidelity::Q,30> packets{};
                std::vector<BYTE> cleanSub;
                for (DWORD at=0;at<30;++at) {
                    auto& q=packets[at];
                    q=position(at);
                    if (gap && at>=10 && at<20)
                        BuildPositionQ(q.data(),0,2,at<13 ? 0 : 1,0,0,
                            BYTE(at<13 ? 13-at : at-13),0,2,BYTE(at));
                    BurnFidelity::PW pw{};
                    pw.fill(0xad);
                    BurnFidelity::Overlay(pw,q);
                    cleanSub.insert(cleanSub.end(),pw.begin(),pw.end());
                    if (std::find(targets.begin(),targets.end(),at)!=targets.end()) {
                        q[10]^=at==9 ? 1 : 3;
                        BurnFidelity::Overlay(pw,q);
                    }
                    std::copy(pw.begin(),pw.end(),capture.rawSectors[at].begin()+AUDIO_SECTOR_SIZE);
                }
                CopyQRecovery::Report history;
                const auto running=[] {return false;};
                const auto endpointResult=CopyQRecovery::Check(capture,history,
                    [&](const CopyQRecovery::Target& t,unsigned){return packets[t.lba];},
                    running,nullptr,[]{return 30ul;});
                const auto prefix=(temp / (gap ? L"audio-edges-gap" : L"audio-edges-direct")).wstring();
                Check(endpointResult==CopyQRecovery::Status::Complete && history.crcOnly==targets &&
                    history.programEdges.size()==targets.size() && history.originals.size()==targets.size() &&
                    history.multiBit.size()==3 && reader.SaveToFile(capture,prefix) &&
                    bytes(prefix+L".bin")==expectedBin && bytes(prefix+L".sub")==cleanSub,
                    "Save audio endpoints with unchanged BIN and P/R-W bytes and correct physical clocks");
                const auto manifest=prefix+L".manifest.json";
                PreservationManifestContext ctx;
                ctx.qRecovery=&history;
                ctx.artifacts=CollectPreservationArtifacts(prefix,capture);
                auto inspect=[&](BurnMode mode) {
                    std::vector<OpticalDrive::TrackWriteInfo> layout;
                    DWORD count=0;
                    std::string title,performer,catalog;
                    BurnSource source;
                    if (!reader.LoadWriteSource(prefix+L".bin",prefix+L".cue",prefix+L".sub",
                        layout,count,title,performer,catalog,false)) return BurnFidelity::Image{};
                    return WriteDiscInternal::InspectSource(source,prefix+L".bin",prefix+L".cue",prefix+L".sub",
                        mode,count,layout,running);
                };
                for (bool resumed : {false,true}) {
                    if (resumed) {
                        history.resumed=std::move(history.recovered);
                        history.resumedCrcOnly=std::move(history.crcOnly);
                        history.resumedMultiBit=std::move(history.multiBit);
                    }
                    Check(WritePreservationManifest(capture,ctx,manifest),"Publish current or resumed audio endpoint history");
                    const auto json=readText(manifest);
                    bool originals=true;
                    for (DWORD at : targets) {
                        std::string hex;
                        constexpr char digits[]="0123456789abcdef";
                        for (BYTE b : packets[at]) { hex+=digits[b>>4]; hex+=digits[b&15]; }
                        originals &= json.find("\""+std::to_string(at)+"\":\""+hex+"\"")!=std::string::npos;
                    }
                    Check(originals && json.find(R"("lba":29,"track":3,"index01_lba":20,"lead_out_lba":30)")!=std::string::npos,
                        "The manifest stores all 12 original bytes at each physical endpoint and the separate lead-out");
                    const auto archival=inspect(BurnMode::Archival);
                    Check(archival.ready && archival.tracks[1].index01==(gap ? 13ul : 10ul) &&
                        inspect(BurnMode::Playback).ready && bytes(prefix+L".sub")==cleanSub,
                        "Archival and playback writers independently verify current and resumed track endpoints");
                }
                if (history.programEdges.size()==targets.size()) {
                    history.programEdges.back().leadOut=0;
                    Check(WritePreservationManifest(capture,ctx,manifest) && !inspect(BurnMode::Archival).ready &&
                        !inspect(BurnMode::Playback).ready,"The image length is not proof of the final track boundary");
                    history.programEdges.back().leadOut=30;
                    history.resumed.push_back(10);
                    Check(WritePreservationManifest(capture,ctx,manifest) && !inspect(BurnMode::Archival).ready &&
                        !inspect(BurnMode::Playback).ready,"A repaired transition cannot confirm an inferred program endpoint");
                    auto asSaved=inspect(BurnMode::RawAsSaved);
                    Check(asSaved.ConfirmAsSaved([](const auto&){return true;}) && asSaved.CanWriteRaw() &&
                        bytes(prefix+L".sub")==cleanSub,"Raw as saved remains available with uncertain endpoint evidence");
                }
            }

            // A unique one-bit solution in the SUB does not establish the
            // physical lead-out. Cover the actual manifest-to-writer path.
            {
                auto capture=repaired;
                auto badLast=position(29);
                badLast[11]^=1;
                BurnFidelity::PW lastPW{};
                BurnFidelity::Overlay(lastPW,badLast);
                std::copy(lastPW.begin(),lastPW.end(),capture.rawSectors[29].begin()+AUDIO_SECTOR_SIZE);
                CopyQRecovery::Report history;
                const auto running=[] {return false;};
                const auto endpointStatus=CopyQRecovery::Check(capture,history,
                    [&](const CopyQRecovery::Target&,unsigned){return badLast;},running,nullptr,[]{return 31ul;});
                const auto prefix=(temp / L"unconfirmed-lead-out").wstring();
                Check(endpointStatus==CopyQRecovery::Status::Complete && history.unresolved==std::vector<DWORD>{29} &&
                    history.programEdges.empty() && reader.SaveToFile(capture,prefix),
                    "Mismatched fresh lead-out leaves the single-bit final CRC error unresolved");
                PreservationManifestContext ctx;
                ctx.qRecovery=&history;
                ctx.artifacts=CollectPreservationArtifacts(prefix,capture);
                Check(WritePreservationManifest(capture,ctx,prefix+L".manifest.json"),
                    "Save the unresolved final packet without independent lead-out proof");
                const auto before=bytes(prefix+L".sub");
                for (auto mode : {BurnMode::Archival,BurnMode::Playback,BurnMode::RawAsSaved}) {
                    BurnSource source;
                    std::vector<OpticalDrive::TrackWriteInfo> layout;
                    DWORD count=0;
                    std::string title,performer,catalog;
                    Check(reader.LoadWriteSource(prefix+L".bin",prefix+L".cue",prefix+L".sub",layout,count,
                        title,performer,catalog,false),"Load the saved image with a one-bit final error");
                    auto writer=WriteDiscInternal::InspectSource(source,prefix+L".bin",prefix+L".cue",prefix+L".sub",
                        mode,count,layout,running);
                    const bool allowed=mode==BurnMode::RawAsSaved;
                    if (allowed) writer.ConfirmAsSaved([](const auto&){return true;});
                    Check(writer.CanWriteRaw()==allowed && !writer.repaired && writer.sub.size()==30 &&
                        BurnFidelity::Extract(writer.sub.back())==badLast && bytes(prefix+L".sub")==before &&
                        (allowed || writer.reason.find("lead-out")!=std::string::npos),
                        "Only confirmed Raw as saved may keep a failed final CRC without lead-out evidence");
                }
            }
            // Exercise the same boundary evidence at capture and when opening
            // an older image that already contains an inferred edge checksum.
            {
                enum class Case { Good, Impossible, EarlierJump, Reset, Masked, Shifted,
                    LeadingMCN, LeadingISRC, Malformed, EarlierGap, StagedReset, Sparse };
                constexpr const char* descriptions[] = {
                    "consistent clocks", "impossible previous time", "previous clock jump", "repeated zero",
                    "metadata at INDEX 01", "shifted elapsed clock after metadata", "MCN at INDEX 00",
                    "ISRC at INDEX 00", "malformed MCN", "contradictory earlier gap", "staged elapsed reset",
                    "no intact elapsed progression"
                };
                const auto file=(temp / L"edge-clocks.sub").wstring();
                const auto running=[] { return false; };
                auto exercise=[&](Case scenario, DWORD target, bool accept) {
                    DiscInfo disc;
                    disc.includeSubchannel=true;
                    disc.tracks.resize(2);
                    auto& one=disc.tracks[0];
                    one.trackNumber=1;
                    one.endLBA=9;
                    one.qIndexes=QTrackIndexes{0,0};
                    auto& two=disc.tracks[1];
                    two.trackNumber=2;
                    two.pregapLBA=10;
                    two.startLBA=two.index01LBA=30;
                    two.endLBA=59;
                    two.qIndexes=QTrackIndexes{10,30};
                    disc.leadOutLBA=60;
                    std::vector<BurnFidelity::PW> symbols(60);
                    BurnFidelity::Q bad{};
                    for (DWORD at=0;at<60;++at) {
                        BurnFidelity::Q q{};
                        const bool previous=at<10 && !(at==9 && scenario==Case::EarlierGap);
                        const bool pause=!previous && at<30;
                        DWORD rel=previous ? at : pause ? 30-at : at-30;
                        if (scenario==Case::Impossible && at==9) rel=600;
                        if (scenario==Case::EarlierJump && at==8) --rel;
                        if (scenario==Case::Reset && at==31) rel=0;
                        if ((scenario==Case::Shifted || scenario==Case::StagedReset) && at>=31) --rel;
                        BuildPositionQ(q.data(),0,previous ? 1 : 2,pause ? 0 : 1,
                            0,BYTE(rel/75),BYTE(rel%75),0,2,BYTE(at));
                        if ((at==30 && (scenario==Case::Masked || scenario==Case::Shifted)) ||
                            (scenario==Case::Sparse && at>30 && at<=36))
                            EncodeMCN(q.data(),"0075677229726",BYTE(at));
                        if (at==10 && (scenario==Case::LeadingMCN || scenario==Case::Malformed)) {
                            EncodeMCN(q.data(),"0075677229726",BYTE(at));
                            if (scenario==Case::Malformed) { q[8]=1; SubchannelFillCRC(q.data()); }
                        }
                        if (at==10 && scenario==Case::LeadingISRC)
                            EncodeISRC(q.data(),"USABC2600001",BYTE(at));
                        if (at==31 && scenario==Case::StagedReset) q[11]^=1;
                        BurnFidelity::Overlay(symbols[at],q);
                        if (at==target) { q[10]^=3; bad=q; }
                        BurnFidelity::PW captured{};
                        BurnFidelity::Overlay(captured,q);
                        auto& sector=disc.rawSectors.emplace_back(RAW_SECTOR_SIZE);
                        std::copy(captured.begin(),captured.end(),sector.begin()+AUDIO_SECTOR_SIZE);
                    }
                    CopyQRecovery::Report history;
                    const auto result=CopyQRecovery::Check(disc,history,
                        [&](const CopyQRecovery::Target& t,unsigned)->std::optional<BurnFidelity::Q>{
                            if (t.lba==target) return bad;
                            return {};
                        },running);
                    const auto label=std::string(descriptions[int(scenario)])+" at LBA "+std::to_string(target);
                    const bool program=target==9 || target==30;
                    const auto& listed=accept ? (program ? history.crcOnly : history.pregap) : history.unresolved;
                    Check(result==CopyQRecovery::Status::Complete && !listed.empty() && listed.front()==target &&
                        !history.originals.empty() && history.originals.front().packet==bad,(label+" checks the copy and original packet").c_str());
                    std::ofstream stream(std::filesystem::path(file),std::ios::binary);
                    stream.write(reinterpret_cast<const char*>(symbols.data()),60*SUBCHANNEL_SIZE);
                    stream.close();
                    std::vector<bool> inferred(60);
                    inferred[target]=true;
                    for (auto mode : {BurnMode::Archival,BurnMode::Playback}) {
                        BurnFidelity::Image writer;
                        writer.mode=mode;
                        writer.sectors=60;
                        writer.tracks.emplace_back(1,0,0);
                        writer.tracks.emplace_back(2,30,10);
                        std::vector<CopyQRecovery::ProgramEdge> edges;
                        if (program) edges.push_back({target,target==9 ? 0ul : 30ul,target==9 ? 1 : 2});
                        const auto ready=writer.Load(file,running,inferred,inferred,{{0,0},{10,30}},edges);
                        Check(ready==accept && writer.ready==accept &&
                            (!ready || writer.tracks[1].edge==10) &&
                            ((ready && mode==BurnMode::Playback) || writer.sub==symbols),
                            (label+(mode==BurnMode::Archival ? " checks archival" : " checks playback")).c_str());
                    }
                    if (program && (scenario==Case::Good || scenario==Case::Impossible || scenario==Case::Reset)) {
                        BurnFidelity::Image staged;
                        staged.mode=BurnMode::Archival;
                        staged.sectors=60;
                        staged.tracks.emplace_back(1,0,0);
                        staged.tracks.emplace_back(2,30,10);
                        staged.sub=symbols;
                        staged.sub[target][95]^=0x40;
                        const auto damaged=staged.sub;
                        Check(staged.Analyze(running)==accept && staged.repaired==unsigned(accept) &&
                            staged.sub==(accept ? symbols : damaged),
                            (label+" checks a single-bit writer repair without a manifest").c_str());
                    }
                };
                for (DWORD target : {10u,29u}) {
                    exercise(Case::Good,target,true);
                    for (auto scenario : {Case::Impossible,Case::EarlierJump,Case::Reset,
                            Case::EarlierGap,Case::StagedReset,Case::Sparse})
                        exercise(scenario,target,false);
                }
                exercise(Case::Masked,10,true);
                exercise(Case::Shifted,10,false);
                exercise(Case::LeadingMCN,29,true);
                exercise(Case::LeadingISRC,29,true);
                exercise(Case::Malformed,29,false);
                exercise(Case::Good,30,true);
                exercise(Case::EarlierGap,30,false);
                exercise(Case::Impossible,30,false);
                exercise(Case::LeadingMCN,30,true);
                exercise(Case::Good,9,true);
                exercise(Case::Masked,9,true);
                exercise(Case::Shifted,9,false);
                exercise(Case::Reset,9,false);
                exercise(Case::StagedReset,9,false);
                exercise(Case::Sparse,9,false);
            }

            // Save a real two-track capture with both edge checksums damaged.
            // The earlier track and elapsed positions are transition checks only.
            for (bool zeroLast : {false,true}) {
                auto capture=repaired;
                capture.tracks.resize(2);
                capture.tracks[0].endLBA=4;
                auto& second=capture.tracks[1];
                second.pregapLBA=5;
                second.startLBA=second.index01LBA=20;
                second.endLBA=29;
                second.qIndexes=QTrackIndexes{5,20};
                std::array<BurnFidelity::Q,30> packets{};
                std::vector<BYTE> expected;
                for (DWORD at=0;at<30;++at) {
                    auto& q=packets[at];
                    const bool pause=at>=5 && at<20;
                    const DWORD rel=pause ? 20-at-DWORD(zeroLast) : at<5 ? at : at-20;
                    BuildPositionQ(q.data(),0,at<5 ? 1 : 2,pause ? 0 : 1,0,0,BYTE(rel),0,2,BYTE(at));
                    BurnFidelity::PW pw{};
                    pw.fill(0xad);
                    BurnFidelity::Overlay(pw,q);
                    expected.insert(expected.end(),pw.begin(),pw.end());
                    if (at==5) q[10]^=1;
                    if (at==19) q[11]^=0x83;
                    BurnFidelity::Overlay(pw,q);
                    std::copy(pw.begin(),pw.end(),capture.rawSectors[at].begin()+AUDIO_SECTOR_SIZE);
                }
                const auto running=[] {return false;};
                auto reread=[&](const CopyQRecovery::Target& t,unsigned){return packets[t.lba];};
                CopyQRecovery::Report history;
                auto wrong=capture;
                auto other=packets[4];
                other[1]=2;
                SubchannelFillCRC(other.data());
                BurnFidelity::PW pw{};
                BurnFidelity::Overlay(pw,other);
                std::copy(pw.begin(),pw.end(),wrong.rawSectors[4].begin()+AUDIO_SECTOR_SIZE);
                Check(CopyQRecovery::Check(wrong,history,reread,running)==CopyQRecovery::Status::Complete &&
                    history.unresolved==std::vector<DWORD>{5,19} && history.pregap.empty(),
                    "A contradictory previous-track packet invalidates both edge reconstructions");
                const auto prefix=(temp / (zeroLast ? L"edges-zero" : L"edges-one")).wstring();
                Check(CopyQRecovery::Check(capture,history,reread,running)==CopyQRecovery::Status::Complete &&
                    history.pregap==std::vector<DWORD>{5,19} && history.multiBit==std::vector<DWORD>{19} &&
                    reader.SaveToFile(capture,prefix) && bytes(prefix+L".sub")==expected &&
                    bytes(prefix+L".bin")==expectedBin,"Both saved edge CRCs change without modifying audio or P/R-W");
                const auto manifest=prefix+L".manifest.json";
                PreservationManifestContext ctx;
                ctx.qRecovery=&history;
                ctx.artifacts=CollectPreservationArtifacts(prefix,capture);
                auto inspect=[&](BurnMode mode) {
                    std::vector<OpticalDrive::TrackWriteInfo> layout;
                    DWORD count=0;
                    std::string title,performer,catalog;
                    BurnSource source;
                    if (!reader.LoadWriteSource(prefix+L".bin",prefix+L".cue",prefix+L".sub",
                        layout,count,title,performer,catalog,false)) return BurnFidelity::Image{};
                    return WriteDiscInternal::InspectSource(source,prefix+L".bin",prefix+L".cue",prefix+L".sub",
                        mode,count,layout,running);
                };
                auto hex=[](const BurnFidelity::Q& q) {
                    constexpr char digits[]="0123456789abcdef";
                    std::string text;
                    for (BYTE b : q) { text+=digits[b>>4]; text+=digits[b&15]; }
                    return text;
                };
                for (bool resumed : {false,true}) {
                    if (resumed) {
                        history.resumed=std::move(history.recovered);
                        history.resumedCrcOnly=std::move(history.crcOnly);
                        history.resumedMultiBit=std::move(history.multiBit);
                        history.resumedPregap=std::move(history.pregap);
                    }
                    Check(WritePreservationManifest(capture,ctx,manifest),"Save the confirmed boundary pair for burn checks");
                    const auto json=readText(manifest);
                    const auto field=resumed ? R"("checkpoint_pregap_crc_reconstructed_lbas": [5, 19])" :
                        R"("pregap_crc_reconstructed_lbas": [5, 19])";
                    Check(json.find(field)!=std::string::npos &&
                        json.find("\"5\":\""+hex(packets[5])+"\"")!=std::string::npos &&
                        json.find("\"19\":\""+hex(packets[19])+"\"")!=std::string::npos,
                        "The manifest retains both original 12-byte edge packets and their physical LBAs");
                    Check(inspect(BurnMode::Archival).ready && inspect(BurnMode::Playback).ready &&
                        bytes(prefix+L".sub")==expected,"Both writers accept independently confirmed current and resumed edges");
                }
                second.qIndexes.reset();
                Check(WritePreservationManifest(capture,ctx,manifest) && !inspect(BurnMode::Archival).ready &&
                    !inspect(BurnMode::Playback).ready,"An inferred edge in the SUB cannot confirm its own boundary");
                second.qIndexes=QTrackIndexes{5,20};
                history.resumed.push_back(4);
                Check(WritePreservationManifest(capture,ctx,manifest) && !inspect(BurnMode::Archival).ready,
                    "A previous-track repair cannot confirm the leading transition at burn time");
                history.resumed={5,19,14,15,16,17,18};
                Check(WritePreservationManifest(capture,ctx,manifest) && !inspect(BurnMode::Playback).ready,
                    "The writer needs two intact countdown positions for the last frame");
                auto edgeRaw=inspect(BurnMode::RawAsSaved);
                Check(edgeRaw.ConfirmAsSaved([](const auto&){return true;}) && edgeRaw.CanWriteRaw() &&
                    bytes(prefix+L".sub")==expected,"Raw as saved remains available for uncertain edge evidence");
            }
            // LBA 10 has independent evidence on both sides. A write-time
            // correction at 15 can use 17 and 18 outside that six-sector window.
            for (auto [pregap,conflict] : {std::pair{false,true}, {false,false}, {true,true}, {true,false}}) {
                auto capture = repaired;
                capture.tracks.resize(pregap ? 2 : 1);
                capture.tracks[0].endLBA = pregap ? 4 : 29;
                if (pregap) {
                    auto& second = capture.tracks[1];
                    second.pregapLBA=5;
                    second.startLBA=second.index01LBA=20;
                    second.endLBA=29;
                    second.qIndexes=QTrackIndexes{5,20};
                }
                BurnFidelity::Q original{};
                for (DWORD at=0; at<30; ++at) {
                    BurnFidelity::Q q{};
                    const bool shifted = conflict && (at==15 || at>=17);
                    if (pregap && at>=5 && at<20)
                        BuildPositionQ(q.data(),0,2,0,0,0,BYTE(20-at-DWORD(shifted)),0,2,BYTE(at));
                    else if (pregap && at>=20)
                        BuildPositionQ(q.data(),0,2,1,0,0,BYTE(at-20),0,2,BYTE(at));
                    else
                        BuildPositionQ(q.data(),0,1,1,0,BYTE(shifted),BYTE(at),0,2,BYTE(at));
                    if (at==10) {
                        q[10]^=3;
                        original=q;
                    }
                    if (at==15) q[11]^=1;
                    BurnFidelity::PW pw{};
                    BurnFidelity::Overlay(pw,q);
                    std::copy(pw.begin(),pw.end(),capture.rawSectors[at].begin()+AUDIO_SECTOR_SIZE);
                }
                CopyQRecovery::Report history;
                const auto checked=CopyQRecovery::Check(capture,history,
                    [&](const CopyQRecovery::Target& t,unsigned)->std::optional<BurnFidelity::Q>{
                        if (t.lba==10) return original;
                        return {};
                    },[]{return false;});
                if (pregap && conflict) {
                    Check(checked==CopyQRecovery::Status::Complete && history.recovered.empty() &&
                        history.unresolved==std::vector<DWORD>{10,15},
                        "Conflicting countdowns at 17 and 18 already veto copy-time inference at 10");
                    // Recreate the saved image from the earlier release to
                    // exercise the independent writer check on legacy files.
                    auto corrected=original;
                    SubchannelFillCRC(corrected.data());
                    BurnFidelity::PW symbols{};
                    BurnFidelity::Overlay(symbols,corrected);
                    std::copy(symbols.begin(),symbols.end(),capture.rawSectors[10].begin()+AUDIO_SECTOR_SIZE);
                    history.recovered=history.crcOnly=history.multiBit=history.pregap={10};
                    history.unresolved={15};
                }
                const auto prefix=(temp / (std::wstring(pregap ? L"countdown" : L"inferred") +
                    (conflict ? L"-conflict" : L"-normal"))).wstring();
                Check(checked==CopyQRecovery::Status::Complete && history.multiBit==std::vector<DWORD>{10} &&
                    history.unresolved==std::vector<DWORD>{15} && reader.SaveToFile(capture,prefix),
                    "Save the independently inferred position beside an unresolved writer candidate");
                const auto before=bytes(prefix+L".sub");
                auto inspect = [&](BurnMode mode) {
                    std::vector<OpticalDrive::TrackWriteInfo> layout;
                    DWORD count=0;
                    std::string title, performer, catalog;
                    BurnSource source;
                    if (!reader.LoadWriteSource(prefix+L".bin",prefix+L".cue",prefix+L".sub",
                        layout,count,title,performer,catalog,false)) return BurnFidelity::Image{};
                    return WriteDiscInternal::InspectSource(source,prefix+L".bin",prefix+L".cue",prefix+L".sub",
                        mode,count,layout,[] {return false;});
                };
                for (bool resumed : {false,true}) {
                    if (resumed) {
                        history.resumed=std::move(history.recovered);
                        history.resumedCrcOnly=std::move(history.crcOnly);
                        history.resumedMultiBit=std::move(history.multiBit);
                        history.resumedPregap=std::move(history.pregap);
                    }
                    PreservationManifestContext ctx;
                    ctx.qRecovery=&history;
                    ctx.artifacts=CollectPreservationArtifacts(prefix,capture);
                    Check(WritePreservationManifest(capture,ctx,prefix+L".manifest.json"),
                        "Write current or resumed inference history for the proposed writer correction");
                    if (pregap) {
                        const auto json=readText(prefix+L".manifest.json");
                        const auto field=resumed ? R"("checkpoint_pregap_crc_reconstructed_lbas": [10])" :
                            R"("pregap_crc_reconstructed_lbas": [10])";
                        Check(json.find(field)!=std::string::npos &&
                            json.find(R"("10":"0102000000100000021025d4")")!=std::string::npos,
                            "The manifest records the exact original INDEX 00 packet and current or earlier physical LBA");
                        BurnFidelity::PW symbols{};
                        if (before.size()==30*SUBCHANNEL_SIZE)
                            std::copy_n(before.begin()+10*SUBCHANNEL_SIZE,SUBCHANNEL_SIZE,symbols.begin());
                        auto corrected=original;
                        SubchannelFillCRC(corrected.data());
                        Check(BurnFidelity::Extract(symbols)==corrected && bytes(prefix+L".bin")==expectedBin,
                            "The saved SUB contains the repaired countdown and the original BIN remains unchanged");
                    }
                    const auto archival=inspect(BurnMode::Archival);
                    if (conflict) {
                        Check(!archival.ready && !archival.repaired &&
                            archival.reason.find("contradicts inferred CRC at LBA 10")!=std::string::npos &&
                            archival.sub.size()==30 && !BurnFidelity::Valid(BurnFidelity::Extract(archival.sub[15])) &&
                            !inspect(BurnMode::Playback).ready,
                            "Both writers veto contradictory staged repairs before changing the in-memory SUB");
                        auto asSaved=inspect(BurnMode::RawAsSaved);
                        Check(asSaved.ConfirmAsSaved([](const auto&){return true;}) && asSaved.CanWriteRaw() &&
                            !asSaved.repaired && bytes(prefix+L".sub")==before,
                            "Explicit raw-as-saved mode remains available without applying the rejected fix");
                    } else {
                        Check(archival.ready && archival.repaired==1 && (!pregap || inspect(BurnMode::Playback).ready) &&
                            bytes(prefix+L".sub")==before,
                            "A compatible writer correction near a current or resumed inference remains available");
                    }
                }
            }
            for (const auto mode : {PregapMode::Include, PregapMode::Skip, PregapMode::Separate}) {
                // The first session and, in two modes, both pauses are absent
                // from the main SUB. Repair addresses always stay physical.
                auto selected = repaired;
                selected.selectedSession = 2;
                selected.pregapMode = mode;
                auto& second = selected.tracks[1];
                second.session = 2;
                second.pregapLBA = 105;
                second.startLBA = 107;
                second.endLBA = 116;
                auto& third = selected.tracks[2];
                third.session = 2;
                third.pregapLBA = 117;
                third.startLBA = 118;
                third.endLBA = 127;
                selected.leadOutLBA = 128;
                selected.rawSectors.resize(mode==PregapMode::Skip ? 20 : 23);
                CopyQRecovery::Report prior;
                prior.checked = selected.rawSectors.size();
                prior.unresolved = prior.vetoed = {110};
                prior.recovered = {109};
                if (mode!=PregapMode::Skip) prior.recovered.push_back(106);
                prior.crcOnly = prior.multiBit = {109};
                prior.resumed = prior.resumedCrcOnly = prior.resumedMultiBit = {119};
                const auto selectedPath = (temp / (L"session-" + std::to_wstring(int(mode)))).wstring();
                ArtifactTransaction files(selectedPath);
                PreservationManifestContext ctx;
                ctx.workflow = "Recovery rip";
                ctx.qRecovery = &prior;
                ctx.artifacts = CollectPreservationArtifacts(files.NamedPath(selectedPath).wstring(),selected);
                BurnSource source;
                std::string reason;
                std::vector<bool> mask, inferred, vetoed;
                std::vector<bool> expectedMask(mode==PregapMode::Include ? 23 : 20);
                expectedMask[mode==PregapMode::Include ? 4 : 2] = true;
                expectedMask[mode==PregapMode::Include ? 14 : 11] = true;
                const auto expectedInferred = expectedMask;
                std::vector<bool> expectedVeto(expectedMask.size());
                expectedVeto[mode==PregapMode::Include ? 5 : 3]=true;
                if (mode==PregapMode::Include) expectedMask[1] = true;
                Check(reader.StageImage(selected,selectedPath,files) &&
                    PublishPreservationSet(files,selected,ctx,selectedPath+L".manifest.json") &&
                    source.Check(selectedPath+L".bin",selectedPath+L".cue",selectedPath+L".sub",reason,&mask,&inferred,
                        nullptr,nullptr,&vetoed)==BurnSource::State::Associated && mask==expectedMask &&
                    inferred==expectedInferred && vetoed==expectedVeto &&
                    std::filesystem::exists(selectedPath+L"_track2_pregap.sub")==(mode==PregapMode::Separate),
                    "Writer maps physical repair LBAs to the selected session and main SUB pregap layout");
            }
            const auto clean = results(Audio::Verified, report);
            Check(clean.find("[OK] Audio integrity | Verified by AccurateRip") != std::string::npos &&
                clean.find("[OK] Q-channel integrity") != std::string::npos &&
                clean.find("1 recovered | 0 unresolved") != std::string::npos &&
                clean.find("[OK] Burn suitability | Captured P-W") != std::string::npos &&
                clean.find("compatible recorder") != std::string::npos,
                "A confirmed recovery can pass all three independent source checks");
            const auto mismatch = results(Audio::Mismatch, report);
            Check(mismatch.find("[WARN] Audio integrity | AccurateRip mismatch") != std::string::npos &&
                mismatch.find("[OK] Q-channel integrity") != std::string::npos &&
                mismatch.find("[OK] Burn suitability") != std::string::npos,
                "An AccurateRip mismatch does not change Q or P-W results");
            Check(results(Audio::Inconclusive, report).find("AccurateRip inconclusive") != std::string::npos,
                "An inconclusive AccurateRip result is distinct from a mismatch or skipped check");
            RecoveryRipResult recovery;
            recovery.subchannelFailures = 1;
            const auto missingPW = results(Audio::NotPerformed, report, &recovery);
            Check(missingPW.find("AccurateRip not performed") != std::string::npos &&
                missingPW.find("[OK] Q-channel integrity") != std::string::npos &&
                missingPW.find("P-W capture incomplete") != std::string::npos,
                "Recovery consensus and a valid Q cannot certify audio or missing P and R-W");
            repaired.includeSubchannel = false;
            const auto skipped = results(Audio::Verified, {});
            Check(skipped.find("[SKIP] Q-channel integrity") != std::string::npos &&
                skipped.find("[SKIP] Burn suitability") != std::string::npos,
                "A copy without subchannels never claims a stale SUB beside the CUE");
            repaired.includeSubchannel = true;
            repaired.pregapMode = PregapMode::Separate;
            repaired.tracks[1].pregapLBA = 8;
            Check(results(Audio::Verified, report).find("Pregaps are missing") != std::string::npos,
                "A separate pregap file cannot certify the main image for full P-W");
            repaired.tracks[1].pregapLBA = 10;
            repaired.pregapMode = PregapMode::Include;
            repaired.tracks.push_back(TrackInfo{});
            repaired.tracks.back().session = 2;
            repaired.tracks.back().isAudio = false;
            Check(results(Audio::NotPerformed, report).find("cannot preserve data tracks") != std::string::npos,
                "Mixed-mode output does not promise an archival audio burn");
            repaired.selectedSession = 2;
            const auto dataOnly = results(Audio::NotPerformed, report);
            Check(dataOnly.find("[N/A] Audio integrity") != std::string::npos &&
                dataOnly.find("[N/A] Burn suitability") != std::string::npos,
                "A data-only session has no audio integrity or audio burn verdict");
            repaired.selectedSession = 1;
            Check(results(Audio::Verified, report).find("[OK] Burn suitability") != std::string::npos,
                "Data in an excluded session does not disqualify an audio image");
            repaired.tracks.pop_back();
            repaired.selectedSession = 0;
            g_interrupt.SetInterrupted(true);
            const auto cancelled = results(Audio::Verified, report);
            g_interrupt.SetInterrupted(false);
            Check(cancelled.find("Source check cancelled") != std::string::npos &&
                cancelled.find("[OK] Audio integrity") != std::string::npos,
                "Cancelling source inspection preserves the completed audio verdict");

            const auto subPath = output + L".sub";
            auto replaceSub = [&](const std::vector<BYTE>& data) {
                std::ofstream file(subPath, std::ios::binary);
                file.write(reinterpret_cast<const char*>(data.data()), data.size());
                file.close();
                return file.good();
            };
            auto damaged = expectedSub;
            damaged[12 * SUBCHANNEL_SIZE + 37] ^= 0x40;
            Check(replaceSub(damaged) &&
                results(Audio::Verified, report).find("do not match the preservation manifest") != std::string::npos,
                "An altered SUB fails the same association check used at burn time");
            const CopyQRecovery::Report unresolved{30,4,{}, {12}};
            Check(updateManifest() && results(Audio::Verified, unresolved).find("requires 1 Q packet repair") !=
                std::string::npos && bytes(subPath) == damaged,
                "A writer-side repair is reported separately without changing the SUB");
            damaged[12 * SUBCHANNEL_SIZE + 38] ^= 0x40;
            Check(replaceSub(damaged) && updateManifest(), "Save an unrepairable Q packet for burn assessment");
            const auto fallback = results(Audio::Verified, unresolved);
            Check(fallback.find("[OK] Audio integrity") != std::string::npos &&
                fallback.find("[WARN] Q-channel integrity") != std::string::npos &&
                fallback.find("unconfirmed Q damage at LBA 12") != std::string::npos &&
                fallback.find("SAO would regenerate") != std::string::npos &&
                fallback.find("Write disc option 4") == std::string::npos &&
                bytes(subPath) == damaged,
                "Unconfirmed Q damage predicts SAO fallback without changing audio verification or the source");
            auto displaced = expectedSub;
            std::copy_n(expectedSub.begin()+13*SUBCHANNEL_SIZE, SUBCHANNEL_SIZE,
                displaced.begin()+12*SUBCHANNEL_SIZE);
            Check(replaceSub(displaced) && updateManifest(), "Save a CRC-valid packet at the wrong address");
            const auto invalidLayout = results(Audio::Verified, {30,0,{},{}});
            Check(invalidLayout.find("[OK] Q-channel integrity") != std::string::npos &&
                invalidLayout.find("[WARN] Burn suitability") != std::string::npos &&
                invalidLayout.find("incompatible SUB layout") != std::string::npos,
                "Clean Q checksums alone cannot certify the archival layout");
        }

        {
            DiscInfo captureDisc;
            captureDisc.includeSubchannel = true;
            captureDisc.leadOutLBA = 30;
            auto& track = captureDisc.tracks.emplace_back();
            track.trackNumber = 1;
            track.endLBA = captureDisc.leadOutLBA - 1;
            Check(RunSecureCapture(reader, captureDisc, 0) && captureDisc.missingSubchannelSectors == 1,
                "Secure PCM rescue keeps the full P-W failure even when audio has no bad sectors");
            CopyQRecovery::Report q;
            auto recoverQ = [&] {
                return CopyQRecovery::Check(captureDisc, q, [](const CopyQRecovery::Target& t, unsigned) {
                    BurnFidelity::Q packet{};
                    BuildPositionQ(packet.data(), 0, 1, 1, 0, 0, BYTE(t.lba), 0, 2, BYTE(t.lba));
                    return packet;
                }, [] { return false; }) == CopyQRecovery::Status::Complete;
            };
            Check(recoverQ() && q.recovered == std::vector<DWORD>{12} && q.unresolved.empty() &&
                captureDisc.missingSubchannelSectors == 1,
                "Two valid Q votes do not restore missing P or R-W");
            const auto path = (temp / L"secure-pw").wstring();
            const auto manifestPath = path + L".manifest.json";
            PreservationManifestContext context;
            context.workflow = "Full-disc copy";
            context.qRecovery = &q;
            auto save = [&] {
                if (!reader.SaveToFile(captureDisc, path)) return false;
                context.artifacts = CollectPreservationArtifacts(path, captureDisc);
                return WritePreservationManifest(captureDisc, context, manifestPath);
            };
            auto summary = [&] {
                std::ostringstream out;
                PrintCopyResults(out, reader, captureDisc, path, CopyVerificationStatus::Verified, q, context.recovery);
                return out.str();
            };
            auto inspect = [&](BurnMode mode) {
                std::vector<OpticalDrive::TrackWriteInfo> layout;
                DWORD sectors = 0;
                std::string title, performer, catalog;
                BurnSource source;
                if (!reader.LoadWriteSource(path+L".bin", path+L".cue", path+L".sub",
                    layout, sectors, title, performer, catalog, false)) return BurnFidelity::Image{};
                return WriteDiscInternal::InspectSource(source, path+L".bin", path+L".cue", path+L".sub",
                    mode, sectors, layout, [] { return false; });
            };
            Check(save() && readText(manifestPath).find("\"subchannel_failures\": 1") != std::string::npos,
                "Secure Copy records missing full captures in the preservation manifest");
            const auto warning = summary();
            Check(warning.find("[OK] Audio integrity") != std::string::npos &&
                warning.find("[OK] Q-channel integrity") != std::string::npos &&
                warning.find(BurnSource::IncompletePW) != std::string::npos,
                "Secure Copy with repaired Q warns only about incomplete P-W");
            auto rejectsRaw = [&](BurnMode mode) {
                const auto src = inspect(mode);
                std::string prompt;
                const bool allowed = BurnFidelity::AllowSAO(src, false,
                    [&](const std::string& message) { prompt = message; return false; });
                return !src.ready && src.reason == BurnSource::IncompletePW && !allowed &&
                    prompt.find(BurnSource::IncompletePW) != std::string::npos;
            };
            Check(rejectsRaw(BurnMode::Archival) && rejectsRaw(BurnMode::Playback),
                "Playback and archival modes require explicit SAO fallback after incomplete Secure Copy");
            auto asSaved = inspect(BurnMode::RawAsSaved);
            bool warned = false;
            Check(!asSaved.CanWriteRaw() && asSaved.ConfirmAsSaved([&](const std::string& message) {
                    warned = message.find(BurnSource::IncompletePW) != std::string::npos;
                    return true;
                }) && warned && asSaved.CanWriteRaw() && !asSaved.ready &&
                std::equal(asSaved.sub[12].begin(), asSaved.sub[12].end(),
                    captureDisc.rawSectors[12].begin()+AUDIO_SECTOR_SIZE),
                "Incomplete hash-matched capture can be written as saved after a specific warning");
            {
                std::fstream changed(path+L".sub", std::ios::binary | std::ios::in | std::ios::out);
                changed.put('\x7f');
            }
            auto changedSource = inspect(BurnMode::RawAsSaved);
            Check(!changedSource.ConfirmAsSaved([](const auto&){return true;}) && !changedSource.CanWriteRaw() &&
                changedSource.reason.find("do not match") != std::string::npos,
                "As-saved approval cannot override a SUB manifest mismatch");
            Check(save(), "Restore the original raw image for normal archival checks");
            const auto badImage = inspect(BurnMode::Archival);
            const auto same = BurnFidelity::Match::Same;
            Check(BurnFidelity::ReadbackResult(badImage, false, same, same, same, same, {same}) ==
                Recording::Inconclusive, "Matching SAO readback cannot certify incomplete P-W as archival");

            // A successful full read in any phase is sufficient, including
            // a real P-W capture in which all non-Q bits happen to be zero.
            const auto before = captureDisc.rawSectors;
            for (int attempt : {1, 2, 3}) {
                Check(RunSecureCapture(reader, captureDisc, attempt) && !captureDisc.missingSubchannelSectors &&
                    captureDisc.rawSectors == before && recoverQ() && q.recovered.empty() &&
                    save() && inspect(BurnMode::Archival).ready &&
                    summary().find("[OK] Burn suitability") != std::string::npos,
                    "A successful full read clears the warning even with quiet P and R-W");
            }

            RecoveryRipResult recovery;
            recovery.subchannelFailures = 1;
            recovery.partial = 1;
            context.workflow = "Recovery rip";
            context.recovery = &recovery;
            Check(save() && rejectsRaw(BurnMode::Archival) &&
                summary().find(BurnSource::IncompletePW) != std::string::npos,
                "Recovery Rip and Write Disc agree when only recovery records missing P-W");
            auto legacyManifest = readText(manifestPath);
            const std::string newField = ", \"subchannel_failures\": 0";
            const auto fieldAt = legacyManifest.find(newField);
            if (fieldAt != std::string::npos) legacyManifest.erase(fieldAt, newField.size());
            std::ofstream(manifestPath) << legacyManifest;
            Check(fieldAt != std::string::npos && rejectsRaw(BurnMode::Archival),
                "Legacy recovery manifests still block incomplete raw P-W");
            const std::string oldField = "\"subchannel_failures\": 1";
            const auto countAt = legacyManifest.find(oldField);
            if (countAt != std::string::npos) legacyManifest[countAt + oldField.size() - 1] = '0';
            std::ofstream(manifestPath) << legacyManifest;
            Check(countAt != std::string::npos && inspect(BurnMode::Archival).ready,
                "Complete legacy recovery manifests still allow raw P-W");
            recovery.subchannelFailures = 0;
            Check(save() && inspect(BurnMode::Archival).ready,
                "Partial audio consensus alone does not indicate missing subchannels");
            Check(!inspect(BurnMode::Archival).missingAudio,
                "Partial audio consensus is distinct from an unrecovered sector");
            recovery.unrecovered = 1;
            Check(save(), "Write recovery manifest with complete P-W but unrecovered audio");
            const auto damaged = inspect(BurnMode::Archival);
            Check(damaged.ready && damaged.missingAudio &&
                BurnFidelity::ReadbackResult(damaged, true, same, same, same, same,
                    BurnFidelity::Audio{same}) == Recording::Inconclusive,
                "Matching placeholder PCM cannot certify an archival capture");
        }

		// An output name can be reused for a new capture. Only the matching
		// CUE and preservation hashes may authorize the optional subcode.
		{
			using Association = BurnSource::State;
			std::string reason;
			const auto bin = raw + L".bin", cue = raw + L".cue", sub = raw + L".sub";
			const auto manifest = raw + L".manifest.json";
			auto checkSource = [&] {
				BurnSource source;
				return source.Check(bin, cue, sub, reason);
			};
			auto mutate = [](const std::wstring& file) {
				std::fstream io(file, std::ios::in | std::ios::out | std::ios::binary);
				char value{};
				io.read(&value, 1);
				io.seekp(0);
				io.put(char(value ^ 1));
			};
			Check(checkSource() == Association::Associated && reason.empty(),
				"Legacy explicit SUB declaration works when no manifest exists");
			Check(BurnSource::DeclaresSub(cue, sub) &&
                BurnSource{}.Check(bin, cue, L"", reason) == Association::Rejected,
				"Missing declared SUB cannot be reported as a clean CUE-only image");
			PreservationManifestContext capture;
			capture.workflow = "Full-disc copy";
			capture.artifacts = CollectPreservationArtifacts(raw, image);
			Check(WritePreservationManifest(image, capture, manifest) &&
				checkSource() == Association::Associated, "Matching manifest binds SUB, CUE and BIN");
			{
				BurnSource source;
				const auto association = source.Check(bin, cue, sub, reason);
				std::fstream edit(sub, std::ios::in | std::ios::out | std::ios::binary);
				Check(association == Association::Associated && !edit, "Checked SUB stays locked during recording");
			}
			for (const auto& file : {bin, cue, sub}) {
				// Keep filenames, lengths and SUB declarations unchanged.
				mutate(file);
				Check(checkSource() == Association::Rejected, "Changed image artifact fails SHA-256 association");
				mutate(file);
			}
			capture.artifacts.pop_back();
			Check(WritePreservationManifest(image, capture, manifest) &&
				checkSource() == Association::Rejected, "SUB absent from artifact list prevents raw recording");
			capture.artifacts.push_back(sub);
			capture.artifacts.push_back(sub);
			Check(WritePreservationManifest(image, capture, manifest) &&
				checkSource() == Association::Rejected, "Duplicate SUB artifact rejected");
			capture.artifacts.pop_back();
			image.includeSubchannel = false;
			Check(WritePreservationManifest(image, capture, manifest) &&
				checkSource() == Association::Rejected, "Manifest explicitly disables subcode even with matching files");
			std::ofstream(manifest) << "{";
			Check(checkSource() == Association::Rejected, "Malformed manifest cannot authorize raw");
			std::filesystem::remove(manifest);
			std::ofstream(cue) << "REM Subchannel in unrelated.sub\nFILE \"raw.bin\" BINARY\n";
			Check(checkSource() == Association::Rejected, "CUE must name the actual SUB");
			for (auto& sector : image.rawSectors) sector.resize(AUDIO_SECTOR_SIZE);
			Check(reader.SaveToFile(image,raw) && std::filesystem::exists(sub) &&
				checkSource() == Association::CueOnly, "Reusing a BIN name without subcode ignores an old SUB");
            {
                using namespace BurnFidelity;
                Image reference;
                const auto matched = Match::Same;
                Check(!BurnSource::DeclaresSub(cue, sub) &&
                    BurnSource{}.Check(bin, cue, sub, reference.reason) == Association::CueOnly &&
                    ReadbackResult(reference, false, matched, matched, matched, matched,
                        Audio{matched}) == Recording::Verified,
                    "Stale SUB neither offers archival mode nor downgrades complete playback readback");
            }
			Check(BurnSource{}.Check(bin, cue, L"", reason) == Association::CueOnly && reason.empty(),
				"A regular CUE-only image still uses SAO");
			image.includeSubchannel = true;
			for (auto& sector : image.rawSectors) sector.resize(RAW_SECTOR_SIZE, 0x55);
		}

		// The reported 12-track layout. Exercise the shared CUE writer and the
		// burn parser without allocating an entire 416 MB audio image.
		DiscInfo album;
		album.leadOutLBA = 176830;
		const std::array<DWORD, 12> starts = {32,14937,29797,52305,63312,75240,
			87245,102692,117460,130967,146267,163202};
		const std::array<DWORD, 12> gaps = {32,10,0,25,0,40,73,45,3,0,95,5};
		for (size_t i = 0; i < starts.size(); ++i) {
			TrackInfo track;
			track.trackNumber = static_cast<int>(i + 1);
			track.startLBA = track.index01LBA = starts[i];
			track.pregapLBA = starts[i] - gaps[i];
			track.endLBA = (i+1 < starts.size() ? starts[i+1] - gaps[i+1] : album.leadOutLBA) - 1;
			album.tracks.push_back(track);
		}
		album.tracks[2].qIndexes = QTrackIndexes{29800,29802};
		album.tracks[4].qIndexes = QTrackIndexes{63312,63315};
		album.tracks[6].qIndexes = QTrackIndexes{87172,87244};
		album.tracks[9].qIndexes = QTrackIndexes{130967,130970};
		const auto albumCue = temp / L"album.cue";
		std::vector<OpticalDrive::TrackWriteInfo> parsed;
		const bool parsedOK = reader.GenerateCueSheet(album, L"album.wav", albumCue.wstring()) &&
			!std::filesystem::exists(temp / L"album_subchannel.cue") &&
			reader.ParseCueSheet(albumCue.wstring(), parsed) && parsed.size() == starts.size();
		Check(parsedOK, "Reported disc generates a single parseable CUE");
		if (parsedOK) {
			DiscInfo burned;
			burned.leadOutLBA = album.leadOutLBA;
			for (size_t i = 0; i < parsed.size(); ++i) {
				const auto& track = parsed[i];
				Check(track.trackNumber == static_cast<int>(i+1) && track.startLBA == starts[i] &&
					track.hasPregap == (gaps[i] != 0) &&
					(!track.hasPregap || track.pregapLBA == starts[i] - gaps[i]),
					"Burn parser preserves TOC track start and compatible INDEX 00");
				TrackInfo copy;
				copy.trackNumber = track.trackNumber;
				copy.startLBA = track.startLBA;
				burned.tracks.push_back(copy);
			}
			Check(AccurateRip::CalculateDiscID1(burned) == 0x0011b45e &&
				AccurateRip::CalculateDiscID2(burned) == 0x00a43601 &&
				AccurateRip::CalculateCDDBID(burned) == 0xae09350c,
				"Parsed burn layout reproduces the original AccurateRip and CDDB IDs");
			for (size_t i = 0; i < album.tracks.size(); ++i) {
				if (album.tracks[i].qIndexes)
					burned.tracks[i].startLBA = album.tracks[i].qIndexes->index01LBA;
			}
			Check(AccurateRip::CalculateDiscID1(burned) == 0x0011b468 &&
				AccurateRip::CalculateDiscID2(burned) == 0x00a43636 &&
				AccurateRip::CalculateCDDBID(burned) == 0xae09350c,
				"Legacy shifted Q starts reproduce the failed lookup despite unchanged CDDB ID");
		}
	}
	std::filesystem::path abc = temp / L"abc.bin";
	{
		std::ofstream output(abc, std::ios::binary);
		output << "abc";
	}
	FileHashSet hashes;
	Check(HashFileForPreservation(abc.wstring(), hashes), "File hashing succeeds");
	Check(hashes.size == 3 && hashes.crc32 == 0x352441C2u,
		"File size and CRC32 are correct");
	Check(hashes.md5 == "900150983cd24fb0d6963f7d28e17f72" &&
		hashes.sha1 == "a9993e364706816aba3e25717850c26c9cd0d89d" &&
		hashes.sha256 == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
		"MD5/SHA-1/SHA-256 match known vectors");

	DiscInfo disc = MakeDisc();
	uint64_t signature = CalculateDiscSignature(disc);
	DiscInfo changed = disc;
	changed.tracks[0].endLBA++;
	Check(signature == CalculateDiscSignature(disc) &&
		signature != CalculateDiscSignature(changed),
		"Disc signature is stable and TOC-sensitive");
	Check(CalculateDiscSignature(disc, 0x1234) ==
		CalculateDiscSignature(disc, 0x1234) &&
		CalculateDiscSignature(disc, 0x1234) !=
		CalculateDiscSignature(disc, 0x5678),
		"Disc signature is content-fingerprint-sensitive");

	std::filesystem::path imageBase = temp / L"image";
	for (const auto* suffix : { L".bin", L".cue", L".sub",
		L"_track9_pregap.bin" }) {
		std::ofstream output(imageBase.wstring() + suffix, std::ios::binary);
		output.put('x');
	}
	auto currentArtifacts =
		CollectPreservationArtifacts(imageBase.wstring(), disc);
	Check(currentArtifacts.size() == 3 &&
		std::none_of(currentArtifacts.begin(), currentArtifacts.end(),
			[](const std::wstring& path) {
				return path.ends_with(L"_track9_pregap.bin");
			}),
		"Artifact collection excludes stale outputs from another rip layout");
	disc.includeSubchannel = false;
	currentArtifacts = CollectPreservationArtifacts(imageBase.wstring(), disc);
	Check(currentArtifacts.size() == 2,
		"Artifact collection excludes stale subchannel output when disabled");
	disc.includeSubchannel = true;

	std::wstring checkpointBase = (temp / L"resume").wstring();
	std::vector<BYTE> sector(RAW_SECTOR_SIZE, 0x5A);
	RecoveryCheckpointEntry entry;
	entry.lba = 0;
	entry.track = 1;
	entry.isAudio = true;
	entry.status = CheckpointSectorStatus::Recovered;
	entry.passesUsed = 4;
	entry.confirmedBytes = AUDIO_SECTOR_SIZE;
	entry.subchannelValid = true;
	constexpr uint64_t contentFingerprint = 0x0123456789ABCDEFull;
	{
		RecoveryCheckpoint checkpoint;
		Check(checkpoint.Open(checkpointBase, disc, 2, "Drive A", 30,
			contentFingerprint),
			"Recovery checkpoint is created");
		Check(checkpoint.WriteSector(0, sector, entry) && checkpoint.Flush(),
			"Recovery checkpoint sector is durable");
	}
	{
		RecoveryCheckpoint checkpoint;
		Check(checkpoint.Open(checkpointBase, disc, 2, "Drive B", 667,
			contentFingerprint) &&
			checkpoint.WasResumed(), "Checkpoint resumes on another drive");
		Check(checkpoint.ReferenceDriveOffset() == 30 &&
			checkpoint.ReferenceDrive() == "Drive A",
			"Original drive coordinate is preserved");
		std::vector<BYTE> loaded;
		RecoveryCheckpointEntry loadedEntry;
		Check(checkpoint.ReadSector(0, loaded, loadedEntry) &&
			loaded == sector &&
			loadedEntry.status == CheckpointSectorStatus::Recovered,
			"Checkpoint round-trip preserves bytes and status");
	}
	{
		std::fstream partial(checkpointBase + L".recovery.partial.bin",
			std::ios::binary | std::ios::in | std::ios::out);
		char byte = 0;
		partial.seekg(10);
		partial.read(&byte, 1);
		byte ^= 0x01;
		partial.seekp(10);
		partial.write(&byte, 1);
	}
	{
		RecoveryCheckpoint checkpoint;
		Check(checkpoint.Open(checkpointBase, disc, 2, "Drive B", 667,
			contentFingerprint) && checkpoint.WasResumed(),
			"Checkpoint metadata remains resumable after payload damage");
		std::vector<BYTE> loaded;
		RecoveryCheckpointEntry loadedEntry;
		Check(checkpoint.LoadedSectorCount() == 0 &&
			!checkpoint.ReadSector(0, loaded, loadedEntry),
			"Corrupt checkpoint payload is rejected instead of resumed");
	}
	Check(RemoveRecoveryCheckpointFiles(checkpointBase),
		"Recovery checkpoint sidecars are removed after finalization");

	std::wstring invalidCheckpointBase = (temp / L"invalid_resume").wstring();
	{
		std::ofstream state(invalidCheckpointBase + L".recovery.state",
			std::ios::binary);
		std::ofstream partial(invalidCheckpointBase + L".recovery.partial.bin",
			std::ios::binary);
		state << "invalid";
		partial << "partial";
	}
	{
		RecoveryCheckpoint checkpoint;
		Check(checkpoint.Open(invalidCheckpointBase, disc, 2, "Drive A", 30,
			contentFingerprint) && checkpoint.PreservedInvalidFiles(),
			"Invalid checkpoint is preserved before a new checkpoint is created");
		Check(std::filesystem::exists(
			invalidCheckpointBase + L".recovery.state.invalid") &&
			std::filesystem::exists(
				invalidCheckpointBase + L".recovery.partial.bin.invalid"),
			"Preserved invalid checkpoint sidecars remain available for diagnosis");
	}
	Check(RemoveRecoveryCheckpointFiles(invalidCheckpointBase),
		"Replacement checkpoint sidecars are removable");

	PreservationManifestContext manifest;
	manifest.workflow = "Automated test";
	manifest.artifacts.push_back(abc.wstring());
	manifest.verificationStatus = "VERIFIED WITH CAUTION";
	manifest.verificationMethod = "Physical byte comparison";
	manifest.verificationNote = "A retry was required.";
	manifest.verificationAffectedTracks = { 1, 2 };
	std::filesystem::path manifestPath = temp / L"manifest.json";
	Check(WritePreservationManifest(disc, manifest, manifestPath.wstring()),
		"Preservation manifest is generated");
	std::ifstream manifestInput(manifestPath);
	std::string manifestText((std::istreambuf_iterator<char>(manifestInput)),
		std::istreambuf_iterator<char>());
	Check(manifestText.find(hashes.sha256) != std::string::npos &&
		manifestText.find("\"workflow\": \"Automated test\"") != std::string::npos &&
		manifestText.find("\"status\": \"VERIFIED WITH CAUTION\"") != std::string::npos &&
		manifestText.find("\"affected_tracks\": [1, 2]") != std::string::npos,
		"Manifest records workflow, artifact hashes, and verification evidence");
	Check(manifestText.find("\"subchannel_warnings\": null") != std::string::npos,
		"Manifest distinguishes an absent prescan from a clean scan");
	auto warningManifest = [&](const wchar_t* name) {
		const auto path = temp / name;
		if (!WritePreservationManifest(disc, manifest, path.wstring())) return std::string{};
		std::ifstream input(path);
		return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
	};
    const CopyQRecovery::Report crcReport{100, 6, {11}, {27}};
    manifest.qRecovery = &crcReport;
    const auto crcManifest = warningManifest(L"crc.json");
    Check(crcManifest.find("\"q_crc\": {\"checked\": 100, \"invalid\": 2, \"rereads\": 6") != std::string::npos &&
        crcManifest.find("\"recovered_lbas\": [11], \"unresolved_lbas\": [27]") != std::string::npos &&
        crcManifest.find("\"status\": \"VERIFIED WITH CAUTION\"") != std::string::npos,
        "Q results are recorded separately from audio verification");
    manifest.qRecovery = nullptr;
	disc.subchannelWarnings.emplace();
	const auto clean = warningManifest(L"clean.json");
	Check(clean.find(R"("subchannel_warnings": {"advanced_recovery_tracks": [], "crc_repair_tracks": [], "toc_q_mismatch_tracks": [], "conflicting_pregap_tracks": []})") != std::string::npos,
		"Clean audio prescan writes empty warning lists");
	disc.subchannelWarnings = SubchannelWarnings{{3,5,9,10,12}, {4}, {1,3,5,7,10}, {2,9}};
	manifest.verificationStatus = "VERIFIED";
	manifest.verificationMethod = "AccurateRip";
	manifest.verificationAffectedTracks.clear();
	manifest.verificationNote.clear();
	const auto warned = warningManifest(L"warned.json");
	Check(warned.find(R"("subchannel_warnings": {"advanced_recovery_tracks": [3, 5, 9, 10, 12], "crc_repair_tracks": [4], "toc_q_mismatch_tracks": [1, 3, 5, 7, 10], "conflicting_pregap_tracks": [2, 9]})") != std::string::npos &&
		warned.find(R"("verification": {"status": "VERIFIED", "method": "AccurateRip")") != std::string::npos &&
		warned.find(R"("affected_tracks": [])") != std::string::npos &&
		warned.find(hashes.sha256) != std::string::npos,
		"Subchannel warnings coexist with a verified audio result and artifact hashes");
	PreservationManifestContext missingManifest;
	missingManifest.workflow = "Missing artifact test";
	missingManifest.artifacts.push_back((temp / L"missing.bin").wstring());
	Check(!WritePreservationManifest(disc, missingManifest,
		(temp / L"missing.manifest.json").wstring()),
		"Manifest creation fails when an expected artifact is missing");

	failures += RunCueSheetImportTests();
    failures += RunAuditRegressionTests();
    failures += RunBurnFidelityTests();
    failures += RunCopyQRecoveryTests((temp / L"q-resume").wstring());
    failures += RunWriteRetryTests(temp);
    failures += RunScanQualityTests();
    failures += RunDiscRotTests();
    failures += RunDiagnosticEvidenceTests(temp);
    failures += RunMenuDiagnosticTests(temp);
    failures += RunBalanceAssessmentTests();
    failures += RunHardwareSweepTests();
    failures += RunSpeedReportTests();
    failures += RunScanConsistencyTests();
    failures += RunScanPreparationTests();

	manifestInput.close();
	std::error_code cleanupError;
	std::filesystem::remove_all(temp, cleanupError);
	Check(!cleanupError, "Test artifacts are cleaned up");
	std::cout << "\n" << (failures == 0 ? "All tests passed.\n" : "Tests failed.\n");
	return failures == 0 ? 0 : 1;
}
