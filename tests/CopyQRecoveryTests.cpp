#define NOMINMAX
#include "../CopyQRecovery.h"
#include "../RecoveryCheckpoint.h"
#include "../BurnFidelity.h"
#include <algorithm>
#include <iostream>
#include <sstream>

namespace {
using PregapCrc::Packet;

Packet Position(DWORD lba, BYTE control = 0) {
    Packet q{};
    const DWORD at = lba + 150;
    BuildPositionQ(q.data(), control, 4, 1, 1, 19, 69,
        BYTE(at / 4500), BYTE(at / 75 % 60), BYTE(at % 75));
    return q;
}

std::vector<BYTE> Sector(const Packet& q) {
    std::vector<BYTE> sector(RAW_SECTOR_SIZE, 0xa5);
    BurnFidelity::PW sub{};
    for (size_t i = 0; i < sub.size(); ++i) sub[i] = BYTE(37 * i);
    BurnFidelity::Overlay(sub, q);
    std::copy(sub.begin(), sub.end(), sector.begin() + AUDIO_SECTOR_SIZE);
    return sector;
}

DiscInfo Capture(DWORD lba, const Packet& q) {
    DiscInfo disc;
    disc.includeSubchannel = true;
    auto& track = disc.tracks.emplace_back();
    track.startLBA = track.pregapLBA = track.endLBA = lba;
    disc.rawSectors.push_back(Sector(q));
    return disc;
}
}

