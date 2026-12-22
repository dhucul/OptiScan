// ============================================================================
// ScsiDrive.Capabilities.cpp - Capability and feature detection
// ============================================================================
#include "ScsiDrive.h"
#include "DriveCapabilityParsing.h"
#include "DriveSettingsGuard.h"
#include <vector>
#include <algorithm>
#include <cctype>

namespace {
std::string DriveField(const BYTE* source, size_t length) {
    std::string value(reinterpret_cast<const char*>(source), length);
    while (!value.empty() && (value.back() == ' ' || !value.back())) value.pop_back();
    if (std::any_of(value.begin(), value.end(), [](unsigned char c) { return c < 32 || c > 126; }))
        return {};
    return value;
}
}

bool ScsiDrive::GetDriveInfo(std::string& vendor, std::string& model) {
    DriveCapabilities caps;
    if (!ReadDriveIdentity(caps)) return false;
    vendor = caps.vendor;
    model = caps.model;
    return true;
}

bool ScsiDrive::ReadDriveIdentity(DriveCapabilities& caps) {
    BYTE cdb[6] = {0x12,0,0,0,96,0}, data[96]{};
    DWORD transferred = 0;
    if (!SendSCSIWithSense(cdb,6,data,sizeof(data),nullptr,nullptr,nullptr,true,60,&transferred)
        || transferred < 36 || transferred > sizeof(data) || data[4] < 31) return false;
    caps.vendor = DriveField(data+8,8);
    caps.model = DriveField(data+16,16);
    caps.firmware = DriveField(data+32,4);
    // Devices that omit a field may still be inspected, but cannot share a profile.
    return !caps.model.empty();
}

