#define NOMINMAX
#include "../OpticalDrive.h"
#include "../WriteDiscInternal.h"
#include "../Preservation.h"
#include "../CopyWorkflow.h"
#include "../ImageSource.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

// Link-time transport double. No test code opens a drive or calls DeviceIoControl.
namespace {
bool injectFailure = false, failedOnce = false, readinessTimedOut = false;
std::vector<BYTE> recorded;
std::vector<BYTE> sentCue;
std::vector<BYTE> sentText;
}

bool ReadDiagnosticLeadOut(void* buffer, DWORD* transferred);
bool ReadPlainLeadOut(const BYTE* cdb,DWORD size,BYTE* sk,BYTE* asc,DWORD* transferred);
bool ReadLeadAreaToc(const BYTE* cdb,void* buffer,DWORD size,BYTE* sk,BYTE* asc,DWORD* transferred);
bool ScsiDrive::SendSCSIWithSense(void* rawCdb, BYTE, void* buffer, DWORD bytes,
    BYTE* sk, BYTE* asc, BYTE* ascq, bool, DWORD, DWORD* transferred) {
    if (sk) *sk = 0; if (asc) *asc = 0; if (ascq) *ascq = 0;
    const auto* cdb = static_cast<const BYTE*>(rawCdb);
    if (transferred && (cdb[0] == 0x2A || cdb[0] == 0x5D || cdb[0] == 0x3B)) *transferred = bytes;
    if (cdb[0] == 0x3B && cdb[1] == 0 && cdb[2] == 8 && bytes >= 4) {
        const auto* data = static_cast<const BYTE*>(buffer);
        sentText.assign(data + 4, data + bytes); // Skip the WRITE BUFFER header.
        return true;
    }
    if (cdb[0] == 0x5D) {
        if (bytes % 8 || bytes != ((DWORD(cdb[6]) << 16) | (DWORD(cdb[7]) << 8) | cdb[8]))
            throw std::runtime_error("Invalid SEND CUE SHEET length");
        const auto* data = static_cast<const BYTE*>(buffer);
        sentCue.assign(data, data + bytes);
        return true;
    }
    if (cdb[0]==SCSI_READ_CD && m_balanceReads)
        return ReadPlainLeadOut(cdb,bytes,sk,asc,transferred);
    if (cdb[0]==0x43 && m_balanceReads)
        return ReadLeadAreaToc(cdb,buffer,bytes,sk,asc,transferred);
    if (cdb[0]==0x43 && cdb[6]==0xaa && bytes==12)
        return ReadDiagnosticLeadOut(buffer,transferred);
    if (cdb[0] == 0xac && cdb[10] == 3) return false; // No read rates advertised.
    if (cdb[0] != 0x2A) throw std::runtime_error("Unexpected command in write retry test");
    const DWORD address = (static_cast<DWORD>(cdb[2]) << 24) |
        (static_cast<DWORD>(cdb[3]) << 16) | (static_cast<DWORD>(cdb[4]) << 8) | cdb[5];
    const int32_t lba = static_cast<int32_t>(address);
    if (bytes != ((DWORD(cdb[7]) << 8) | cdb[8]) * AUDIO_SECTOR_SIZE)
        throw std::runtime_error("SAO must send exactly 2352 audio bytes per sector");
    if (lba < 0) {
        const auto* data = static_cast<const BYTE*>(buffer);
        if (std::any_of(data, data + bytes, [](BYTE b) { return b != 0; }))
            throw std::runtime_error("Non-silent initial SAO pause");
        return true;
    }
    if (injectFailure && !failedOnce) {
        failedOnce = true;
        *sk = 2; *asc = 4;
        return false;
    }
    const auto offset = static_cast<size_t>(lba) * AUDIO_SECTOR_SIZE;
    if (offset + bytes > recorded.size()) throw std::runtime_error("Write exceeded planned image");
    std::copy_n(static_cast<const BYTE*>(buffer), bytes, recorded.begin() + offset);
    return true;
}
std::string ScsiDrive::GetSenseDescription(BYTE, BYTE, BYTE) { return "injected test response"; }
bool WriteDiscInternal::WaitForDriveReady(ScsiDrive&, int seconds) {
    if (seconds == 30 && injectFailure && !readinessTimedOut) {
        readinessTimedOut = true;
        return false;
    }
    return true;
}
void WriteDiscInternal::DeinterleaveSubchannel(const BYTE*, BYTE*) {
    throw std::runtime_error("Unexpected raw subchannel path in SAO test");
}
size_t WriteDiscInternal::FindTrackForSector(
    const std::vector<OpticalDrive::TrackWriteInfo>&, DWORD, bool&) {
    throw std::runtime_error("Unexpected raw subchannel path in SAO test");
}

