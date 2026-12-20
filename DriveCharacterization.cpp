// ============================================================================
// DriveCharacterization.cpp - Active drive probes and persistent profiles
// ============================================================================
#define NOMINMAX
#include "DriveProfileLock.h"
#include "ScsiDrive.h"
#include <windows.h>
#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace {

bool CacheIdentity(const DriveCharacterization& p) {
    auto valid = [](const std::string& s, size_t n) {
        return !s.empty() && s.size() <= n &&
            std::all_of(s.begin(),s.end(),[](unsigned char c){ return c >= 32 && c <= 126; });
    };
    return valid(p.vendor,8) && valid(p.model,16) && valid(p.firmware,4);
}

bool SameDrive(const DriveCharacterization& a, const DriveCharacterization& b) {
    return a.vendor == b.vendor && a.model == b.model && a.firmware == b.firmware;
}

// v1 did not check transfer lengths and had a single ordering for both
// formats. Preserve those records on disk but never use them for decoding.
bool ParseProfile(const std::string& line, DriveCharacterization& p) {
    std::istringstream row(line);
    std::string version;
    int compact = 0, extended = 0;
    if (!(row >> version >> std::quoted(p.vendor) >> std::quoted(p.model)
        >> std::quoted(p.firmware) >> compact >> extended >> p.readCdAudio >> p.readCdda
        >> p.stableRepeatedReads >> p.seekAttempted >> p.matchingSeekReread
        >> p.leadInReadableSectors >> p.leadOutReadableSectors) || version != "v2" ||
        !CacheIdentity(p) || compact < 0 || compact > 2 || extended < 0 || extended > 2 ||
        (!p.readCdAudio && !p.readCdda) || (p.matchingSeekReread && !p.seekAttempted) ||
        p.leadInReadableSectors < -1 || p.leadInReadableSectors > 150 ||
        p.leadOutReadableSectors < -1 || p.leadOutReadableSectors > 75) return false;
    row >> std::ws;
    if (!row.eof()) return false;
    p.compactLayout = static_cast<RawSectorLayout>(compact);
    p.rawSectorLayout = static_cast<RawSectorLayout>(extended);
    p.performed = p.loadedFromCache = p.profileSaved = true;
    return true;
}

bool PositionQ(const BYTE* q, DWORD at) {
    if ((q[0] & 0x4f) != 1 || !q[1] || q[6]) return false;
    for (int i : {1,2,3,4,5,7,8,9})
        if ((q[i] >> 4) > 9 || (q[i] & 15) > 9) return false;
    if (q[4] >= 0x60 || q[5] >= 0x75 || q[8] >= 0x60 || q[9] >= 0x75) return false;
    const DWORD absolute = (BcdToBin(q[7]) * 60 + BcdToBin(q[8])) * 75 + BcdToBin(q[9]);
    const uint16_t crc = SubchannelCRC16(q,10);
    const uint16_t stored = static_cast<uint16_t>((q[10] << 8) | q[11]);
    return absolute == at + 150 && (crc == stored || (crc ^ 0xffff) == stored);
}

bool RawQValid(const BYTE* raw, DWORD at) {
    BYTE q[12]{};
    for (int bit = 0; bit < 96; ++bit)
        if (raw[bit] & 0x40) q[bit/8] |= BYTE(0x80 >> (bit%8));
    return PositionQ(q,at);
}

void SetAddress(BYTE* cdb, DWORD at) {
    for (int i=0; i<4; ++i) cdb[5-i] = BYTE(at >> (i*8));
}

} // namespace

std::wstring GetDriveCharacterizationProfilePath() {
	wchar_t localAppData[MAX_PATH] = {};
	DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
	std::filesystem::path folder;
	if (length > 0 && length < MAX_PATH)
		folder = std::filesystem::path(localAppData) / L"OptiScan";
	else
		folder = std::filesystem::temp_directory_path() / L"OptiScan";
	std::error_code error;
	std::filesystem::create_directories(folder, error);
	return (folder / L"drive_profiles.tsv").wstring();
}