bool ScsiDrive::ReadDriveMetadata(DriveCapabilities& caps) {
    caps = {};
    if (MonitoredReadStopped() || !ReadDriveIdentity(caps)) return false;
    auto trimBack = [](std::string& s) {
        while (!s.empty() && (s.back() == ' ' || !s.back())) s.pop_back();
    };

	// GET CONFIGURATION RT=2 returns the requested feature descriptor at byte
	// 8 and always carries the current profile in header bytes 6-7.
	auto queryConfiguration = [&](WORD feature, std::vector<BYTE>& response) {
		static constexpr WORD ALLOCATION_LENGTH = 512;
		BYTE cdb[10] = { 0x46, 0x02,
			static_cast<BYTE>(feature >> 8), static_cast<BYTE>(feature),
			0, 0, 0,
			static_cast<BYTE>(ALLOCATION_LENGTH >> 8),
			static_cast<BYTE>(ALLOCATION_LENGTH), 0 };
		response.assign(ALLOCATION_LENGTH, 0);
		DWORD transferred = 0;
		if (MonitoredReadStopped() || !SendSCSIWithSense(cdb, 10, response.data(), ALLOCATION_LENGTH,
			nullptr,nullptr,nullptr,true,60,&transferred) || transferred < 8 || transferred > ALLOCATION_LENGTH)
			return false;
		const uint64_t declared = static_cast<uint64_t>(
			DriveCapabilityParsing::ReadBE32(response.data())) + 4;
		response.resize(static_cast<size_t>((std::min<uint64_t>)(
			declared, transferred)));
		return response.size() >= 8;
	};

	auto queryFeature = [&](WORD feature, std::vector<BYTE>& descriptor) {
		std::vector<BYTE> response;
		if (!queryConfiguration(feature, response) || response.size() < 12
			|| DriveCapabilityParsing::ReadBE16(response.data() + 8) != feature)
			return false;
		const size_t descriptorBytes = 4 + response[11];
		if (8 + descriptorBytes > response.size())
			return false;
		descriptor.assign(response.begin() + 8,
			response.begin() + 8 + descriptorBytes);
		return true;
	};

	// Feature 0000h is the authoritative, media-independent list of every
	// profile supported by the drive. It fixes false negatives for DVD+R/RW
	// and avoids inferring whole-drive capability from only the loaded medium.
	{
		std::vector<BYTE> profiles;
		if (queryConfiguration(0x0000, profiles))
			DriveCapabilityParsing::ParseProfileListResponse(
				profiles.data(), profiles.size(), caps);
	}

	// VPD page 0x80: Unit Serial Number
	BYTE vpd80Cdb[6] = { 0x12, 0x01, 0x80, 0, 64, 0 };
	std::vector<BYTE> vpd80Buffer(64, 0);
	DWORD vpdBytes = 0;
	if (MonitoredReadStopped()) return false;
	if (SendSCSIWithSense(vpd80Cdb, 6, vpd80Buffer.data(), 64, nullptr,nullptr,nullptr,true,60,&vpdBytes)
		&& vpdBytes >= 4 && vpdBytes <= vpd80Buffer.size()) {
		// Validate VPD page code to confirm drive actually supports this page
		if (vpd80Buffer[1] == 0x80) {
			const size_t len = DriveCapabilityParsing::ReadBE16(vpd80Buffer.data() + 2);
			if (len > 0 && len <= vpdBytes - 4) {
				caps.serialNumber = std::string(reinterpret_cast<char*>(&vpd80Buffer[4]), len);
				trimBack(caps.serialNumber);
			}
		}
	}

	// MMC Feature 0108h is a standard serial-number source on drives that omit
	// VPD page 80h. Prefer it over transport-specific Windows/ATA fallbacks.
	if (caps.serialNumber.empty()) {
		std::vector<BYTE> serialFeature;
		if (queryFeature(0x0108, serialFeature) && serialFeature.size() > 4) {
			caps.serialNumber.assign(
				reinterpret_cast<const char*>(serialFeature.data() + 4),
				serialFeature.size() - 4);
			trimBack(caps.serialNumber);
		}
	}

	// Fallback 1: query serial number via Windows storage descriptor
	// Many optical drives don't support VPD 0x80 but Windows can still
	// retrieve the serial through the storage stack (IDENTIFY/INQUIRY).
	if (MonitoredReadStopped()) return false;
	if (caps.serialNumber.empty() && m_handle != INVALID_HANDLE_VALUE) {
		STORAGE_PROPERTY_QUERY query = {};
		query.PropertyId = StorageDeviceProperty;
		query.QueryType = PropertyStandardQuery;

		BYTE descBuf[1024] = {};
		DWORD ret = 0;
		if (DeviceIoControl(m_handle, IOCTL_STORAGE_QUERY_PROPERTY,
			&query, sizeof(query), descBuf, sizeof(descBuf), &ret, nullptr)) {
			if (ret < offsetof(STORAGE_DEVICE_DESCRIPTOR, RawDeviceProperties))
				ret = 0;
			auto* desc = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(descBuf);
			if (ret != 0 && desc->SerialNumberOffset && desc->SerialNumberOffset < ret
				&& descBuf[desc->SerialNumberOffset]) {
				const char* serial = reinterpret_cast<const char*>(
					descBuf + desc->SerialNumberOffset);
				const size_t maxLength = ret - desc->SerialNumberOffset;
				const size_t length = strnlen_s(serial, maxLength);
				caps.serialNumber.assign(serial, length);
				trimBack(caps.serialNumber);
			}
		}
	}

	// Fallback 2: ATA IDENTIFY PACKET DEVICE (0xA1)
	// SATA/ATAPI optical drives store the serial number at words 10-19
	// (bytes 20-39) of the identify response, byte-swapped per ATA spec.
	if (MonitoredReadStopped()) return false;
	if (caps.serialNumber.empty() && m_handle != INVALID_HANDLE_VALUE) {
		struct {
			ATA_PASS_THROUGH_EX header;
			BYTE data[512];
		} ataCmd = {};

		ataCmd.header.Length = sizeof(ATA_PASS_THROUGH_EX);
		ataCmd.header.AtaFlags = ATA_FLAGS_DATA_IN | ATA_FLAGS_DRDY_REQUIRED;
		ataCmd.header.DataTransferLength = 512;
		ataCmd.header.DataBufferOffset = offsetof(decltype(ataCmd), data);
		ataCmd.header.TimeOutValue = 5;
		ataCmd.header.CurrentTaskFile[6] = 0xA1; // IDENTIFY PACKET DEVICE

		DWORD ret = 0;
		if (DeviceIoControl(m_handle, IOCTL_ATA_PASS_THROUGH,
			&ataCmd, sizeof(ataCmd), &ataCmd, sizeof(ataCmd), &ret, nullptr)
			&& ret >= ataCmd.header.DataBufferOffset + 40) {
			// Words 10-19 (bytes 20-39): serial number, byte-swapped pairs
			char serial[21] = {};
			for (int i = 0; i < 20; i += 2) {
				serial[i]     = static_cast<char>(ataCmd.data[20 + i + 1]);
				serial[i + 1] = static_cast<char>(ataCmd.data[20 + i]);
			}
			serial[20] = '\0';
			caps.serialNumber = serial;
			trimBack(caps.serialNumber);
		}
	}

	// Parse Mode Page 2A (CD/DVD Capabilities and Mechanical Status)
	std::vector<BYTE> pageData;
	if (MonitoredReadStopped()) return false;
	if (GetModePage2A(pageData))
		caps.modePageAvailable = pageData.size() >= 8 && DriveCapabilityParsing::ParseModePage2A(
			pageData.data(), pageData.size(), caps);

	// GET CONFIGURATION feature descriptors refine the legacy mode page and
	// expose fields it cannot represent (RAW mastering, CD-Text and BD).
	// Feature 0107h deliberately is not used as a BUP signal: it means Real
	// Time Streaming, not buffer-underrun protection.
	for (WORD feature : { static_cast<WORD>(0x001E), static_cast<WORD>(0x001F),
		static_cast<WORD>(0x002D), static_cast<WORD>(0x002E),
		static_cast<WORD>(0x0040), static_cast<WORD>(0x0041) }) {
		std::vector<BYTE> descriptor;
		if (queryFeature(feature, descriptor))
			DriveCapabilityParsing::ApplyFeatureDescriptor(
				descriptor.data(), descriptor.size(), feature, caps);
	}

	// ── Buffer size fallback: READ BUFFER CAPACITY (0x5C) ────────────
	// Mode Page 2A byte 12-13 is the usual source, but some drives (and some
	// USB bridge chipsets) report zero there. Ask the drive directly with
	// READ BUFFER CAPACITY(10): the 12-byte parameter data carries the total
	// buffer length in bytes at offset 4-7. Convert to KB and sanity-clamp to
	// a plausible optical-drive cache range so a garbage response can't skew
	// the accuracy grade. This is the Pioneer opcode chart's section-6 command.
	if (MonitoredReadStopped()) return false;
	if (caps.bufferSizeKB == 0) {
		BYTE rbcCdb[10] = { 0x5C, 0, 0, 0, 0, 0, 0, 0, 12, 0 };
		BYTE rbc[12] = {};
        DWORD transferred = 0;
        if (SendSCSIWithSense(rbcCdb, 10, rbc, sizeof(rbc), nullptr, nullptr, nullptr,
                true, 60, &transferred))
            caps.bufferSizeKB = DriveCapabilityParsing::ReadBufferKiB(rbc, transferred);
	}

	caps.supportsCDDAAdvertised = caps.supportsCDDA;
	caps.c2Advertised = caps.supportsC2ErrorReporting;
	return !MonitoredReadStopped();
}