namespace {
DiscInfo PreparedFixture() {
    DiscInfo disc;
    disc.includeSubchannel = false;
    disc.leadOutLBA = 900;
    for (int i = 0; i < 3; ++i) {
        auto& t = disc.tracks.emplace_back();
        t.trackNumber = i + 1;
        t.startLBA = t.index01LBA = t.pregapLBA = DWORD(i * 300);
        t.endLBA = t.startLBA + 299;
        if (i) t.qIndexes = QTrackIndexes{t.startLBA, t.startLBA};
    }
    disc.rawSectors.assign(900, std::vector<BYTE>(AUDIO_SECTOR_SIZE, 0x5a));
    return disc;
}

bool TestUnresolvedCopy() {
    for (bool raw : {false, true}) {
        auto disc = PreparedFixture();
        if (!ReviewPlaybackCopy(disc, raw).unresolved.empty()) return false;
        auto unknown = disc;
        unknown.tracks[1].qIndexes.reset();
        unknown.tracks[1].pregapUnresolved = true;
        unknown.tracks[2].pregapUnresolved = true;
        const auto review = ReviewPlaybackCopy(unknown, raw);
        if (review.unresolved.find("2, 3") == std::string::npos ||
            PreparePlaybackCopy(unknown, raw) || unknown.generatedSubchannel ||
            unknown.rawSectors != disc.rawSectors) return false;
        if (!PreparePlaybackCopy(disc, raw) || disc.tracks[1].pregapLBA != 300 ||
            disc.tracks[2].pregapLBA != 600) return false;
    }
    return true;
}

bool TestEmphasisWarning() {
    auto disc = PreparedFixture();
    disc.selectedSession = 1;
    if (!ReviewPlaybackCopy(disc, false).preEmphasis.empty()) return false;
    disc.tracks[0].hasPreemphasis = true;
    disc.tracks[2].hasPreemphasis = true;
    auto& ignored = disc.tracks.emplace_back();
    ignored.trackNumber = 4;
    ignored.session = 2;
    ignored.hasPreemphasis = ignored.pregapUnresolved = true;
    auto warning = ReviewPlaybackCopy(disc, false);
    if (warning.preEmphasis.find("1, 3.") == std::string::npos ||
        warning.preEmphasis.find("Raw P-W") == std::string::npos ||
        warning.preEmphasis.find("omits the PRE flags") == std::string::npos ||
        !warning.unresolved.empty() || !ReviewPlaybackCopy(disc, true).preEmphasis.empty())
        return false;
    OpticalDrive drive;
    std::ostringstream summary;
    PrintCopyResults(summary, drive, disc, L"", CopyVerificationStatus::NotPerformed, {}, nullptr, true);
    if (summary.str().find(warning.preEmphasis) == std::string::npos) return false;
    if (!PreparePlaybackCopy(disc, true)) return false;
    for (DWORD at = 0; at < disc.leadOutLBA; ++at) {
        BurnFidelity::PW pw;
        std::copy_n(disc.rawSectors[at].data()+AUDIO_SECTOR_SIZE, pw.size(), pw.begin());
        const auto q = BurnFidelity::Extract(pw);
        if (!BurnFidelity::Valid(q) || q[0] != (at / 300 == 1 ? 0x01 : 0x11)) return false;
    }
    return true;
}

// Identical valid Q bytes may be generated or captured. Only the former
// must be excluded from archival recording, even after moving the image.
enum class SourceCase { Both, CueOnlyMarker, ManifestOnlyMarker, Legacy, Capture, Damaged };
bool TestGeneratedSource(const std::filesystem::path& temp, SourceCase which) {
    OpticalDrive drive;
    auto disc = PreparedFixture();
    disc.tracks[1].hasPreemphasis = true;
    if (!PreparePlaybackCopy(disc, true) || !disc.generatedSubchannel) return false;
    const bool cueMarker = which == SourceCase::Both || which == SourceCase::CueOnlyMarker ||
        which == SourceCase::Damaged;
    const bool manifestMarker = which == SourceCase::Both || which == SourceCase::ManifestOnlyMarker ||
        which == SourceCase::Damaged;
    const auto base = (temp / (L"source-" + std::to_wstring(int(which)))).wstring();
    const auto bin = base+L".bin", cue = base+L".cue", sub = base+L".sub";
    auto read = [](const std::wstring& file) {
        std::ifstream in{std::filesystem::path(file)};
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    disc.generatedSubchannel = cueMarker;
    if (!drive.SaveToFile(disc, base) || !BurnSource::DeclaresSub(cue, sub) ||
        (read(cue).find(GeneratedSubchannelCueMarker) != std::string::npos) != cueMarker)
        return false;
    if (which != SourceCase::CueOnlyMarker) {
        disc.generatedSubchannel = manifestMarker;
        PreservationManifestContext context;
        context.workflow = which == SourceCase::Legacy ? "Playback copy with generated P/Q" : "Full-disc copy";
        context.artifacts = CollectPreservationArtifacts(base, disc);
        const auto file = base + L".manifest.json";
        if (!WritePreservationManifest(disc, context, file) ||
            (read(file).find("\"generated_subchannel\": true") != std::string::npos) != manifestMarker)
            return false;
    }
    if (which == SourceCase::Damaged) {
        std::fstream out(std::filesystem::path(sub), std::ios::binary | std::ios::out | std::ios::in);
        out.put('\x01'); // The first program symbol in this fixture is zero.
        if (!out) return false;
    }
    std::vector<OpticalDrive::TrackWriteInfo> tracks;
    DWORD sectors = 0;
    std::string title, performer, catalog;
    if (!drive.LoadWriteSource(bin, cue, sub, tracks, sectors, title, performer, catalog, false)) return false;
    for (auto mode : {BurnMode::Playback, BurnMode::RawAsSaved, BurnMode::Archival}) {
        BurnSource source;
        auto plan = WriteDiscInternal::InspectSource(source, bin, cue, sub, mode, sectors,
            tracks, [] { return false; });
        if (which == SourceCase::Damaged) {
            if (plan.ready || plan.reason.find("manifest") == std::string::npos ||
                plan.ConfirmAsSaved([](const auto&) { return true; })) return false;
            continue;
        }
        if (source.HasGeneratedPW() != (which != SourceCase::Capture)) return false;
        const auto same = BurnFidelity::Match::Same;
        const auto result = BurnFidelity::ReadbackResult(plan, true, same, same, same, same, {same});
        if (mode == BurnMode::Archival && which != SourceCase::Capture) {
            if (plan.ready || plan.CanWriteRaw() || !plan.sub.empty() ||
                plan.reason != BurnSource::GeneratedPWWarning || result != Recording::Inconclusive) return false;
        } else if (mode == BurnMode::RawAsSaved) {
            if (plan.CanWriteRaw() || !plan.ConfirmAsSaved([](const auto&) { return true; }) ||
                !plan.CanWriteRaw() || result != Recording::Inconclusive) return false;
        } else if (!plan.ready || plan.repaired || !plan.CanWriteRaw() ||
            plan.tracks[1].control != 1 || result != Recording::Verified) return false;
    }
    return true;
}

// Place the last frame of Track 10 at an ISRC slot. An ADR 3 packet
// there hid the start of the 95-frame pause on the reported SAO disc.
bool TestPreparedBoundary() {
    DiscInfo image;
    image.includeSubchannel = false;
    image.leadOutLBA = 1700;
    image.mcn = "0075677229726";
    for (int n = 1; n <= 11; ++n) {
        auto& track = image.tracks.emplace_back();
        track.trackNumber = n;
        track.pregapLBA = track.startLBA = DWORD((n - 1) * 150);
        track.endLBA = track.startLBA + 149;
    }
    image.tracks[0].startLBA = 32;
    image.tracks[8].hasPreemphasis = true;
    image.tracks[9].isrc = "USABC2400001";
    image.tracks[9].endLBA = 1454;
    auto& t = image.tracks[10];
    t.startLBA = 1545;
    t.pregapLBA = 1455;
    t.endLBA = 1699;
    t.qIndexes = QTrackIndexes{1455,1550};
    image.rawSectors.assign(1700, std::vector<BYTE>(AUDIO_SECTOR_SIZE, 0x5a));
    if (!PreparePlaybackCopy(image, true) || t.startLBA != 1545 || t.pregapLBA != 1450 ||
        image.tracks[9].endLBA != 1449 || !image.includeSubchannel) return false;
    for (DWORD at = 0; at < image.leadOutLBA; ++at) {
        const auto& s = image.rawSectors[at];
        if (s.size() != RAW_SECTOR_SIZE || !std::all_of(s.begin(), s.begin()+AUDIO_SECTOR_SIZE,
            [](BYTE v) { return v == 0x5a; })) return false;
        BurnFidelity::PW pw;
        std::copy_n(s.data()+AUDIO_SECTOR_SIZE, pw.size(), pw.begin());
        const bool pause = at < 32 || (at >= 1450 && at < 1545);
        for (BYTE symbol : pw) if ((symbol & 0xbf) != (pause ? 0x80 : 0)) return false;
        const auto q = BurnFidelity::Extract(pw);
        if (!BurnFidelity::Valid(q)) return false;
        if (at == 1399 && PregapCrc::DecodeQMetadata(q) != image.mcn) return false;
        if (at == 1200 && q[0] != 0x11) return false;
        if (at < 1448 || at > 1547) continue;
        const DWORD elapsed = at < 1450 ? at-1350 : pause ? 1545-at : at-1545;
        if (q[0] != 1 || q[1] != (at < 1450 ? 0x10 : 0x11) || q[2] != (pause ? 0 : 1) ||
            q[3] || q[4] != elapsed/75 || q[5] != BinToBcd(BYTE(elapsed%75)) || q[6] || q[7] ||
            q[8] != BinToBcd(BYTE((at+150)/75)) || q[9] != BinToBcd(BYTE(at%75))) return false;
    }
    return true;
}

// Only Copy Disc sees the scan. The writer must use the saved layout.
bool TestPreparedCopy(const std::filesystem::path& temp) {
    OpticalDrive drive;
    DiscInfo disc;
    disc.includeSubchannel = true;
    disc.pregapMode = PregapMode::Include;
    disc.leadOutLBA = 1500;
    disc.cdText.albumTitle = "Set";
    disc.cdText.albumArtist = "Artist";
    disc.cdText.trackTitles = {"A", "B", "C"};
    disc.pregapDiagnostics = "Track 2: recovered\n";
    for (int i = 0; i < 3; ++i) {
        auto& t = disc.tracks.emplace_back();
        t.trackNumber = i + 1;
        t.startLBA = t.index01LBA = t.pregapLBA = DWORD(i * 500);
        t.endLBA = t.startLBA + 499;
    }
    disc.tracks[1].endLBA = 989;
    disc.tracks[2].pregapLBA = 990;
    disc.tracks[1].qIndexes = QTrackIndexes{500, 503}; // CUE 0, scan 3
    disc.tracks[2].qIndexes = QTrackIndexes{990, 997}; // CUE 10, scan 7
    disc.rawSectors.assign(disc.leadOutLBA, std::vector<BYTE>(RAW_SECTOR_SIZE, 0));
    // Distinct audio across the new INDEX 00 boundaries, including the pauses.
    std::vector<BYTE> expectedAudio;
    for (DWORD at = 0; at < disc.leadOutLBA; ++at) {
        const auto sample = BYTE(1 + at % 250);
        std::fill_n(disc.rawSectors[at].begin(), AUDIO_SECTOR_SIZE, sample);
        expectedAudio.insert(expectedAudio.end(), AUDIO_SECTOR_SIZE, sample);
    }
    CopyQRecovery::Report report;
    const auto running = [] { return false; };
    if (CopyQRecovery::Check(disc, report, [](const auto&, unsigned) { return std::nullopt; }, running)
        != CopyQRecovery::Status::Complete || report.unresolved.size() != disc.leadOutLBA) return false;

    const auto verify = [&](bool raw, int gap2, int gap3) {
        auto image = disc;
        if (!PreparePlaybackCopy(image, raw)) return false;
        const auto base = (temp / (raw ? L"ready-pw" : L"ready-sao")).wstring();
        const auto bin = base + L".bin", cue = base + L".cue", sub = base + L".sub";
        if (!drive.SaveToFile(image, base) || BurnSource::DeclaresSub(cue, sub) != raw ||
            std::filesystem::exists(sub) != raw) return false;
        PreservationManifestContext context;
        context.artifacts = CollectPreservationArtifacts(base, image);
        if (!WritePreservationManifest(image, context, base + L".manifest.json")) return false;
        std::vector<OpticalDrive::TrackWriteInfo> tracks;
        DWORD sectors = 0;
        std::string title, performer, catalog;
        if (!drive.LoadWriteSource(bin, cue, raw ? sub : L"", tracks, sectors, title, performer, catalog, false) ||
            sectors != 1500 || tracks.size() != 3) return false;
        BurnSource source;
        const auto plan = WriteDiscInternal::InspectSource(source, bin, cue, raw ? sub : L"",
            BurnMode::Playback, sectors, tracks, running);
        if (plan.CanWriteRaw() != raw || plan.repaired || !plan.reason.empty() ||
            !BurnFidelity::AllowSAO(plan, false, {})) return false;
        if (raw) {
            if (plan.sub.size() != sectors) return false;
            for (DWORD i = 0; i < sectors; ++i) {
                const auto& pw = plan.sub[i];
                if (!BurnFidelity::Valid(BurnFidelity::Extract(pw)) ||
                    memcmp(pw.data(), image.rawSectors[i].data()+AUDIO_SECTOR_SIZE, pw.size())) return false;
            }
        }
        WriteDiscInternal::ApplyPlaybackPregaps(plan, tracks);
        // Only original titles and performers may reach the CD-Text lead-in.
        sentText.clear();
        const auto packs = WriteDiscInternal::BuildCDTextPacks(title, performer, tracks);
        if (!WriteDiscInternal::SendCDTextToDevice(drive.GetDriveRef(), packs)) return false;
        const BYTE titles[12] = {'S','e','t',0,'A',0,'B',0,'C',0};
        const BYTE artists[12] = {'A','r','t','i','s','t',0,0,0,0};
        if (sentText.size() != 5 * 18 || sentText[0] != 0x80 || sentText[18] != 0x81 ||
            memcmp(sentText.data() + 4, titles, 12) || memcmp(sentText.data() + 22, artists, 12) ||
            sentText[36] != 0x8f || sentText[54] != 0x8f || sentText[72] != 0x8f) return false;
        sentCue.clear();
        if (!WriteDiscInternal::BuildAndSendCueSheet(drive.GetDriveRef(), tracks, sectors, 0, false, true))
            return false;
        recorded.assign(expectedAudio.size(), 0);
        if (!drive.WriteAudioSectors(bin, sub, tracks, sectors, false, false, 0, catalog) ||
            recorded != expectedAudio) return false;
        // Decode the actual MMC entries. A missing INDEX 00 means zero gap.
        int edges[4] = {-1, -1, -1, -1}, starts[4] = {-1, -1, -1, -1};
        for (size_t off = 0; off < sentCue.size(); off += 8) {
            const auto* entry = sentCue.data() + off;
            const BYTE track = entry[1];
            if (entry[0] != 0x01 || entry[4] != 0 || entry[2] > 1 ||
                entry[3] != (track == 0 || track == 0xaa ? 1 : 0)) return false;
            if (track != 2 && track != 3) continue;
            const int lba = (entry[5] * 60 + entry[6]) * 75 + entry[7] - 150;
            if (entry[2] == 0) edges[track] = lba;
            if (entry[2] == 1) starts[track] = lba;
        }
        std::cout << (raw ? "Playback" : "SAO") << " from 0/1500 valid source Q packets";
        for (int n : {2, 3}) {
            const int gap = edges[n] < 0 ? 0 : starts[n] - edges[n];
            std::cout << " | T" << n << " start " << starts[n] << " gap " << gap;
        }
        std::cout << '\n';
        return starts[2] == 500 && starts[3] == 1000 &&
            edges[2] == (gap2 ? 500 - gap2 : -1) && edges[3] == (gap3 ? 1000 - gap3 : -1) &&
            tracks[0].endLBA == DWORD(499 - gap2) && tracks[1].endLBA == DWORD(999 - gap3) &&
            plan.Expected(plan.tracks[1], false).edge == DWORD(500 - gap2) &&
            plan.Expected(plan.tracks[2], false).edge == DWORD(1000 - gap3);
    };
    if (!verify(false, 3, 7) || !verify(true, 3, 7)) return false;
    disc.tracks[1].qIndexes = QTrackIndexes{500, 505};
    disc.tracks[2].qIndexes = QTrackIndexes{990, 999};
    if (!verify(true, 5, 9)) return false;
    // Identical audio and unreadable Q. An explicit zero removes INDEX 00,
    // including when the CUE itself contains a ten-frame pause.
    disc.tracks[1].qIndexes = QTrackIndexes{500, 500};
    disc.tracks[2].qIndexes = QTrackIndexes{1000, 1000};
    if (!verify(true, 0, 0) || !verify(false, 0, 0)) return false;
    disc.tracks[1].qIndexes.reset();
    disc.tracks[2].qIndexes.reset();
    if (!verify(false, 0, 10)) return false;
    disc.tracks[1].qIndexes = QTrackIndexes{505, 500};
    return !PreparePlaybackCopy(disc, true);
}
}

int RunWriteRetryTests(const std::filesystem::path& temp) {
    int failures = 0;
    auto check = [&](bool value, const char* name) {
        std::cout << (value ? "[PASS] " : "[FAIL] ") << name << "\n";
        if (!value) ++failures;
    };
    check(TestUnresolvedCopy(), "Option 4 lists unresolved tracks and refuses to turn unknowns into confirmed zero gaps");
    check(TestEmphasisWarning(), "Option 4 warns only for SAO in the selected session and preserves PRE in generated P/Q");
    check(TestGeneratedSource(temp, SourceCase::Both), "Generated P/Q cannot certify archival recording even on matching readback");
    check(TestGeneratedSource(temp, SourceCase::CueOnlyMarker), "CUE identifies generated P/Q without the manifest");
    check(TestGeneratedSource(temp, SourceCase::ManifestOnlyMarker), "Manifest independently identifies generated P/Q");
    check(TestGeneratedSource(temp, SourceCase::Legacy), "Earlier option 4 workflow protects existing generated images");
    check(TestGeneratedSource(temp, SourceCase::Capture), "Ordinary captured SUB retains all three write options");
    check(TestGeneratedSource(temp, SourceCase::Damaged), "Generated P/Q still requires an intact manifest association");
    check(TestPreparedBoundary(),
        "Generated Q keeps the last Track 10 position at an ISRC slot and all 95 Track 11 countdown frames");
    check(TestPreparedCopy(temp),
        "Copy Disc prepares scanned gaps with unreadable Q, unchanged audio and no recovery labels in CD-Text");
    const auto image = std::filesystem::temp_directory_path() /
        (L"OptiScanRetry-" + std::to_wstring(GetCurrentProcessId()) + L".bin");
    constexpr DWORD sectors = 60;
    std::vector<BYTE> expected(static_cast<size_t>(sectors) * AUDIO_SECTOR_SIZE);
    for (DWORD sector = 0; sector < sectors; ++sector)
        std::fill_n(expected.begin() + static_cast<size_t>(sector) * AUDIO_SECTOR_SIZE,
            AUDIO_SECTOR_SIZE, static_cast<BYTE>(sector + 1));
    { std::ofstream out(image, std::ios::binary);
      out.write(reinterpret_cast<const char*>(expected.data()), expected.size()); }
    OpticalDrive drive;
    OpticalDrive::TrackWriteInfo track{};
    track.trackNumber = 1; track.isAudio = true; track.endLBA = sectors - 1;
    for (bool fault : {false, true}) {
        injectFailure = fault; failedOnce = false; readinessTimedOut = false;
        recorded.assign(expected.size(), 0);
        check(drive.WriteAudioSectors(image.wstring(), L"", {track}, sectors, false, false, 0, ""),
            fault ? "Actual SAO write engine completes after WRITE failure and readiness timeout"
                  : "Actual SAO write engine completes the normal sequence");
        check(recorded == expected,
            fault ? "Retried SAO image is byte-identical with no skipped or shifted source sectors"
                  : "Normal SAO image preserves source bytes");
        if (fault) check(failedOnce && readinessTimedOut,
            "Regression exercised the exact not-ready timeout branch from the audit");
    }
    std::filesystem::remove(image);
    return failures;
}