bool LoadDriveCharacterizationProfile(const std::string& vendor,
    const std::string& model, const std::string& firmware, DriveCharacterization& profile) {
    std::ifstream input{std::filesystem::path(GetDriveCharacterizationProfilePath())};
    std::string line;
    while (std::getline(input,line)) {
        DriveCharacterization p;
        if (ParseProfile(line,p) && p.vendor == vendor && p.model == model && p.firmware == firmware) {
            profile = std::move(p);
            return true;
        }
    }
    return false;
}

bool SaveDriveCharacterizationProfile(const DriveCharacterization& profile,
    const std::function<bool()>& current) {
    if (!profile.performed || !CacheIdentity(profile) || !current()) return false;
    DriveProfileLock lock;
    if (!lock.Acquired() || !current()) return false;

    const std::filesystem::path target(GetDriveCharacterizationProfilePath());
    std::error_code error;
    const bool existing = std::filesystem::exists(target,error);
    if (error || (existing && !std::filesystem::is_regular_file(target,error))) return false;
    std::ifstream input(target);
    if (!input && existing) return false;
    DriveCharacterization merged = profile;
    std::vector<std::string> rows;
    std::string line;
    while (std::getline(input,line)) {
        DriveCharacterization p;
        if (ParseProfile(line,p) && SameDrive(p,profile)) {
            if (merged.rawSectorLayout == RawSectorLayout::Unknown) merged.rawSectorLayout = p.rawSectorLayout;
            if (merged.compactLayout == RawSectorLayout::Unknown) merged.compactLayout = p.compactLayout;
        } else if (!line.empty()) rows.push_back(line);
    }
    if (existing && (input.bad() || !input.eof())) return false;
    input.close();

    auto temporary = target;
    temporary += L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64()) + L".tmp";
    std::ofstream out(temporary,std::ios::trunc);
    if (!out) return false;
    for (const auto& row : rows) out << row << '\n';
    out << "v2\t" << std::quoted(merged.vendor) << '\t' << std::quoted(merged.model) << '\t'
        << std::quoted(merged.firmware) << '\t' << int(merged.compactLayout) << '\t'
        << int(merged.rawSectorLayout) << '\t' << merged.readCdAudio << '\t' << merged.readCdda << '\t'
        << merged.stableRepeatedReads << '\t' << merged.seekAttempted << '\t' << merged.matchingSeekReread
        << '\t' << merged.leadInReadableSectors << '\t' << merged.leadOutReadableSectors << '\n';
    out.close();
    if (out.good() && current() && MoveFileExW(temporary.c_str(),target.c_str(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    std::filesystem::remove(temporary,error);
    return false;
}

void ScsiDrive::ApplyCharacterization(const DriveCharacterization& profile) {
    if (profile.rawSectorLayout != RawSectorLayout::Unknown) m_rawSectorLayout = profile.rawSectorLayout;
    if (profile.compactLayout != RawSectorLayout::Unknown) m_compactLayout = profile.compactLayout;
}

void ScsiDrive::LoadCachedCharacterization() {
    DriveCapabilities caps;
    DriveCharacterization p;
    if (ReadDriveIdentity(caps) && LoadDriveCharacterizationProfile(caps.vendor,caps.model,caps.firmware,p))
        ApplyCharacterization(p);
}

bool ScsiDrive::Characterize(const std::vector<std::pair<DWORD,DWORD>>& audio, DWORD leadOut,
    const DriveCapabilities& caps, DriveCharacterization& result,
    const std::function<bool()>& current) {
    result = {};
    result.vendor = caps.vendor;
    result.model = caps.model;
    result.firmware = caps.firmware;
    if (audio.empty() || !current()) return false;

    // Use different positions so a bad opening sector or an MCN/ISRC frame
    // cannot determine a drive's capabilities. Never sample data or pregaps.
    std::vector<DWORD> sites;
    for (auto [first,last] : audio) {
        if (last < first || last >= 449850) return false;
        for (DWORD at : {first, (std::min)(first+1,last), first+(last-first)/2, last})
            if (std::find(sites.begin(),sites.end(),at) == sites.end()) sites.push_back(at);
        if (sites.size() >= 8) break;
    }
    auto exact = [&](BYTE* cdb, BYTE* data, DWORD bytes) {
        DWORD transferred = 0;
        BYTE key=0, asc=0, ascq=0;
        if (!current()) return false;
        const bool ok = SendSCSIWithSense(cdb,12,data,bytes,&key,&asc,&ascq,true,5,&transferred);
        if (!ok && m_balanceReads && BalanceProbeEvidence::MediaInvalidated(key,asc))
            m_balanceReads->mediumChanged = true;
        return ok && transferred == bytes && current();
    };

    DWORD origin = sites.front();
    std::array<BYTE,AUDIO_SECTOR_SIZE> first{}, second{};
    for (DWORD at : sites) {
        if (!current()) return false;
        if (ReadSectorAudioOnly(at,first.data())) {
            origin = at;
            result.readCdAudio = true;
            break;
        }
    }
    if (result.readCdAudio) {
        if (!current()) return false;
        result.repeatFailed = !ReadSectorAudioOnly(origin,second.data());
        result.stableRepeatedReads = !result.repeatFailed && first == second;
        const DWORD seekTarget = audio.back().second == origin ? audio.front().first : audio.back().second;
        if (seekTarget != origin && current() && SeekToLBA(seekTarget) && current()) {
            result.seekAttempted = true;
            result.matchingSeekReread = ReadSectorAudioOnly(origin,second.data()) && first == second;
        }
    }
    for (DWORD at : sites) {
        if (!current()) return false;
        if (!result.readCdda) {
            BYTE cdb[12]{0xd8};
            SetAddress(cdb,at);
            cdb[9] = 1;
            cdb[10] = 2;
            BYTE data[RAW_SECTOR_SIZE]{};
            result.readCdda = exact(cdb,data,sizeof(data)) && RawQValid(data+AUDIO_SECTOR_SIZE,at);
        }
        if (!result.readCdAudio) {
            if (result.readCdda) break;
            continue;
        }
        if (!result.beRaw && current()) {
            BYTE raw[SUBCHANNEL_SIZE]{};
            result.beRaw = ReadSector(at,second.data(),raw) && RawQValid(raw,at);
        }
        if (!result.formattedQ) {
            BYTE cdb[12]{SCSI_READ_CD}, q[16]{};
            SetAddress(cdb,at);
            cdb[8] = 1;
            cdb[10] = 2;
            result.formattedQ = exact(cdb,q,sizeof(q)) && PositionQ(q,at);
        }
        if (result.formattedQ && result.beRaw && result.readCdda) break;
    }
    if (!current() || (!result.readCdAudio && !result.readCdda)) return false;
    result.rawSubchannelFunctional = result.beRaw || result.readCdda;

    // Match the scanner's negotiation and distinguish a working C2 command
    // from the optional combination of C2 and raw subchannel in one packet.
    for (DWORD at : sites) {
        if (!current()) return false;
        BalanceProbeEvidence evidence;
        result.c2Tested = true;
        const bool accepted = CheckBalanceC2Support(at,&evidence);
        if (!current() || evidence.mediumChanged) return false;
        result.c2Inconclusive |= !evidence.faults.empty() || evidence.mediumErrors != 0;
        if (accepted && ActiveC2Mode()!=C2Mode::NotSupported) {
            result.c2Mode = ActiveC2Mode();
            result.c2Functional = true;
            result.c2Activity = evidence.pointers > 0;
            result.c2Inconclusive = evidence.mmc.Mismatch();
            break;
        }
    }
    // The ripper prefers 296 bytes, while the scanner tries 294 first.
    // Confirm the other form independently without changing the active mode.
    auto probeLayout = [&](bool compact) -> bool {
        const DWORD bytes = compact ? C2_POINTER_BYTES : C2_ERROR_SIZE;
        auto observe = [&](const BYTE* field, bool& active, bool& inconsistent) {
            MmcC2Summary summary;
            const BYTE* bitmap = BalanceMmcBitmap(field,!compact,summary);
            active |= CountC2Pointers(bitmap) != 0;
            inconsistent |= summary.Mismatch();
        };
        if (compact != (result.c2Mode == C2Mode::ErrorBlock)) {
            BYTE cdb[12]{SCSI_READ_CD,m_cddaSectorType};
            SetAddress(cdb,origin);
            cdb[8] = 1;
            cdb[9] = BYTE(m_cddaMainChannelFlags | (compact ? 2 : 4));
            BYTE packet[SECTOR_WITH_C2_SIZE]{};
            if (!exact(cdb,packet,AUDIO_SECTOR_SIZE+bytes)) return current();
            observe(packet+AUDIO_SECTOR_SIZE,result.c2Activity,result.c2Inconclusive);
        }
        RawSectorLayout candidate = RawSectorLayout::Unknown;
        // Only commit combined evidence after the order has been corroborated.
        bool active = false, inconsistent = false;
        int matches = 0;
        for (DWORD at : sites) {
            if (!current()) return false;
            BYTE cdb[12]{SCSI_READ_CD,m_cddaSectorType};
            SetAddress(cdb,at);
            cdb[8] = 1;
            cdb[9] = BYTE(m_cddaMainChannelFlags | (compact ? 2 : 4));
            cdb[10] = 1;
            BYTE packet[FULL_SECTOR_WITH_C2]{};
            if (!exact(cdb,packet,AUDIO_SECTOR_SIZE+bytes+SUBCHANNEL_SIZE)) continue;
            const BYTE* tail = packet+AUDIO_SECTOR_SIZE;
            const bool before = RawQValid(tail,at);
            const bool after = RawQValid(tail+bytes,at);
            if (!before && !after) continue;
            const auto order = before ? RawSectorLayout::DataSubC2 : RawSectorLayout::DataC2Sub;
            if ((before && after) || (matches && order != candidate)) { matches = 0; break; }
            observe(tail+(before ? SUBCHANNEL_SIZE : 0),active,inconsistent);
            candidate = order;
            ++matches;
        }
        if (matches >= 2) {
            (compact ? result.compactLayout : result.rawSectorLayout) = candidate;
            result.c2Activity |= active;
            result.c2Inconclusive |= inconsistent;
            result.rawSubchannelFunctional = true;
        }
        return current();
    };
    if (result.c2Mode == C2Mode::ErrorPointers || result.c2Mode == C2Mode::ErrorBlock) {
        const bool compact = result.c2Mode == C2Mode::ErrorBlock;
        if (!probeLayout(compact) || !probeLayout(!compact)) return false;
    }

    // Count contiguous full transfers with the same read form as program
    // audio. A transient or short first read leaves the depth unknown.
    auto depth = [&](bool leadIn) {
        int count = 0;
        while (count < (leadIn ? 150 : 75)) {
            if (!current()) return -1;
            const DWORD at = leadIn ? DWORD(-1-count) : leadOut+count;
            C2ReadTrace trace;
            if (!ReadSectorAudioOnly(at,second.data(),&trace)) {
                if (!count && (!trace.attempts || trace.commands[0].key != 5)) return -1;
                break;
            }
            ++count;
        }
        return count;
    };
    if (result.readCdAudio) {
        if (audio.front().first == 0) result.leadInReadableSectors = depth(true);
        if (leadOut && leadOut <= 450000 && current())
            result.leadOutReadableSectors = depth(false);
    }
    result.performed = current();
    return result.performed;
}