namespace {
WORD UsableSpeed(WORD value) {
	return value == CD_SPEED_MAX ? 0 : value;
}
}

bool ScsiDrive::RequestInspectionSpeed(const SpeedSnapshot& saved, WORD read) {
	if (!saved.CanRestore() || !IsOpen() || OpenSession()!=saved.session) return false;
	const WORD write = saved.write ? saved.write : CD_SPEED_MAX; // read-only device
	BYTE cdb[12] = { SCSI_SET_CD_SPEED, 0, BYTE(read >> 8), BYTE(read),
		BYTE(write >> 8), BYTE(write) };
	return SendSCSI(cdb,12,nullptr,0,false);
}

bool ScsiDrive::VerifyInspectionSpeeds(const SpeedSnapshot& saved, DriveCapabilities& caps) {
	if (!saved.read && !saved.write) return true;
	if (!IsOpen() || OpenSession()!=saved.session) return false;
	auto measure = [&] {
		WORD read=0, write=0;
		if (!ReadCurrentSpeed(read,write,true) || OpenSession()!=saved.session) return false;
		caps.currentReadSpeedKB=UsableSpeed(read);
		caps.currentWriteSpeedKB=UsableSpeed(write);
		m_currentSpeed=caps.currentReadSpeedKB ? read : CD_SPEED_MAX;
		return true;
	};
	auto matches = [&] {
		return (!saved.read || caps.currentReadSpeedKB==saved.read) &&
			(!saved.write || caps.currentWriteSpeedKB==saved.write);
	};
	if (!measure()) return false;
	if (matches()) return true;
	// Restoring the write parameters page need not restore a speed changed
	// as a side effect. Only repair a mismatch on the original handle.
	return RequestInspectionSpeed(saved,saved.read) && measure() && matches();
}