int RunCopyQRecoveryTests(const std::wstring& checkpointPath) {
    using namespace CopyQRecovery;
    int failures = 0;
    auto test = [&](bool ok, const char* what) {
        std::cout << (ok ? "[PASS] " : "[FAIL] ") << what << '\n';
        if (!ok) ++failures;
    };
    auto summary = [](const Report& report) {
        std::ostringstream out;
        report.PrintSummary(out);
        return out.str();
    };
    test(summary({}).find("skipped") != std::string::npos,
        "The copy summary distinguishes omitted subchannels from a clean Q scan");
    test(summary({30,0,{},{}}).starts_with("[OK] Q-channel integrity | CRC | 30 checked | 0 errors found") &&
        summary({30,4,{6,9},{}}).find("2 errors found | 2 recovered | 0 unresolved | 4 rereads") != std::string::npos,
        "The final Q summary distinguishes clean and fully recovered copies");
    const auto partial = summary({100,10,{9},{11,27}});
    test(partial.starts_with("[WARN]") && partial.find("3 errors found | 1 recovered | 2 unresolved") != std::string::npos &&
        partial.find("Unresolved LBAs: 11, 27\n") != std::string::npos,
        "The final Q warning includes error counts and unresolved physical LBAs");
    const auto many = summary({100,56,{}, {0,1,2,3,4,5,6,7,8,9,10,11,12,13}});
    test(many.find("10, 11 and 2 more") != std::string::npos && many.find("preservation manifest") != std::string::npos,
        "Long Q error lists point to the complete manifest without flooding the summary");

    const auto running = [] { return false; };
    constexpr DWORD lba = 52834;
    const auto clean = Position(lba);
    auto corrupt = clean;
    corrupt[9] ^= 8;
    corrupt[11] ^= 16;
    Report report;
    auto disc = Capture(lba, clean);
    unsigned calls = 0;
    auto good = [&](const Target&, unsigned) { ++calls; return clean; };
    test(Check(disc, report, good, running) == Status::Complete &&
        report.checked == 1 && !calls && disc.rawSectors.front() == Sector(clean),
        "Q verification leaves a clean sector untouched without rereads");
    disc.includeSubchannel = false;
    disc.rawSectors.front().resize(AUDIO_SECTOR_SIZE);
    test(Check(disc, report, good, running) == Status::Complete && !calls && !report.checked,
        "Audio-only copies skip Q checks and clear old results");

    disc = Capture(lba, corrupt);
    test(Check(disc, report, good, running) == Status::Complete && calls == 2 &&
        report.reads == 2 && report.recovered == std::vector<DWORD>{lba} && report.unresolved.empty() &&
        disc.rawSectors.front() == Sector(clean),
        "Two CRC-valid rereads repair multi-bit Q damage at LBA 52834 without changing PCM, P or R-W");

    {
        auto image = Capture(lba, corrupt);
        image.tracks.front().trackNumber = 4;
        image.tracks.front().endLBA = lba + 1;
        image.leadOutLBA = lba + 2;
        image.rawSectors.push_back(Sector(corrupt));
        RecoveryCheckpoint checkpoint;
        auto open = [&](const char* drive, int offset) {
            return checkpoint.Open(checkpointPath, image, 2, drive, offset, 123456);
        };
        auto write = [&](size_t index) {
            RecoveryCheckpointEntry entry;
            entry.track = 4;
            entry.lba = lba + DWORD(index);
            entry.status = CheckpointSectorStatus::Recovered;
            entry.passesUsed = 5;
            entry.confirmedBytes = AUDIO_SECTOR_SIZE;
            entry.subchannelValid = true;
            return checkpoint.WriteSector(index, image.rawSectors[index], entry);
        };
        auto load = [&](size_t index) {
            RecoveryCheckpointEntry entry;
            return checkpoint.ReadSector(index, image.rawSectors[index], entry) &&
                entry.lba == lba + index && entry.track == 4 && entry.subchannelValid &&
                entry.status == CheckpointSectorStatus::Recovered && entry.passesUsed == 5 &&
                entry.confirmedBytes == AUDIO_SECTOR_SIZE;
        };
        auto repair = [&](DWORD readable) {
            return Check(image, report, [&](const Target& target, unsigned) {
                return target.lba == readable ? Position(readable) : corrupt;
            }, running, &checkpoint);
        };
        test(open("A",30) && write(0) && write(1) && checkpoint.Flush() &&
            repair(lba) == Status::Complete && report.recovered == std::vector<DWORD>{lba} &&
            report.unresolved == std::vector<DWORD>{lba+1},
            "First recovery pass saves the confirmed Q repair while its neighbor remains unreadable");
        checkpoint.Close();
        image.rawSectors.assign(2,Sector(corrupt));
        test(open("B",667) && checkpoint.WasResumed() && checkpoint.ReferenceDriveOffset() == 30 &&
            load(0) && load(1) && image.rawSectors[0] == Sector(clean) &&
            image.rawSectors[1] == Sector(corrupt) && repair(lba+1) == Status::Complete &&
            report.reads == 2 && report.recovered == std::vector<DWORD>{lba+1} && report.unresolved.empty(),
            "Resuming on another drive preserves Q, audio coordinates and status and reads only the remaining error");
        checkpoint.Close();
        image.rawSectors.assign(2,Sector(corrupt));
        test(open("B",667) && checkpoint.WasResumed() && load(0) && load(1) &&
            image.rawSectors[0] == Sector(clean) && image.rawSectors[1] == Sector(Position(lba+1)),
            "Both repairs survive reopening the checkpoint");
        image.rawSectors[0] = Sector(corrupt);
        test(repair(lba) == Status::CheckpointError && report.recovered.empty() &&
            image.rawSectors[0] == Sector(corrupt) && load(0) && image.rawSectors[0] == Sector(clean),
            "A divergent checkpoint fails without publishing a repair or overwriting the saved sector");
        test(checkpoint.RemoveFiles(), "Q resume checkpoint can be removed after recovery");

        image.rawSectors.assign(2,Sector(corrupt));
        bool cancel = false;
        const bool ready = open("A",30) && write(0) && write(1) && checkpoint.Flush();
        const auto interrupted = Check(image,report,[&](const Target& t, unsigned pass) {
            cancel = pass == 1 && t.lba == lba+1;
            return Position(t.lba);
        },[&] { return cancel; },&checkpoint);
        checkpoint.Close();
        image.rawSectors.assign(2,Sector(corrupt));
        test(ready && interrupted == Status::Cancelled && open("A",30) && checkpoint.WasResumed() &&
            load(0) && load(1) && image.rawSectors[0] == Sector(clean) &&
            image.rawSectors[1] == Sector(corrupt),
            "Cancellation keeps finished Q repairs without publishing an interrupted vote");
        checkpoint.Close();

        auto saved = Sector(clean);
        auto fresh = Sector(corrupt);
        auto expected = saved;
        for (size_t i=AUDIO_SECTOR_SIZE; i<saved.size(); ++i) {
            fresh[i] ^= 0xbf;
            expected[i] ^= 0xbf;
        }
        MergeSubchannel(lba, saved.data()+AUDIO_SECTOR_SIZE, fresh.data()+AUDIO_SECTOR_SIZE);
        test(saved == expected, "A partial-sector rescue refreshes P and R-W without regressing a confirmed Q");
    }

    const auto alternate = Position(lba, 1);
    auto sequence = [&](std::array<std::optional<Packet>, 4> votes) {
        disc = Capture(lba, corrupt);
        return Check(disc, report, [&](const Target&, unsigned pass) { return votes.at(pass); },
            running) == Status::Complete;
    };
    test(sequence({clean, alternate, std::nullopt, corrupt}) && report.reads == 4 &&
        report.unresolved == std::vector<DWORD>{lba} && disc.rawSectors.front() == Sector(corrupt),
        "Different control flags, I/O failure and a bad CRC never form a pair");
    test(sequence({std::nullopt, corrupt, clean, clean}) && report.reads == 4 &&
        disc.rawSectors.front() == Sector(clean), "A late valid pair succeeds on the final slower pass");
    test(sequence({corrupt, corrupt, clean, std::nullopt}) && report.recovered.empty() &&
        disc.rawSectors.front() == Sector(corrupt), "One good reread cannot authorize Q replacement");
    const auto displaced = Position(lba + 1);
    test(sequence({displaced, displaced, displaced, displaced}) && report.unresolved.size() == 1 &&
        disc.rawSectors.front() == Sector(corrupt), "Matching Q from a neighboring LBA cannot repair the target");
    std::ostringstream log;
    report.Write(log);
    test(log.str().find("4 rereads") != std::string::npos &&
        log.str().find("unresolved LBA 52834") != std::string::npos,
        "Q report includes unresolved disc addresses and retry count");

    for (bool isrc : {false, true}) {
        Packet id{};
        if (isrc) EncodeISRC(id.data(), "USABC2600001", BYTE(lba % 75));
        else EncodeMCN(id.data(), "0075677229726", BYTE(lba % 75));
        auto wrong = id;
        wrong[9] = BinToBcd(BYTE((lba + 1) % 75));
        SubchannelFillCRC(wrong.data());
        test(sequence({wrong, wrong, id, id}) && report.reads == 4 &&
            disc.rawSectors.front() == Sector(id), "Catalog and ISRC recovery checks the absolute frame");
    }
    auto invalid = clean;
    invalid[5] = 0x79;
    SubchannelFillCRC(invalid.data());
    test(sequence({invalid, invalid, Packet{}, Packet{}}) && report.recovered.empty() &&
        report.unresolved.size() == 1, "Invalid BCD and all-zero subchannels cannot vote");
    test(RetrySpeed(CD_SPEED_MAX, 0) == 8 && RetrySpeed(CD_SPEED_MAX, 1) == 4 &&
        RetrySpeed(CD_SPEED_MAX, 2) == 2 && RetrySpeed(CD_SPEED_MAX, 3) == 1 &&
        RetrySpeed(2 * CD_SPEED_1X, 0) == 2, "Q recovery requests lower speeds and respects a slower initial setting");

    test(RetrySpeed(CD_SPEED_MAX,0,2)==2 && RetrySpeed(CD_SPEED_MAX,1,2)==2 &&
        RetrySpeed(CD_SPEED_MAX,2,2)==2 && RetrySpeed(CD_SPEED_MAX,3,2)==1 &&
        RetrySpeed(CD_SPEED_1X,0,4)==1 && RetrySpeed(CD_SPEED_MAX,0,0)==8,
        "A restored fast drive cannot exceed the configured recovery cap during Q retries");

    for (auto mode : {PregapMode::Include, PregapMode::Separate, PregapMode::Skip}) {
        auto mixed = Capture(0, corrupt);
        mixed.selectedSession = 2;
        mixed.pregapMode = mode;
        auto& audio = mixed.tracks.emplace_back();
        audio.session = 2;
        audio.pregapLBA = 98;
        audio.startLBA = audio.endLBA = 100;
        auto& data = mixed.tracks.emplace_back();
        data.session = 2;
        data.isAudio = false;
        data.startLBA = data.pregapLBA = data.endLBA = 500;
        const bool skip = mode == PregapMode::Skip;
        mixed.rawSectors.clear();
        if (!skip) {
            mixed.rawSectors.push_back(Sector(corrupt));
            mixed.rawSectors.push_back(Sector(Position(99)));
        }
        mixed.rawSectors.push_back(Sector(corrupt));
        mixed.rawSectors.push_back(Sector(corrupt));
        std::vector<DWORD> visits;
        const auto status = Check(mixed, report, [&](const Target& t, unsigned) {
            visits.push_back(t.lba);
            return Position(t.lba, t.audio ? 0 : 4);
        }, running);
        const std::vector<DWORD> expected = skip ? std::vector<DWORD>{100,500,100,500}
            : std::vector<DWORD>{98,100,500,98,100,500};
        test(status == Status::Complete && visits == expected &&
            report.checked == mixed.rawSectors.size() && mixed.rawSectors.back() == Sector(Position(500,4)) &&
            mixed.rawSectors.front() == Sector(Position(skip ? 100 : 98)),
            "Session and pregap mapping uses physical addresses for both audio and data tracks");
    }

    disc = Capture(lba, corrupt);
    bool stop = false;
    test(Check(disc, report, [&](const Target&, unsigned pass) { stop = pass == 1; return clean; },
        [&] { return stop; }) == Status::Cancelled && disc.rawSectors.front() == Sector(corrupt),
        "Cancellation during the confirming reread stops before the replacement");
    disc.rawSectors.front().pop_back();
    test(Check(disc, report, good, running) == Status::InvalidLayout && calls == 2,
        "Truncated raw sectors stop Q recovery without a drive command");
    return failures;
}