ScsiDrive::SpeedSnapshot ScsiDrive::CaptureInspectionSpeeds(DriveCapabilities& caps) {
	SpeedSnapshot saved;
	saved.session = OpenSession();
	std::vector<BYTE> page;
	// A first, optional metadata request may have failed. Reconcile writer
	// evidence with the exact page supplying our snapshot before any SET.
	if (!MonitoredReadStopped() && GetModePage2A(page) && page.size()>=16) {
		DriveCapabilities fresh;
		DriveCapabilityParsing::ParseModePage2A(page.data(),page.size(),fresh);
		caps.writesCDR |= fresh.writesCDR;
		caps.writesCDRW |= fresh.writesCDRW;
		caps.writesDVD |= fresh.writesDVD;
		caps.writesDVDRAM |= fresh.writesDVDRAM;
		saved.read = static_cast<WORD>(fresh.currentReadSpeedKB);
		saved.write = static_cast<WORD>(fresh.currentWriteSpeedKB);
		saved.writer = caps.writesCDR || caps.writesCDRW || caps.writesDVD ||
			caps.writesDVDRAM || caps.writesBD || caps.supportsWriteTAO || caps.supportsWriteSAO ||
			caps.supportsWriteRAW || caps.supportsTestWrite || fresh.supportsTestWrite ||
			caps.maxWriteSpeedKB || fresh.maxWriteSpeedKB || caps.currentWriteSpeedKB ||
			!caps.supportedWriteSpeeds.empty() || !fresh.supportedWriteSpeeds.empty() ||
			!caps.modePageAvailable;
		caps.currentReadSpeedKB=saved.read;
		caps.currentWriteSpeedKB=saved.write;
		caps.missingSelectedWriteSpeed = saved.writer && !saved.write;
	}
	return saved;
}

ScsiDrive::SpeedSnapshot ScsiDrive::ReadDrivePerformance(DriveCapabilities& caps, bool probeCD) {
	// ────────────────────────────────────────────────────────────────
	// GET PERFORMANCE - query supported speeds (Type 0x03)
	// ────────────────────────────────────────────────────────────────
	// Type 03h returns 16-byte Write Speed Descriptors; bytes 12..15 carry
	// the 32-bit kB/s value. For read speeds, probe standard CD requests and
	// record the actual values the drive reports back.
	static constexpr WORD MAX_PERF_DESCRIPTORS = 128;
	static constexpr int SPEED_BUFFER_SIZE = static_cast<int>(
		DriveCapabilityParsing::GET_PERFORMANCE_HEADER_SIZE
		+ MAX_PERF_DESCRIPTORS * DriveCapabilityParsing::WRITE_SPEED_DESCRIPTOR_SIZE);

	const bool snapshot = probeCD || (caps.cdMedia && caps.mediaPresent && caps.writesCDR);
	const auto saved = snapshot ? CaptureInspectionSpeeds(caps) : SpeedSnapshot{};
	if (probeCD && saved.CanRestore() && !MonitoredReadStopped() && OpenSession()==saved.session) {
		bool changed = false;
		DriveSettingsGuard restore([&] {
			const bool accepted = RequestInspectionSpeed(saved,saved.read);
			if (!IsOpen() || OpenSession()!=saved.session) return false;
			WORD actual = 0, actualWrite = 0;
			const bool measured = ReadCurrentSpeed(actual, actualWrite, true);
			caps.currentReadSpeedKB = UsableSpeed(actual);
			caps.currentWriteSpeedKB = UsableSpeed(actualWrite);
			m_currentSpeed = caps.currentReadSpeedKB ? actual : CD_SPEED_MAX;
			return (accepted || !changed) && measured && actual == saved.read &&
				(!saved.write || actualWrite == saved.write);
		});
		const auto media = ReadMediaIdentity();
		std::vector<std::pair<WORD, WORD>> measuredRates;
		caps.speedSweepAttempted = true;
		for (int mult : {1,2,4,8,10,12,16,20,24,32,40,48,52}) {
			if (MonitoredReadStopped() || OpenSession() != saved.session) break;
			const WORD request = static_cast<WORD>(mult * CD_SPEED_1X);
			measuredRates.emplace_back(request, WORD{});
			if (!RequestInspectionSpeed(saved, request)) continue;
			changed = true;
			WORD read = 0, writing = 0;
			if (!MonitoredReadStopped() && GetActualSpeed(read, writing) && UsableSpeed(read)) {
				caps.supportedReadSpeeds.push_back(read);
				measuredRates.back().second = read;
			}
		}
		caps.speedRestoreFailed = !restore.Finish();
		if (media && !caps.speedRestoreFailed && !MonitoredReadStopped() && ReadMediaIdentity() == media)
			for (const auto& [request, actual] : measuredRates)
				RecordReadRate(*media, request, actual);
	}
	if (caps.speedRestoreFailed || MonitoredReadStopped()) return saved;

	if (caps.writesCDR || caps.writesCDRW || caps.writesDVD || caps.writesDVDRAM || caps.writesBD) {
		BYTE wperfCdb[12] = { 0xAC, 0x00, 0, 0, 0, 0, 0, 0,
			static_cast<BYTE>(MAX_PERF_DESCRIPTORS >> 8),
			static_cast<BYTE>(MAX_PERF_DESCRIPTORS), 0x03, 0 };
		std::vector<BYTE> wperfBuffer(SPEED_BUFFER_SIZE, 0);
		DWORD transferred = 0;
		if (SendSCSIWithSense(wperfCdb, 12, wperfBuffer.data(), SPEED_BUFFER_SIZE,
			nullptr,nullptr,nullptr,true,60,&transferred) && transferred <= wperfBuffer.size()) {
			DriveCapabilityParsing::ParseWriteSpeedDescriptors(
				wperfBuffer.data(), transferred, caps.supportedWriteSpeeds);
		}
	}

	// Deduplicate and sort (GET PERFORMANCE is the authoritative source)
	auto dedup = [](std::vector<int>& v) {
		std::sort(v.begin(), v.end());
		v.erase(std::unique(v.begin(), v.end()), v.end());
		};
	dedup(caps.supportedReadSpeeds);
	dedup(caps.supportedWriteSpeeds);

	if (!caps.supportedReadSpeeds.empty())
		caps.maxReadSpeedKB = (std::max)(caps.maxReadSpeedKB,
			caps.supportedReadSpeeds.back());
	if (!caps.supportedWriteSpeeds.empty())
		caps.maxWriteSpeedKB = (std::max)(caps.maxWriteSpeedKB,
			caps.supportedWriteSpeeds.back());
	return saved;
}

bool ScsiDrive::DetectCapabilities(DriveCapabilities& caps) {
	if (!ReadDriveMetadata(caps)) return false;
	DWORD ret = 0;
	const bool storageReady = m_handle != INVALID_HANDLE_VALUE
		&& DeviceIoControl(m_handle, IOCTL_STORAGE_CHECK_VERIFY,
			nullptr, 0, nullptr, 0, &ret, nullptr) != 0;
	caps.mediaPresent = caps.currentMediaProfile != 0 || storageReady;
	if (!caps.mediaPresent)
		caps.currentMediaType = "None";
	else if (caps.currentMediaType.empty() || caps.currentMediaType == "None")
		caps.currentMediaType = "Unknown";

	// Media-dependent probes are meaningful only after a CD-DA sector can be
	// read. Without suitable media, retain standards-advertised capability
	// flags instead of turning an empty tray into a false "NO" result.
	const bool mayContainCD = caps.currentMediaProfile == 0
		|| DriveCapabilityParsing::IsCDProfile(caps.currentMediaProfile);
	ReadDrivePerformance(caps, caps.supportsCDDA && caps.mediaPresent &&
		DriveCapabilityParsing::IsCDProfile(caps.currentMediaProfile));
	if (caps.speedRestoreFailed || MonitoredReadStopped()) return false;
	if (caps.mediaPresent && mayContainCD) {
		BYTE rawBuffer[AUDIO_SECTOR_SIZE] = {};
		if (ReadCdAudio(0, 1, 0x00, rawBuffer, AUDIO_SECTOR_SIZE)) {
			caps.activeCDReadProbesPerformed = true;
			caps.supportsRawRead = true;
			caps.supportsC2ErrorReporting = CheckC2Support();

			int qTrack = 0, qIndex = 0;
			caps.supportsSubchannelQ = ReadSectorQAnyType(0, qTrack, qIndex);
			caps.supportsOverreadLeadIn = TestOverread(true);
			caps.supportsOverreadLeadOut = TestOverread(false);
		}

		// READ TOC format 5 is the command-level fallback when Feature 001Eh
		// does not advertise CD-Text. Only GOOD/recovered status proves support;
		// unrelated medium errors must not be converted into a positive result.
		if (!caps.supportsCDText) {
			BYTE tocCdb[10] = { 0x43, 0, 0x05, 0, 0, 0, 0, 0, 4, 0 };
			BYTE tocBuf[4] = {};
			BYTE sk = 0, asc = 0, ascq = 0;
			DWORD actual = 0;
			if (SendSCSIWithSense(tocCdb, 10, tocBuf, sizeof(tocBuf),
				&sk, &asc, &ascq,true,60,&actual) && actual == sizeof(tocBuf))
				caps.supportsCDText = true;
		}
	}

	DriveCharacterization cachedProfile;
	if (LoadDriveCharacterizationProfile(caps.vendor, caps.model,
		caps.firmware, cachedProfile)) {
		ApplyCharacterization(cachedProfile);
	}

	return true;
}

bool ScsiDrive::IsPlextor() {
	std::string vendor, model;
	if (!GetDriveInfo(vendor, model)) return false;
	return vendor.find("PLEXTOR") != std::string::npos ||
		vendor.find("LITE-ON") != std::string::npos ||
		vendor.find("LITEON") != std::string::npos;
}

bool ScsiDrive::IsPioneer() {
	std::string vendor, model;
	if (!GetDriveInfo(vendor, model)) return false;
	return vendor.find("PIONEER") != std::string::npos;
}

bool ScsiDrive::ProbeC2Liveness() {
	constexpr int TOTAL_SAMPLES = 200;
	constexpr int ZONES = 4;
	constexpr int SAMPLES_PER_ZONE = TOTAL_SAMPLES / ZONES;
	constexpr DWORD ZONE_STARTS[] = { 0, 50000, 150000, 250000 };

	std::vector<BYTE> buffer(SECTOR_WITH_C2_SIZE);
	C2ReadOptions opts;
	opts.countBytes = false;

	ScopedDriveSpeed restoreSpeed(*this);
	SetSpeed(0);  // Max speed — best chance of seeing C2

	int totalBytesChecked = 0;
	int nonZeroBytes = 0;

	for (int z = 0; z < ZONES; z++) {
		for (int i = 0; i < SAMPLES_PER_ZONE; i++) {
			DWORD lba = ZONE_STARTS[z] + i * 37;  // stride to avoid sequential read-ahead
			int c2Errors = 0;
			BYTE c2Raw[C2_ERROR_SIZE] = {};

			if (!ReadSectorWithC2Ex(lba, buffer.data(), nullptr, c2Errors,
				c2Raw, opts)) {
				continue;  // Read failure — skip but don't abort
			}

			for (int b = 0; b < C2_POINTER_BYTES; b++) {
				totalBytesChecked++;
				if (c2Raw[b] != 0) nonZeroBytes++;
			}
		}
	}

	char dbg[128];
	snprintf(dbg, sizeof(dbg), "ProbeC2Liveness: checked %d bytes, %d non-zero\n",
		totalBytesChecked, nonZeroBytes);
	OutputDebugStringA(dbg);

	// If we checked a meaningful sample and saw at least one non-zero C2 byte,
	// the drive can report C2 errors.
	return nonZeroBytes > 0;
}
