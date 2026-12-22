#define NOMINMAX
#include "../CopyQRecovery.h"
#include "../QRecoverySpeed.h"
#include "../RecoveryCheckpoint.h"
#include "../BurnFidelity.h"
#include <algorithm>
#include <iostream>
#include <filesystem>
#include <fstream>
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

// A continuous INDEX 01 clock crossing a 75-frame boundary.
Packet Clock(DWORD lba) {
    Packet q{};
    const DWORD relative = lba - 52759, absolute = lba + 150;
    BuildPositionQ(q.data(), 0, 4, 1, 0, BYTE(relative / 75), BYTE(relative % 75),
        BYTE(absolute / 4500), BYTE(absolute / 75 % 60), BYTE(absolute % 75));
    return q;
}

DiscInfo Window(const Packet& center) {
    DiscInfo disc;
    disc.includeSubchannel = true;
    auto& track = disc.tracks.emplace_back();
    track.trackNumber = 4;
    track.startLBA = track.pregapLBA = 52828;
    track.endLBA = 52840;
    disc.leadOutLBA = track.endLBA + 1;
    for (DWORD at = track.startLBA; at <= track.endLBA; ++at)
        disc.rawSectors.push_back(Sector(at == 52834 ? center : Clock(at)));
    return disc;
}

// Track 16, including its 113-frame countdown and the first elapsed clocks.
constexpr DWORD gapEdge = 238362, gapEnd = 238475, gapTarget = 238400;
Packet GapClock(DWORD at, bool zeroLast = false, DWORD transition = gapEnd) {
    Packet q{};
    const bool gap = at < transition;
    const DWORD relative = gap ? transition - at - DWORD(zeroLast) : at - transition;
    const DWORD absolute = at + 150;
    BuildPositionQ(q.data(),0,16,gap ? 0 : 1,BYTE(relative/4500),BYTE(relative/75%60),BYTE(relative%75),
        BYTE(absolute/4500),BYTE(absolute/75%60),BYTE(absolute%75));
    return q;
}

DiscInfo GapImage(bool zeroLast = false) {
    DiscInfo image;
    image.includeSubchannel = true;
    auto& track = image.tracks.emplace_back();
    track.trackNumber = 16;
    track.pregapLBA = gapEdge;
    track.startLBA = track.index01LBA = gapEnd;
    track.endLBA = gapEnd+7;
    image.leadOutLBA = track.endLBA+1;
    for (DWORD at=gapEdge; at<=track.endLBA; ++at)
        image.rawSectors.push_back(Sector(GapClock(at,zeroLast)));
    return image;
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

    {
        auto badCrc = Clock(lba);
        badCrc[10] ^= 0x40;
        const auto repeat = [&](const Target&, unsigned) { return badCrc; };
        const auto expected = Window(Clock(lba)).rawSectors;
        bool allBits = true;
        for (unsigned bit = 0; bit < 16; ++bit) {
            auto packet = Clock(lba);
            packet[10 + bit / 8] ^= BYTE(1u << (bit % 8));
            auto image = Window(packet);
            allBits &= Check(image,report,[&](const Target&,unsigned) {return packet;},running)==Status::Complete &&
                report.reads==4 && report.recovered==std::vector<DWORD>{lba} &&
                report.crcOnly==report.recovered && report.unresolved.empty() && report.multiBit.empty() &&
                report.originals.size()==1 && report.originals[0].lba==lba && report.originals[0].packet==packet &&
                image.rawSectors==expected;
        }
        test(allBits, "Every single CRC bit can be restored across a second boundary with original Q, PCM and P/R-W preserved");
        std::ostringstream details;
        report.Write(details);
        test(summary(report).find("Single-bit CRC repairs: 1")!=std::string::npos &&
            details.str().find("CRC-only repair LBA 52834")!=std::string::npos,
            "CRC-only repairs appear separately in the summary and recovery log");

        // Sweep all 65,519 non-single-bit CRC differences, including those
        // that could also be explained by a bit flip in the payload.
        auto image = Window(Clock(lba));
        unsigned reconstructed = 0;
        for (unsigned mask = 1; mask <= 0xffff; ++mask) {
            if (!(mask & (mask - 1))) continue;
            auto packet = Clock(lba);
            packet[10] ^= BYTE(mask >> 8);
            packet[11] ^= BYTE(mask);
            image.rawSectors[6] = Sector(packet);
            if (Check(image,report,[&](const Target&,unsigned){return packet;},running)!=Status::Complete ||
                report.reads!=4 || report.multiBit!=std::vector<DWORD>{lba} ||
                report.crcOnly!=report.multiBit || report.recovered!=report.multiBit || !report.unresolved.empty() ||
                report.originals.size()!=1 || report.originals[0].packet!=packet || image.rawSectors!=expected) break;
            ++reconstructed;
        }
        test(reconstructed==65519, "Every multi-bit CRC mask restores only the checksum and retains the exact original");

        auto multi = badCrc;
        multi[11] ^= 4;
        const auto repeatMulti = [&](const Target&,unsigned){return multi;};
        image = Window(multi);
        auto single = Clock(lba-1);
        single[11] ^= 1;
        image.rawSectors[5] = Sector(single);
        image.rawSectors[7] = Sector(Packet{});
        const auto mixedStatus = Check(image,report,[&](const Target& t,unsigned) {
            return t.lba==lba ? multi : t.lba==lba-1 ? single : Clock(t.lba);
        },running);
        std::ostringstream mixedLog;
        report.Write(mixedLog);
        test(mixedStatus==Status::Complete && image.rawSectors==expected && report.recovered.size()==3 &&
            report.crcOnly==std::vector<DWORD>{lba-1,lba} && report.multiBit==std::vector<DWORD>{lba} &&
            summary(report).find("Recovered by reread: 1 | Single-bit CRC repairs: 1 | Multi-bit CRC reconstructions (inferred): 1")!=std::string::npos &&
            mixedLog.str().find("multi-bit CRC reconstructed (inferred) LBA 52834")!=std::string::npos,
            "Mixed repairs count each LBA once and identify inferred checksums separately");

        auto refused = [&](DiscInfo input, const Read& read) {
            const auto before = input.rawSectors[6];
            return Check(input,report,read,running)==Status::Complete && report.crcOnly.empty() &&
                report.multiBit.empty() && input.rawSectors[6]==before &&
                std::find(report.unresolved.begin(),report.unresolved.end(),lba)!=report.unresolved.end();
        };
        bool payloadProtected = true;
        for (unsigned bit=0; bit<80; ++bit) {
            auto damaged = Clock(lba);
            damaged[bit/8] ^= BYTE(1u << (bit%8));
            SubchannelFillCRC(damaged.data());
            damaged[10] ^= 3;
            payloadProtected &= refused(Window(damaged),[&](const Target&,unsigned){return damaged;});
        }
        test(payloadProtected, "A mismatch in any of the 80 payload bits blocks multi-bit CRC reconstruction");
        test(refused(Window(multi),[&](const Target&,unsigned pass){return pass==3 ? badCrc : multi;}) &&
            refused(Window(multi),[&](const Target&,unsigned pass)->std::optional<Packet>{
                if (pass>=2) return {};
                return multi;
            }), "CRC-only disagreement or fewer than three identical rereads veto multi-bit reconstruction");
        image = Window(multi);
        for (size_t i=7; i<13; ++i) image.rawSectors[i]=Sector(Packet{});
        test(refused(image,[&](const Target& t,unsigned){return t.lba==lba ? multi : Clock(t.lba);}),
            "Multi-bit CRC reconstruction needs independent evidence on both sides");
        image = Window(multi);
        auto conflicting = Clock(lba+6);
        conflicting[0] ^= 0x10;
        SubchannelFillCRC(conflicting.data());
        image.rawSectors[12] = Sector(conflicting);
        test(refused(image,repeatMulti), "Conflicting flags at the sixth sector veto multi-bit reconstruction");
        // A single address-valid but unconfirmed position can veto, never support.
        auto contraryRight = Clock(lba+1);
        contraryRight[0] ^= 0x10;
        SubchannelFillCRC(contraryRight.data());
        auto damagedRight = Clock(lba+1);
        damagedRight[10] ^= 3;
        auto paired = [&] {
            auto window = Window(multi);
            window.rawSectors[7] = Sector(damagedRight);
            return window;
        };
        auto oneContrary = [&](const Target& t, unsigned pass)->std::optional<Packet> {
            if (t.lba==lba) return multi;
            if (pass==3) return contraryRight;
            return {};
        };
        image = paired();
        test(refused(image,oneContrary) && report.unresolved==std::vector<DWORD>{lba,lba+1} &&
            report.recovered.empty(), "A lone contrary position on the fourth pass vetoes its neighbor without repairing either");
        test(refused(image,[&](const Target& t,unsigned pass) {
            return t.lba==lba ? multi : pass==0 ? contraryRight : Clock(lba+1);
        }) && report.recovered==std::vector<DWORD>{lba+1},
            "A later confirmed reread cannot erase an earlier contrary vote from the inference window");
        auto oneAgreeing = [&](const Target& t,unsigned pass)->std::optional<Packet> {
            if (t.lba==lba) return multi;
            if (!pass && t.lba==lba+1) return Clock(lba+1);
            return {};
        };
        test(Check(image,report,oneAgreeing,running)==Status::Complete &&
            report.multiBit==std::vector<DWORD>{lba} && report.unresolved==std::vector<DWORD>{lba+1},
            "A matching unconfirmed position does not veto independent evidence");
        image = paired();
        for (size_t i=8; i<13; ++i) image.rawSectors[i]=Sector(Packet{});
        test(refused(image,oneAgreeing), "An unconfirmed position cannot supply missing independent support");

        auto checkClock = [&](DWORD first, DWORD elapsed, bool allow) {
            DiscInfo timed;
            timed.includeSubchannel = true;
            auto& track = timed.tracks.emplace_back();
            track.trackNumber=1;
            track.pregapLBA=track.startLBA=first;
            track.endLBA=first+29;
            timed.leadOutLBA=first+30;
            Packet bad{}, good{};
            for (DWORD i=0; i<30; ++i) {
                const DWORD absolute=first+i+150;
                const DWORD relative=(i>=4 && i<=16) ? i+elapsed : i;
                Packet q{};
                BuildPositionQ(q.data(),0,1,1,0,BYTE(relative/75),BYTE(relative%75),
                    0,BYTE(absolute/75),BYTE(absolute%75));
                if (i==10) {
                    good=q;
                    q[10]^=3;
                    bad=q;
                }
                timed.rawSectors.push_back(Sector(q));
            }
            return Check(timed,report,[&](const Target&,unsigned){return bad;},running)==Status::Complete &&
                timed.rawSectors[10]==Sector(allow ? good : bad) &&
                (allow ? report.multiBit : report.unresolved)==std::vector<DWORD>{first+10};
        };
        test(checkClock(0,75,false), "Locally consistent clocks cannot imply an INDEX 01 before LBA zero");
        test(checkClock(300,150,true) && checkClock(300,151,false),
            "Q inference allows the writer's two-second TOC tolerance but rejects larger clock offsets");

        auto changed = badCrc;
        changed[0] ^= 0x10;
        test(refused(Window(badCrc),[&](const Target&,unsigned pass){return pass==2 ? changed : badCrc;}) &&
            refused(Window(badCrc),[&](const Target&,unsigned pass){return pass==0 ? Clock(lba) : badCrc;}) &&
            refused(Window(badCrc),[&](const Target&,unsigned){return changed;}),
            "An inconsistent payload, one good vote or disagreement with the original prevents CRC synthesis");
        auto sparse = [&](unsigned count) -> Read {
            return [&,count](const Target&,unsigned pass)->std::optional<Packet> {
                if (pass>=count) return {};
                return badCrc;
            };
        };
        image = Window(badCrc);
        test(refused(image,sparse(2)) && Check(image,report,sparse(3),running)==Status::Complete &&
            image.rawSectors==expected, "Three agreeing invalid rereads are required even with good neighbors");
        auto payloadError = Clock(lba);
        payloadError[5] ^= 1;
        test(refused(Window(payloadError),[&](const Target&,unsigned){return payloadError;}),
            "A wrong relative clock cannot be legitimized by replacing its CRC");
        auto wrongAddress = Clock(lba+1);
        wrongAddress[10] ^= 1;
        test(refused(Window(wrongAddress),[&](const Target&,unsigned){return wrongAddress;}),
            "Displaced absolute Q cannot be repaired at the requested LBA");
        for (size_t field : {0u,1u,2u,5u,9u}) {
            image = Window(badCrc);
            auto contrary = Clock(lba+3);
            contrary[field] ^= BYTE(field==0 ? 0x10 : 1);
            SubchannelFillCRC(contrary.data());
            image.rawSectors[9] = Sector(contrary);
            test(refused(image,repeat), "A contrary valid flag, track, index or clock within six frames vetoes a repair");
        }
        image = Window(badCrc);
        image.tracks.front().isAudio = false;
        test(refused(image,repeat), "The audio position heuristic never changes data tracks");
        image = Window(badCrc);
        image.tracks.front().startLBA = lba;
        test(refused(image,repeat), "A track boundary cannot borrow supporting Q from its pregap");
        for (int type : {0,2,3}) {
            Packet special{};
            if (!type) BuildPositionQ(special.data(),0,4,0,0,0,1,11,46,34);
            if (type==2) EncodeMCN(special.data(),"0075677229726",BYTE(lba%75));
            if (type==3) EncodeISRC(special.data(),"USABC2600001",BYTE(lba%75));
            special[11] ^= 1;
            test(refused(Window(special),[&](const Target&,unsigned){return special;}),
                "An out-of-place pregap, catalog or ISRC target still requires valid rereads");
        }
        Packet metadata{};
        image = Window(badCrc);
        for (DWORD step=1; step<=5; ++step) {
            EncodeMCN(metadata.data(),"0075677229726",BYTE((lba-step)%75));
            image.rawSectors[6-step] = Sector(metadata);
        }
        test(Check(image,report,repeat,running)==Status::Complete && image.rawSectors[6]==expected[6],
            "Valid metadata can be skipped to reach the sixth intact position");
        image.rawSectors[6] = Sector(badCrc);
        EncodeMCN(metadata.data(),"0075677229726",BYTE((lba-6)%75));
        image.rawSectors[0] = Sector(metadata);
        image.rawSectors.insert(image.rawSectors.begin(),Sector(Clock(lba-7)));
        --image.tracks.front().startLBA;
        --image.tracks.front().pregapLBA;
        test(Check(image,report,repeat,running)==Status::Complete && report.unresolved==std::vector<DWORD>{lba},
            "A seventh position cannot replace a missing side of the six-sector window");
        image = Window(badCrc);
        for (size_t i=0; i<6; ++i) image.rawSectors[i]=Sector(Packet{});
        test(refused(image,[&](const Target& t,unsigned){return t.lba==lba ? badCrc : Clock(t.lba);}) &&
            report.recovered.size()==6, "Newly recovered neighbors cannot bootstrap a CRC-only repair");
        for (size_t side : {5u,7u}) {
            image = Window(badCrc);
            image.rawSectors[side] = Sector(Packet{});
            const auto adjacent = lba - 6 + DWORD(side);
            auto position = Clock(adjacent);
            position[0] ^= 0x10;
            SubchannelFillCRC(position.data());
            const auto recover = [&](const Target& t,unsigned) { return t.lba==lba ? badCrc : position; };
            test(refused(image,recover) && report.recovered==std::vector<DWORD>{adjacent},
                "A contradictory PRE flag confirmed on reread vetoes a CRC-only repair on either side");
            position = Clock(adjacent);
            test(Check(image,report,recover,running)==Status::Complete && image.rawSectors==expected &&
                report.crcOnly==std::vector<DWORD>{lba},
                "A consistent reread allows the remaining independent positions to support the repair");
        }
        image = Window(badCrc);
        unsigned reads=0, checksAfterReads=0;
        test(Check(image,report,[&](const Target&,unsigned){++reads; return badCrc;},
            [&]{return reads==4 && ++checksAfterReads==2;})==Status::Cancelled &&
            image.rawSectors[6]==Sector(badCrc) && report.recovered.empty(),
            "Cancellation between retries and neighbor analysis leaves the original packet intact");

        RecoveryCheckpoint checkpoint;
        const auto open = [&] {
            return checkpoint.Open(checkpointPath + L"-neighbor",image,13,"Drive",0,9876543);
        };
        bool initialized = open();
        for (DWORD i=0; i<13; ++i) {
            RecoveryCheckpointEntry entry;
            entry.track = 4;
            entry.lba = lba-6+i;
            entry.status = CheckpointSectorStatus::Clean;
            entry.subchannelValid = true;
            initialized &= checkpoint.WriteSector(i,image.rawSectors[i],entry);
        }
        test(initialized && checkpoint.Flush() &&
            Check(image,report,repeat,running,&checkpoint)==Status::Complete && image.rawSectors==expected,
            "A CRC-only repair persists before publication");
        const auto state = checkpoint.StatePath();
        checkpoint.Close();
        image = Window(badCrc);
        RecoveryCheckpointEntry loaded;
        test(open() && checkpoint.WasResumed() && checkpoint.LoadedSectorCount()==13 &&
            checkpoint.ReadSector(6,image.rawSectors[6],loaded) && loaded.originalQ==badCrc &&
            loaded.qRepair==CheckpointQRepair::CrcOnly && image.rawSectors==expected &&
            Check(image,report,repeat,running,&checkpoint)==Status::Complete && !report.reads &&
            report.resumedCrcOnly==std::vector<DWORD>{lba} && report.resumed==report.resumedCrcOnly &&
            report.originals.size()==1 && report.originals.front().packet==badCrc,
            "Reopening preserves the original bad CRC and reports the earlier repair without recounting it");
        auto otherValid = Clock(lba);
        otherValid[0] ^= 0x10;
        SubchannelFillCRC(otherValid.data());
        image.rawSectors[6] = Sector(otherValid);
        test(Check(image,report,repeat,running,&checkpoint)==Status::CheckpointError &&
            report.originals.empty() && report.resumed.empty() && report.resumedCrcOnly.empty() &&
            checkpoint.ReadSector(6,image.rawSectors[6],loaded) && image.rawSectors==expected,
            "A valid but different Q at the same LBA cannot inherit checkpoint CRC repair history");
        checkpoint.Close();
        {
            std::fstream file(std::filesystem::path(state),std::ios::binary|std::ios::in|std::ios::out);
            file.seekp(-1,std::ios::end);
            file.put(char(badCrc.back()^1));
        }
        test(open() && checkpoint.WasResumed() && !checkpoint.HasSector(6) &&
            checkpoint.LoadedSectorCount()==12 && checkpoint.RemoveFiles(),
            "A corrupt saved original invalidates just its checkpoint sector");

        image = Window(multi);
        RecoveryCheckpointEntry center;
        center.lba = lba;
        center.track = 4;
        center.status = CheckpointSectorStatus::Clean;
        center.subchannelValid = true;
        test(open() && checkpoint.WriteSector(6,image.rawSectors[6],center) &&
            Check(image,report,repeatMulti,running,&checkpoint)==Status::Complete &&
            report.multiBit==std::vector<DWORD>{lba} && image.rawSectors==expected,
            "A multi-bit reconstruction commits the original packet and corrected sector");
        checkpoint.Close();
        image = Window(multi);
        test(open() && checkpoint.WasResumed() && checkpoint.ReadSector(6,image.rawSectors[6],loaded) &&
            loaded.originalQ==multi && image.rawSectors==expected &&
            Check(image,report,repeatMulti,running,&checkpoint)==Status::Complete && !report.reads &&
            report.recovered.empty() && report.multiBit.empty() && report.resumedMultiBit==std::vector<DWORD>{lba} &&
            report.resumedCrcOnly==report.resumedMultiBit && report.resumed==report.resumedMultiBit &&
            report.originals.size()==1 && report.originals.front().packet==multi &&
            summary(report).find("multi-bit CRC inferred: 1")!=std::string::npos && checkpoint.RemoveFiles(),
            "Resuming preserves inferred CRC history without double-counting a recovery");

        for (bool confirmed : {true,false}) {
            image = paired();
            auto right = center;
            right.lba = lba+1;
            auto missingRight = [&](const Target& t,unsigned)->std::optional<Packet> {
                if (t.lba==lba) return multi;
                return {};
            };
            bool prepared = open() && checkpoint.WriteSector(6,image.rawSectors[6],center) &&
                checkpoint.WriteSector(7,image.rawSectors[7],right) && checkpoint.Flush() &&
                Check(image,report,missingRight,running,&checkpoint)==Status::Complete &&
                report.multiBit==std::vector<DWORD>{lba} && report.unresolved==std::vector<DWORD>{lba+1};
            checkpoint.Close();
            image = paired();
            auto retry = [&](const Target& t,unsigned pass)->std::optional<Packet> {
                if (t.lba==lba+1 && confirmed) return contraryRight;
                return oneContrary(t,pass);
            };
            test(prepared && open() && checkpoint.WasResumed() &&
                checkpoint.ReadSector(6,image.rawSectors[6],loaded) &&
                Check(image,report,retry,running,&checkpoint)==Status::Complete &&
                report.resumed.empty() && report.resumedCrcOnly.empty() && report.resumedMultiBit.empty() &&
                report.originals.size()==2 && report.originals[0].packet==multi &&
                report.unresolved==(confirmed ? std::vector<DWORD>{lba} : std::vector<DWORD>{lba,lba+1}) &&
                image.rawSectors[6]==Sector(multi) && !checkpoint.QRepairAt(6),
                confirmed ? "A newly confirmed conflicting neighbor revokes a checkpoint inference" :
                    "An unconfirmed contrary reread also revokes a checkpoint inference");
            checkpoint.Close();
            std::vector<BYTE> restored;
            test(open() && checkpoint.WasResumed() && checkpoint.ReadSector(6,restored,loaded) &&
                loaded.qRepair==CheckpointQRepair::None && restored==Sector(multi) &&
                checkpoint.RemoveFiles(), "A revoked inference remains byte-exact and retryable after reopening");
        }

        image = Window(badCrc);
        image.rawSectors[5] = Sector(Packet{});
        auto priorFlag = Clock(lba-1);
        priorFlag[0] ^= 0x10;
        SubchannelFillCRC(priorFlag.data());
        RecoveryCheckpointEntry adjacent;
        adjacent.lba = lba-1;
        adjacent.track = 4;
        adjacent.status = CheckpointSectorStatus::Clean;
        adjacent.subchannelValid = true;
        auto onlyAdjacent = [&](const Target& t,unsigned)->std::optional<Packet> {
            if (t.lba==lba-1) return priorFlag;
            return {};
        };
        test(open() && checkpoint.WriteSector(5,image.rawSectors[5],adjacent) &&
            Check(image,report,onlyAdjacent,running,&checkpoint)==Status::Complete &&
            report.recovered==std::vector<DWORD>{lba-1}, "Checkpoint stores the contrary valid neighboring reread");
        checkpoint.Close();
        test(open() && checkpoint.WasResumed() && Check(image,report,repeat,running,&checkpoint)==Status::Complete &&
            report.resumed==std::vector<DWORD>{lba-1} && report.crcOnly.empty() &&
            report.unresolved==std::vector<DWORD>{lba} && image.rawSectors[6]==Sector(badCrc),
            "A conflicting position recovered in a previous session also vetoes CRC synthesis");
        image.rawSectors[5] = Sector(Clock(lba-1));
        test(Check(image,report,repeat,running,&checkpoint)==Status::CheckpointError &&
            report.resumed.empty() && checkpoint.RemoveFiles(),
            "A different valid packet cannot inherit a checkpoint reread either");
    }

    {
        constexpr size_t slot = gapTarget-gapEdge;
        auto damaged = [](DWORD at, bool zeroLast=false) {
            auto q=GapClock(at,zeroLast);
            q[10]^=0x83;
            q[11]^=0x14;
            return q;
        };
        const auto original = damaged(gapTarget);
        const auto repeat = [&](const Target&,unsigned){return original;};
        for (bool zeroLast : {false,true}) {
            for (auto mode : {PregapMode::Include,PregapMode::Separate}) {
                auto image=GapImage(zeroLast);
                image.pregapMode=mode;
                const auto expected=image.rawSectors;
                const auto bad=damaged(gapTarget,zeroLast);
                image.rawSectors[slot]=Sector(bad);
                const auto result=Check(image,report,[&](const Target&,unsigned){return bad;},running);
                std::ostringstream details;
                report.Write(details);
                test(result==Status::Complete && report.reads==4 && report.pregap==std::vector<DWORD>{gapTarget} &&
                    report.pregap==report.multiBit && report.crcOnly==report.pregap && report.recovered==report.pregap &&
                    report.unresolved.empty() && report.originals.size()==1 && report.originals[0].packet==bad &&
                    report.originals[0].lba==gapTarget && image.rawSectors==expected &&
                    summary(report).find("Pregap CRC reconstructions")!=std::string::npos &&
                    details.str().find("pregap CRC reconstructed (inferred) LBA 238400")!=std::string::npos,
                    "Both pregap conventions and file layouts preserve original Q, PCM and every other subchannel");
            }
        }
        {
            auto mixed=GapImage();
            const auto expected=mixed.rawSectors;
            auto oneBit=GapClock(gapTarget+8);
            oneBit[11]^=1;
            const auto program=damaged(gapEnd+4);
            mixed.rawSectors[slot]=Sector(original);
            mixed.rawSectors[slot+8]=Sector(oneBit);
            mixed.rawSectors[gapEnd+4-gapEdge]=Sector(program);
            const auto readMixed=[&](const Target& t,unsigned){
                return t.lba==gapTarget ? original : t.lba==gapTarget+8 ? oneBit : program;
            };
            test(Check(mixed,report,readMixed,running)==Status::Complete && mixed.rawSectors==expected &&
                report.recovered.size()==3 && report.pregap.size()==2 && report.multiBit.size()==2 &&
                summary(report).find("Single-bit CRC repairs: 0 | Multi-bit CRC reconstructions (inferred): 1 | Pregap CRC reconstructions (inferred): 2")!=std::string::npos,
                "Single-bit and multi-bit countdown repairs appear once each alongside program CRC repairs");
        }
        auto refused = [&](DiscInfo image, DWORD at, Packet bad) {
            image.rawSectors[at-gapEdge]=Sector(bad);
            const auto before=image.rawSectors;
            return Check(image,report,[&](const Target& t,unsigned)->std::optional<Packet>{
                if (t.lba==at) return bad;
                return {};
            },running)==Status::Complete && report.recovered.empty() && report.pregap.empty() &&
                image.rawSectors==before && std::find(report.unresolved.begin(),report.unresolved.end(),at)!=report.unresolved.end();
        };
        test(refused(GapImage(),gapEdge,damaged(gapEdge)) &&
            refused(GapImage(),gapEnd-1,damaged(gapEnd-1)) &&
            refused(GapImage(true),gapEnd-1,damaged(gapEnd-1,true)),
            "A TOC or estimated pregap alone cannot authorize one-sided reconstruction");

        auto confirmedGap=[](bool zeroLast=false) {
            auto gap=GapImage(zeroLast);
            gap.tracks[0].qIndexes=QTrackIndexes{gapEdge,gapEnd};
            return gap;
        };
        constexpr DWORD lastGap=gapEnd-1;
        const std::vector<DWORD> endpoints{gapEdge,lastGap};
        for (bool zeroLast : {false,true}) {
            for (auto mode : {PregapMode::Include,PregapMode::Separate}) {
                auto gap=confirmedGap(zeroLast);
                gap.pregapMode=mode;
                const auto expected=gap.rawSectors;
                for (auto at : endpoints) gap.rawSectors[at-gapEdge]=Sector(damaged(at,zeroLast));
                auto reread=[&](const Target& t,unsigned pass)->std::optional<Packet>{
                    if (pass==2) return {};
                    return damaged(t.lba,zeroLast);
                };
                test(Check(gap,report,reread,running)==Status::Complete && report.reads==8 &&
                    report.recovered==endpoints && report.pregap==endpoints && report.multiBit==endpoints &&
                    report.unresolved.empty() && report.originals.size()==2 &&
                    report.originals[0].packet==damaged(gapEdge,zeroLast) &&
                    report.originals[1].packet==damaged(lastGap,zeroLast) && gap.rawSectors==expected,
                    "Three identical rereads recover both confirmed edges with PCM and P/R-W unchanged");
            }
        }
        for (auto at : endpoints) {
            auto gap=confirmedGap();
            const auto bad=damaged(at);
            const int direction=at==gapEdge ? 1 : -1;
            const auto offset=at-gapEdge;
            gap.rawSectors[offset]=Sector(bad);
            for (bool conflict : {false,true}) {
                auto insufficient=[&](const Target&,unsigned pass)->std::optional<Packet>{
                    if (conflict && pass==3) return damaged(at,true);
                    if (!conflict && pass>=2) return {};
                    return bad;
                };
                test(Check(gap,report,insufficient,running)==Status::Complete &&
                    report.unresolved==std::vector<DWORD>{at} && gap.rawSectors[offset]==Sector(bad),
                    "An edge repair requires three identical rereads without any disagreement");
            }
            bool protectedPayload=true;
            for (int bit=0;bit<80;++bit) {
                auto altered=bad;
                altered[bit/8]^=BYTE(1u<<(bit%8));
                protectedPayload &= refused(gap,at,altered);
            }
            test(protectedPayload,"Neither edge permits reconstructing a damaged payload bit");
            auto distant=gap;
            distant.rawSectors[slot]=Sector(GapClock(gapTarget,true));
            test(refused(distant,at,bad),"A distant contradictory countdown vetoes either edge");
            gap.subchannelWarnings.emplace().conflictingPregaps={16};
            test(refused(gap,at,bad),"Conflicting boundary evidence prevents an edge repair");
            gap.subchannelWarnings.reset();
            for (int step=2;step<=6;++step) {
                const DWORD pos=at+step*direction;
                Packet meta{};
                EncodeMCN(meta.data(),"0075677229726",BYTE(pos%75));
                gap.rawSectors[pos-gapEdge]=Sector(meta);
            }
            test(refused(gap,at,bad),"One intact vote, metadata and a seventh-sector vote cannot confirm an edge");
            const DWORD sixth=at+direction*6;
            gap.rawSectors[sixth-gapEdge]=Sector(GapClock(sixth));
            auto intactSixth=gap;
            gap.rawSectors[sixth-gapEdge]=Sector(damaged(sixth));
            auto rescue=[&](const Target& t,unsigned){ return t.lba==at ? bad : GapClock(t.lba); };
            test(Check(gap,report,rescue,running)==Status::Complete &&
                report.recovered==std::vector<DWORD>{sixth} && report.unresolved==std::vector<DWORD>{at},
                "A reread repair cannot provide the second intact edge vote");
            test(Check(intactSixth,report,rescue,running)==Status::Complete && report.pregap==std::vector<DWORD>{at} &&
                intactSixth.rawSectors[offset]==Sector(GapClock(at)),
                "Two originally intact positions within six sectors suffice at a confirmed edge");
        }
        {
            auto gap=confirmedGap();
            auto transition=GapClock(gapEnd);
            transition[0]^=0x10;
            SubchannelFillCRC(transition.data());
            gap.rawSectors[gapEnd-gapEdge]=Sector(transition);
            test(refused(gap,lastGap,damaged(lastGap)), "Last sector requires compatible INDEX 01 control flags");
            gap.rawSectors[gapEnd-gapEdge]=Sector(damaged(gapEnd));
            test(refused(gap,lastGap,damaged(lastGap)), "A damaged INDEX 01 anchor cannot confirm the last countdown");
            gap=confirmedGap();
            gap.tracks[0].startLBA=gapEdge;
            gap.tracks[0].index01LBA=gapEdge;
            gap.rawSectors[0]=Sector(damaged(gapEdge));
            test(Check(gap,report,[&](const Target&,unsigned){return damaged(gapEdge);},running)==Status::Complete &&
                report.pregap==std::vector<DWORD>{gapEdge} && gap.tracks[0].startLBA==gapEdge,
                "A confirmed Q boundary displaced from the TOC authorizes the real first countdown");
            gap=confirmedGap();
            gap.tracks[0].qIndexes=QTrackIndexes{gapEdge+1,gapEnd};
            test(refused(gap,gapEdge+1,damaged(gapEdge+1)),
                "A preceding position still in this countdown contradicts the claimed first frame");
        }
        for (DWORD length : {1u,2u,3u}) {
            for (auto at : {gapEdge,gapEdge+length-1}) {
                auto gap=confirmedGap();
                const DWORD start=gapEdge+length;
                auto& track=gap.tracks[0];
                track.qIndexes=QTrackIndexes{gapEdge,start};
                track.startLBA=track.index01LBA=start;
                for (DWORD pos=gapEdge;pos<=track.endLBA;++pos)
                    gap.rawSectors[pos-gapEdge]=Sector(GapClock(pos,false,start));
                auto bad=GapClock(at,false,start);
                bad[10]^=0xff;
                gap.rawSectors[at-gapEdge]=Sector(bad);
                test(Check(gap,report,[&](const Target&,unsigned){return bad;},running)==Status::Complete &&
                    (length==3 ? report.pregap : report.unresolved)==std::vector<DWORD>{at},
                    "An edge needs two other countdown sectors even in the shortest confirmed pregaps");
                if (length==1) break;
            }
        }
        for (DWORD at : {gapEdge+1,gapEnd-2}) {
            auto image=GapImage(true);
            auto bad=damaged(at,true);
            image.rawSectors[at-gapEdge]=Sector(bad);
            test(Check(image,report,[&](const Target&,unsigned){return bad;},running)==Status::Complete &&
                report.pregap==std::vector<DWORD>{at} && image.rawSectors==GapImage(true).rawSectors,
                "A valid countdown neighbor on each side is sufficient right next to a boundary");
        }
        auto image=GapImage();
        image.tracks[0].isAudio=false;
        test(refused(image,gapTarget,original), "Data-track pregaps cannot use audio countdown recovery");
        // Six neighbors on each side agree locally, but the rest of the
        // pregap uses the other convention. Neither convention wins by vote.
        image=GapImage();
        for (DWORD at=gapTarget-6;at<=gapTarget+6;++at)
            image.rawSectors[at-gapEdge]=Sector(GapClock(at,true));
        test(refused(image,gapTarget,damaged(gapTarget,true)),
            "A local island of zero-ending frames cannot override the full countdown");
        image=GapImage();
        image.rawSectors[gapEnd-1-gapEdge]=Sector(GapClock(gapEnd-1,true));
        test(refused(image,gapTarget,original),
            "A distant contradictory final frame prevents pregap inference");
        for (DWORD at=gapEnd-10;at<gapEnd;++at) {
            auto frozen=GapClock(at);
            frozen[3]=frozen[4]=frozen[5]=0;
            SubchannelFillCRC(frozen.data());
            image.rawSectors[at-gapEdge]=Sector(frozen);
        }
        test(refused(image,gapTarget,original), "A distant frozen tail cannot confirm a running countdown");
        image=GapImage();
        image.rawSectors[slot]=Sector(original);
        image.rawSectors[gapEnd-1-gapEdge]=Sector(damaged(gapEnd-1));
        auto loneTail=[&](const Target& t,unsigned pass)->std::optional<Packet> {
            if(t.lba==gapTarget) return original;
            if(pass==3) return GapClock(gapEnd-1,true);
            return {};
        };
        test(Check(image,report,loneTail,running)==Status::Complete &&
            report.unresolved==std::vector<DWORD>{gapTarget,gapEnd-1} && report.recovered.empty(),
            "One valid distant contrary reread vetoes inference without replacing the final packet");

        image=GapImage();
        image.subchannelWarnings.emplace().tocQMismatch={16};
        test(refused(image,gapTarget,original), "A known mismatch invalidates the default TOC anchor");
        image.subchannelWarnings->tocQMismatch={15};
        image.rawSectors[slot]=Sector(original);
        test(Check(image,report,repeat,running)==Status::Complete && report.pregap.size()==1,
            "An unrelated track warning does not suppress a good countdown");
        image=GapImage();
        image.subchannelWarnings.emplace().tocQMismatch={16};
        for (DWORD at=gapEnd-10;at<=image.tracks[0].endLBA;++at)
            image.rawSectors[at-gapEdge]=Sector(GapClock(at,false,gapEnd+3));
        test(refused(image,gapTarget,original),
            "A countdown still running at the TOC cannot use the disputed default transition");
        image.tracks[0].qIndexes=QTrackIndexes{gapEdge,gapEnd+3};
        for (DWORD at=gapEdge;at<gapEnd-10;++at)
            image.rawSectors[at-gapEdge]=Sector(GapClock(at,false,gapEnd+3));
        auto shiftedBad=GapClock(gapTarget,false,gapEnd+3);
        shiftedBad[10]^=3;
        image.rawSectors[slot]=Sector(shiftedBad);
        test(Check(image,report,[&](const Target&,unsigned){return shiftedBad;},running)==Status::Complete &&
            report.pregap==std::vector<DWORD>{gapTarget} &&
            image.rawSectors[slot]==Sector(GapClock(gapTarget,false,gapEnd+3)),
            "Confirmed shifted Q indexes resolve a TOC discrepancy for countdown recovery");

        image=GapImage();
        image.tracks[0].startLBA=image.tracks[0].index01LBA=gapEdge;
        image.tracks[0].qIndexes=QTrackIndexes{gapEdge,gapEnd};
        for (DWORD at=gapTarget-6;at<=gapTarget+6;++at)
            image.rawSectors[at-gapEdge]=Sector(GapClock(at,false,gapEdge));
        auto falseProgram=GapClock(gapTarget,false,gapEdge);
        falseProgram[10]^=3;
        test(refused(image,gapTarget,falseProgram),
            "A matching INDEX 01 island cannot bypass a confirmed displaced INDEX 00 interval");
        for (DWORD at=gapTarget-6;at<=gapTarget+6;++at)
            image.rawSectors[at-gapEdge]=Sector(GapClock(at));
        image.rawSectors[gapEnd+2-gapEdge]=Sector(damaged(gapEnd+2));
        test(Check(image,report,[&](const Target&,unsigned){return damaged(gapEnd+2);},running)==Status::Complete &&
            report.multiBit==std::vector<DWORD>{gapEnd+2} && report.pregap.empty() &&
            image.rawSectors==GapImage().rawSectors,
            "Elapsed clocks next to a shifted INDEX 01 use only neighbors after the confirmed transition");
        for (DWORD at=gapEnd;at<=image.tracks[0].endLBA;++at)
            image.rawSectors[at-gapEdge]=Sector(GapClock(at,false,gapEnd-1));
        auto falseElapsed=GapClock(gapEnd+2,false,gapEnd-1);
        falseElapsed[10]^=3;
        test(refused(image,gapEnd+2,falseElapsed),
            "A locally consistent elapsed clock cannot contradict the confirmed INDEX 01");

        image=GapImage();
        image.tracks[0].qIndexes=QTrackIndexes{gapEnd,gapEnd};
        test(refused(image,gapTarget,original), "A confirmed zero-length Q gap cannot inherit a TOC pregap");
        image.tracks[0].qIndexes=QTrackIndexes{gapEdge,gapEnd+3};
        test(refused(image,gapTarget,original), "A locally consistent countdown must lead to the established Q transition");
        image.tracks[0].startLBA=image.tracks[0].index01LBA=gapEdge;
        image.tracks[0].qIndexes=QTrackIndexes{gapEdge,gapEnd};
        image.rawSectors[slot]=Sector(original);
        test(Check(image,report,repeat,running)==Status::Complete && report.pregap==std::vector<DWORD>{gapTarget} &&
            image.tracks[0].startLBA==gapEdge && image.tracks[0].qIndexes->index01LBA==gapEnd,
            "A confirmed Q countdown after the TOC uses its own boundaries without moving the TOC");
        image=GapImage();
        for (DWORD at=gapEdge;at<gapEnd;++at) {
            auto q=GapClock(at);
            q[3]=q[4]=q[5]=0;
            SubchannelFillCRC(q.data());
            image.rawSectors[at-gapEdge]=Sector(q);
        }
        test(refused(image,gapEnd-2,damaged(gapEnd-2,true)), "Frozen zero clocks cannot support a repair");
        image=GapImage();
        image.rawSectors[slot+6]=Sector(GapClock(gapTarget+6,true));
        test(refused(image,gapTarget,original), "Conflicting countdown conventions within six sectors veto repair");
        image=GapImage();
        for (DWORD step=1;step<=6;++step) {
            Packet meta{};
            EncodeMCN(meta.data(),"0075677229726",BYTE((gapTarget-step)%75));
            image.rawSectors[slot-step]=Sector(meta);
        }
        test(refused(image,gapTarget,original), "Metadata cannot vote or extend the pregap search to a seventh sector");
        image.rawSectors[slot-6]=Sector(GapClock(gapTarget-6));
        image.rawSectors[slot]=Sector(original);
        test(Check(image,report,repeat,running)==Status::Complete && report.pregap.size()==1,
            "Metadata can interrupt a countdown without hiding the sixth intact position");
        image=GapImage();
        image.rawSectors[slot]=Sector(original);
        test(Check(image,report,[&](const Target&,unsigned pass)->std::optional<Packet>{
            if (pass>=2) return {};
            return original;
        },running)==Status::Complete && report.unresolved==std::vector<DWORD>{gapTarget} &&
            image.rawSectors[slot]==Sector(original), "A matching pregap clock cannot replace a third identical reread");
        auto disagree=original;
        disagree[10]^=1;
        test(Check(image,report,[&](const Target&,unsigned pass){return pass==3 ? disagree : original;},running)==Status::Complete &&
            report.unresolved==std::vector<DWORD>{gapTarget}, "A disagreement on the last pass blocks pregap reconstruction");
        test(Check(image,report,[&](const Target&,unsigned){return GapClock(gapTarget);},running)==Status::Complete &&
            report.reads==2 && report.recovered.size()==1 && report.pregap.empty() && report.crcOnly.empty(),
            "Confirmed pregap rereads take priority and are not counted as inferences");
        bool protectedPayload=true;
        for (unsigned bit=0;bit<80;++bit) {
            auto q=GapClock(gapTarget);
            q[bit/8]^=BYTE(1u<<(bit%8));
            SubchannelFillCRC(q.data());
            q[10]^=3;
            protectedPayload &= refused(image,gapTarget,q);
        }
        test(protectedPayload,"All 80 Q data bits are protected against accidental pregap checksum synthesis");

        image=GapImage();
        image.rawSectors[slot]=Sector(original);
        image.rawSectors[slot+1]=Sector(damaged(gapTarget+1));
        RecoveryCheckpoint checkpoint;
        auto open=[&]{return checkpoint.Open(checkpointPath+L"-countdown",image,
            DWORD(image.rawSectors.size()),"Drive",0,24681);};
        bool seeded=open();
        for (size_t i=slot;i<=slot+1;++i) {
            RecoveryCheckpointEntry entry;
            entry.status=CheckpointSectorStatus::Clean;
            entry.track=16;
            entry.lba=gapEdge+DWORD(i);
            entry.subchannelValid=true;
            seeded &= checkpoint.WriteSector(i,image.rawSectors[i],entry);
        }
        auto onlyCenter=[&](const Target& t,unsigned)->std::optional<Packet>{
            if(t.lba==gapTarget) return original;
            return {};
        };
        test(seeded && checkpoint.Flush() && Check(image,report,onlyCenter,running,&checkpoint)==Status::Complete &&
            report.pregap==std::vector<DWORD>{gapTarget}, "Pregap repair is checkpointed before publication");
        checkpoint.Close();
        RecoveryCheckpointEntry loaded;
        test(open() && checkpoint.WasResumed() && checkpoint.ReadSector(slot,image.rawSectors[slot],loaded) &&
            loaded.originalQ==original && Check(image,report,onlyCenter,running,&checkpoint)==Status::Complete &&
            report.pregap.empty() && report.resumedPregap==std::vector<DWORD>{gapTarget} &&
            report.resumedMultiBit==report.resumedPregap && report.originals.size()==2 &&
            report.originals[0].packet==original &&
            summary(report).find("multi-bit CRC inferred: 0, pregap CRC inferred: 1")!=std::string::npos,
            "Resume retains the original countdown and distinguishes historical pregap repairs");
        auto conflict=[&](const Target&,unsigned pass)->std::optional<Packet>{
            if (pass==3) return GapClock(gapTarget+1,true);
            return {};
        };
        test(Check(image,report,conflict,running,&checkpoint)==Status::Complete && report.resumedPregap.empty() &&
            report.unresolved==std::vector<DWORD>{gapTarget,gapTarget+1} && image.rawSectors[slot]==Sector(original) &&
            !checkpoint.QRepairAt(slot) && checkpoint.RemoveFiles(),
            "A lone contrary neighbor on resume revokes pregap reconstruction and restores the original");
        // The final frame is far beyond the local evidence window. A later
        // pair of valid rereads there must invalidate the earlier inference.
        constexpr size_t tail=gapEnd-1-gapEdge;
        image=GapImage();
        image.rawSectors[slot]=Sector(original);
        image.rawSectors[tail]=Sector(damaged(gapEnd-1));
        seeded=open();
        for (size_t i : {slot,tail}) {
            RecoveryCheckpointEntry entry;
            entry.status=CheckpointSectorStatus::Clean;
            entry.track=16;
            entry.lba=gapEdge+DWORD(i);
            entry.subchannelValid=true;
            seeded &= checkpoint.WriteSector(i,image.rawSectors[i],entry);
        }
        test(seeded && checkpoint.Flush() && Check(image,report,onlyCenter,running,&checkpoint)==Status::Complete &&
            report.pregap==std::vector<DWORD>{gapTarget} && report.unresolved==std::vector<DWORD>{gapEnd-1},
            "A missing tail frame supplies no evidence for or against the local recovery");
        checkpoint.Close();
        auto contraryTail=[&](const Target& t,unsigned){return GapClock(t.lba,true);};
        test(open() && checkpoint.WasResumed() && checkpoint.ReadSector(slot,image.rawSectors[slot],loaded) &&
            checkpoint.ReadSector(tail,image.rawSectors[tail],loaded) &&
            Check(image,report,contraryTail,running,&checkpoint)==Status::Complete &&
            report.recovered==std::vector<DWORD>{gapEnd-1} && report.unresolved==std::vector<DWORD>{gapTarget} &&
            report.resumed.empty() && report.resumedPregap.empty() && image.rawSectors[slot]==Sector(original) &&
            report.originals.size()==2 && report.originals[0].packet==original,
            "A contrary final frame recovered on resume revokes the distant inference and preserves original Q");
        checkpoint.Close();
        std::vector<BYTE> restoredGap;
        test(open() && checkpoint.WasResumed() && checkpoint.ReadSector(slot,restoredGap,loaded) &&
            restoredGap==Sector(original) && loaded.qRepair==CheckpointQRepair::None && checkpoint.RemoveFiles(),
            "A revoked distant repair stays unresolved on disk after reopening the checkpoint");

        image=confirmedGap();
        seeded=open();
        for (auto at : endpoints) {
            RecoveryCheckpointEntry entry;
            entry.status=CheckpointSectorStatus::Clean;
            entry.track=16;
            entry.lba=at;
            entry.subchannelValid=true;
            image.rawSectors[at-gapEdge]=Sector(damaged(at));
            seeded &= checkpoint.WriteSector(at-gapEdge,image.rawSectors[at-gapEdge],entry);
        }
        auto retryEdges=[&](const Target& t,unsigned){ return damaged(t.lba); };
        test(seeded && checkpoint.Flush() && Check(image,report,retryEdges,running,&checkpoint)==Status::Complete &&
            report.pregap==endpoints,"Recovery Rip checkpoints both confirmed pregap edges");
        checkpoint.Close();
        test(open() && checkpoint.WasResumed() && Check(image,report,retryEdges,running,&checkpoint)==Status::Complete &&
            report.reads==0 && report.resumedPregap==endpoints && report.originals.size()==2 &&
            report.originals.front().packet==damaged(gapEdge) && report.originals.back().packet==damaged(lastGap),
            "Resume revalidates both edges and preserves their original packets");
        image.tracks[0].qIndexes.reset();
        test(Check(image,report,retryEdges,running,&checkpoint)==Status::Complete && report.resumed.empty() &&
            report.unresolved==endpoints && image.rawSectors[0]==Sector(damaged(gapEdge)) &&
            image.rawSectors[tail]==Sector(damaged(lastGap)) && !checkpoint.QRepairAt(0) &&
            !checkpoint.QRepairAt(tail) && checkpoint.RemoveFiles(),
            "Losing independent Q confirmation on resume restores both original edge packets");

        // The first scan could not read the previous track's final packet.
        // A later valid read at that slot places INDEX 00 one frame earlier.
        for (bool matched : {false,true}) {
            image=confirmedGap();
            TrackInfo previous;
            previous.trackNumber=15;
            previous.pregapLBA=previous.startLBA=gapEdge-10;
            previous.endLBA=gapEdge-1;
            image.tracks.insert(image.tracks.begin(),previous);
            for (DWORD before=1;before<=10;++before) {
                auto program=GapClock(gapEdge-before,false,gapEdge-10);
                program[1]=0x15;
                SubchannelFillCRC(program.data());
                if (before==1) program[10]^=3;
                image.rawSectors.insert(image.rawSectors.begin(),Sector(program));
            }
            const auto originalTail=damaged(lastGap);
            image.rawSectors[tail+10]=Sector(originalTail);
            seeded=open();
            for (size_t i : {size_t(9),tail+10}) {
                RecoveryCheckpointEntry entry;
                entry.status=CheckpointSectorStatus::Clean;
                entry.track=i==9 ? 15 : 16;
                entry.lba=previous.startLBA+DWORD(i);
                entry.subchannelValid=true;
                seeded &= checkpoint.WriteSector(i,image.rawSectors[i],entry);
            }
            auto onlyTail=[&](const Target& t,unsigned)->std::optional<Packet>{
                if (t.lba==lastGap) return originalTail;
                return {};
            };
            test(seeded && checkpoint.Flush() && Check(image,report,onlyTail,running,&checkpoint)==Status::Complete &&
                report.pregap==std::vector<DWORD>{lastGap} && report.unresolved==std::vector<DWORD>{gapEdge-1},
                "Missing previous-track evidence is not a conflicting countdown");
            checkpoint.Close();
            auto earlier=[&](const Target& t,unsigned pass)->std::optional<Packet>{
                if (t.lba==gapEdge-1 && (matched || !pass)) return GapClock(t.lba);
                return {};
            };
            test(open() && checkpoint.WasResumed() &&
                Check(image,report,earlier,running,&checkpoint)==Status::Complete &&
                report.resumedPregap.empty() && !report.unresolved.empty() && report.unresolved.back()==lastGap &&
                report.recovered.size()==size_t(matched) && image.rawSectors[tail+10]==Sector(originalTail) &&
                report.originals.size()==2 && report.originals.back().packet==originalTail,
                "Even one contrary vote from the previous track revokes the last-edge inference on resume");
            checkpoint.Close();
            test(open() && checkpoint.ReadSector(tail+10,restoredGap,loaded) &&
                restoredGap==Sector(originalTail) && !checkpoint.QRepairAt(tail+10) && checkpoint.RemoveFiles(),
                "The checkpoint persists the original last frame after an earlier boundary is found");
        }
    }

    {
        // Two physically contiguous audio tracks, with an optional INDEX 00
        // before track 2. A shifted TOC may put the end of T1 in T2's file.
        auto fixture=[](DWORD edge=20, DWORD start=25, DWORD toc=25, bool zero=false) {
            DiscInfo image;
            image.includeSubchannel=true;
            image.tracks.resize(2);
            auto& a=image.tracks[0];
            a.trackNumber=1;
            a.endLBA=std::min(edge,toc)-1;
            auto& b=image.tracks[1];
            b.trackNumber=2;
            b.pregapLBA=a.endLBA+1;
            b.startLBA=b.index01LBA=toc;
            b.qIndexes=QTrackIndexes{edge,start};
            b.endLBA=49;
            image.leadOutLBA=50;
            for (DWORD pos=0;pos<50;++pos) {
                Packet q{};
                const bool gap=pos>=edge && pos<start;
                const DWORD rel=gap ? start-pos-DWORD(zero) : pos<edge ? pos : pos-start;
                BuildPositionQ(q.data(),0,pos<edge ? 1 : 2,gap ? 0 : 1,0,0,BYTE(rel),0,2,BYTE(pos));
                image.rawSectors.push_back(Sector(q));
            }
            return image;
        };
        auto packetAt=[](const DiscInfo& image,DWORD at) {
            BurnFidelity::PW pw{};
            std::copy_n(image.rawSectors[at].data()+AUDIO_SECTOR_SIZE,pw.size(),pw.begin());
            return BurnFidelity::Extract(pw);
        };
        auto damage=[&](DiscInfo& image,DWORD at) {
            auto q=packetAt(image,at);
            q[10]^=0x41;
            q[11]^=0x80;
            image.rawSectors[at]=Sector(q);
            return q;
        };
        const auto lead=[]()->std::optional<DWORD>{return 50;};
        for (auto sample : {fixture(),fixture(20,25,25,true),fixture(25,25),fixture(23,25,20),
                            fixture(20,23,25),fixture(23,23,20)}) {
            const auto bounds=*sample.tracks[1].qIndexes;
            for (DWORD at : {0ul,bounds.index00LBA-1,bounds.index01LBA,49ul}) {
                auto image=sample;
                const auto bad=damage(image,at);
                const auto result=Check(image,report,[&](const Target&,unsigned){return bad;},running,nullptr,lead);
                test(result==Status::Complete && report.reads==4 && report.originals.size()==1 &&
                    report.originals[0].lba==at && report.originals[0].packet==bad &&
                    report.recovered==std::vector<DWORD>{at} && report.crcOnly==report.recovered &&
                    report.multiBit==report.recovered && report.pregap.empty() &&
                    report.programEdges.size()==1 && report.programEdges.front().lba==at &&
                    report.programEdges.front().track==(at<bounds.index00LBA ? 1 : 2) &&
                    report.programEdges.front().leadOut==(at==49 ? 50u : 0u) &&
                    summary(report).find("Inferred audio track endpoints")!=std::string::npos &&
                    image.rawSectors==sample.rawSectors,
                    "INDEX 01 endpoints follow physical Q boundaries and preserve PCM, payload and P/R-W");
            }
        }
        auto refusedEdge=[&](DiscInfo image,DWORD at,const ReadLeadOut& query) {
            const auto bad=damage(image,at);
            const auto before=image.rawSectors;
            return Check(image,report,[&](const Target& t,unsigned)->std::optional<Packet>{
                if (t.lba==at) return bad;
                return {};
            },running,nullptr,query)==Status::Complete && report.programEdges.empty() &&
                report.recovered.empty() && image.rawSectors==before &&
                std::find(report.unresolved.begin(),report.unresolved.end(),at)!=report.unresolved.end();
        };
        auto image=fixture();
        test(refusedEdge(image,49,{}) && refusedEdge(image,49,[]{return std::optional<DWORD>{};}) &&
            refusedEdge(image,49,[]{return 51ul;}),"The final sector needs an independent matching lead-out");
        image.leadOutLBA=51;
        test(refusedEdge(image,49,lead),"A fresh lead-out cannot override a contradictory TOC");
        std::array<BYTE,12> toc{0,10,1,2,0,0x10,0xaa,0,0,0,0,50};
        test(DecodeLeadOut(toc,2)==50ul && !DecodeLeadOut(toc,3),"Decode a lead-out descriptor for this last track only");
        for (int index : {1,5,6,11}) {
            auto malformed=toc;
            malformed[index]=0;
            test(!DecodeLeadOut(malformed,2),"Reject a truncated or malformed lead-out descriptor");
        }
        image=fixture(23,25,20);
        test(refusedEdge(image,19,lead),"A TOC split cannot masquerade as the actual end of the previous track");
        image=fixture();
        image.tracks[1].qIndexes.reset();
        image.subchannelWarnings.emplace().tocQMismatch={2};
        test(refusedEdge(image,19,lead) && refusedEdge(image,25,lead),
            "An unconfirmed TOC mismatch blocks repairs on both sides of the transition");
        image=fixture();
        image.tracks[1].isAudio=false;
        test(refusedEdge(image,19,lead) && refusedEdge(image,25,lead),"Never infer across a data track");
        for (auto [target,transition] : {std::pair{24ul,25ul}, {25ul,24ul}}) {
            image=fixture(25,25);
            auto dataFlag=packetAt(image,transition);
            dataFlag[0]|=0x40;
            SubchannelFillCRC(dataFlag.data());
            image.rawSectors[transition]=Sector(dataFlag);
            test(refusedEdge(image,target,lead),"A Q data flag contradicts an audio-only track transition");
        }
        image=fixture(25,25);
        for (DWORD pos=26;pos<=31;++pos) {
            Packet meta{};
            EncodeMCN(meta.data(),"0075677229726",BYTE(pos));
            image.rawSectors[pos]=Sector(meta);
        }
        test(refusedEdge(image,24,lead),"A gapless transition needs more than a single elapsed position");
        image=fixture();
        image.tracks[1].session=2;
        image.selectedSession=1;
        image.rawSectors.resize(20);
        test(refusedEdge(image,19,lead),"A selected session end is not independent lead-out evidence");
        image=fixture();
        image.pregapMode=PregapMode::Skip;
        image.rawSectors.erase(image.rawSectors.begin()+20,image.rawSectors.begin()+25);
        test(refusedEdge(image,19,lead),"A skipped pregap never supplies an adjacent transition");
        for (DWORD at : {0ul,19ul,25ul,49ul}) {
            auto cleanImage=fixture();
            auto intactEdge=packetAt(cleanImage,at);
            bool protectedPayload=true;
            for (int bit=0;bit<80;++bit) {
                auto altered=intactEdge;
                altered[bit/8]^=BYTE(1u<<(bit%8));
                auto modified=cleanImage;
                modified.rawSectors[at]=Sector(altered);
                protectedPayload &= refusedEdge(modified,at,lead);
            }
            test(protectedPayload,"All 80 data bits are protected at each audio track endpoint");
            image=cleanImage;
            const auto bad=damage(image,at);
            for (bool contrary : {false,true}) {
                auto retry=[&](const Target&,unsigned pass)->std::optional<Packet>{
                    if (contrary && pass==3) return intactEdge;
                    if (!contrary && pass>=2) return {};
                    return bad;
                };
                test(Check(image,report,retry,running,nullptr,lead)==Status::Complete &&
                    report.unresolved==std::vector<DWORD>{at} && image.rawSectors[at]==Sector(bad),
                    "An endpoint needs three identical rereads without a conflicting packet");
            }
            const int direction=at==0 || at==25 ? 1 : -1;
            for (int step=2;step<=6;++step) {
                const DWORD pos=at+direction*step;
                Packet meta{};
                EncodeMCN(meta.data(),"0075677229726",BYTE(pos));
                image.rawSectors[pos]=Sector(meta);
            }
            test(Check(image,report,[&](const Target&,unsigned){return bad;},running,nullptr,lead)==Status::Complete &&
                report.unresolved==std::vector<DWORD>{at},"Metadata cannot substitute for a second intact endpoint vote");
            const DWORD sixth=at+direction*6;
            image.rawSectors[sixth]=cleanImage.rawSectors[sixth];
            test(Check(image,report,[&](const Target&,unsigned){return bad;},running,nullptr,lead)==Status::Complete &&
                report.recovered==std::vector<DWORD>{at},"The sixth intact endpoint position remains in range");
        }

        for (auto [at,neighbor] : {std::pair{0ul,3ul}, {19ul,20ul}, {25ul,24ul}, {49ul,26ul}}) {
            image=fixture();
            const auto targetQ=damage(image,at);
            auto correct=packetAt(image,neighbor);
            auto wrong=correct;
            wrong[5]^=1;
            SubchannelFillCRC(wrong.data());
            damage(image,neighbor);
            auto contraryVote=[&](const Target& t,unsigned pass) {
                if (t.lba==at) return targetQ;
                return pass==0 ? wrong : correct;
            };
            test(Check(image,report,contraryVote,running,nullptr,lead)==Status::Complete &&
                report.recovered==std::vector<DWORD>{neighbor} && report.unresolved==std::vector<DWORD>{at} &&
                image.rawSectors[at]==Sector(targetQ),
                "An earlier contrary position vetoes endpoint inference despite later matching rereads");
        }
        for (DWORD at : {0ul,19ul,25ul,49ul}) {
            image=fixture();
            auto correct=packetAt(image,at);
            damage(image,at);
            test(Check(image,report,[&](const Target&,unsigned){return correct;},running)==Status::Complete &&
                report.recovered==std::vector<DWORD>{at} && report.programEdges.empty() && report.reads==2,
                "Two matching valid rereads take priority even without separate lead-out evidence");
        }
        image=fixture();
        const auto bad=damage(image,49);
        RecoveryCheckpoint cp;
        auto open=[&]{return cp.Open(checkpointPath+L"-program",image,50,"Drive",0,24711);};
        RecoveryCheckpointEntry entry;
        entry.lba=49;
        entry.track=2;
        entry.status=CheckpointSectorStatus::Clean;
        entry.subchannelValid=true;
        auto repeat=[&](const Target&,unsigned){return bad;};
        test(open() && cp.WriteSector(49,image.rawSectors[49],entry) && cp.Flush() &&
            Check(image,report,repeat,running,&cp,lead)==Status::Complete && report.programEdges.size()==1,
            "The last audio frame is reconstructed in the checkpoint");
        cp.Close();
        test(open() && cp.WasResumed() && Check(image,report,repeat,running,&cp,lead)==Status::Complete &&
            report.resumedCrcOnly==std::vector<DWORD>{49} && report.programEdges.size()==1 &&
            report.originals.size()==1 && report.originals[0].packet==bad && !report.reads,
            "Resume confirms the lead-out again and preserves the original last Q packet");
        test(Check(image,report,repeat,running,&cp,[]{return 51ul;})==Status::Complete &&
            report.unresolved==std::vector<DWORD>{49} && report.programEdges.empty() &&
            image.rawSectors[49]==Sector(bad),"A changed lead-out revokes the earlier inference");
        cp.Close();
        std::vector<BYTE> restored;
        test(open() && cp.ReadSector(49,restored,entry) && restored==Sector(bad) &&
            !cp.QRepairAt(49) && cp.RemoveFiles(),"The original final packet is durably restored");

        for (auto [target,changed] : {std::pair{25ul,19ul},{19ul,26ul},{49ul,36ul}}) {
            image=fixture();
            auto contrary=packetAt(image,changed);
            if (changed==19) BuildPositionQ(contrary.data(),0,2,0,0,0,6,0,2,19);
            if (changed==26) contrary[5]=0; // repeat zero after INDEX 01
            if (changed==36) contrary[2]=2; // cannot return to INDEX 01 at the end
            SubchannelFillCRC(contrary.data());
            image.rawSectors[changed]=Sector(contrary);
            test(refusedEdge(image,target,lead),
                "A contradictory transition or index outside the local vote window vetoes inference");
            for (bool pair : {false,true}) {
                image=fixture();
                const auto invalid=damage(image,target);
                damage(image,changed);
                bool seeded=open();
                for (auto pos : {target,changed}) {
                    RecoveryCheckpointEntry state;
                    state.lba=pos;
                    state.track=pos<20 ? 1 : 2;
                    state.status=CheckpointSectorStatus::Clean;
                    state.subchannelValid=true;
                    seeded &= cp.WriteSector(pos,image.rawSectors[pos],state);
                }
                auto initial=[&](const Target& t,unsigned)->std::optional<Packet>{
                    if (t.lba==target) return invalid;
                    return {};
                };
                test(seeded && cp.Flush() && Check(image,report,initial,running,&cp,lead)==Status::Complete &&
                    report.recovered==std::vector<DWORD>{target} && report.unresolved==std::vector<DWORD>{changed},
                    "An unavailable distant sector does not count as a contradictory clock");
                cp.Close();
                auto later=[&](const Target& t,unsigned pass)->std::optional<Packet>{
                    if (t.lba==changed && (pair || !pass)) return contrary;
                    return {};
                };
                test(open() && cp.WasResumed() &&
                    cp.ReadSector(target,image.rawSectors[target],entry) &&
                    cp.ReadSector(changed,image.rawSectors[changed],entry) &&
                    Check(image,report,later,running,&cp,lead)==Status::Complete &&
                    report.programEdges.empty() && report.resumedCrcOnly.empty() &&
                    report.recovered.size()==size_t(pair) &&
                    std::find(report.unresolved.begin(),report.unresolved.end(),target)!=report.unresolved.end() &&
                    image.rawSectors[target]==Sector(invalid) &&
                    std::any_of(report.originals.begin(),report.originals.end(),[&](const auto& original){
                        return original.lba==target && original.packet==invalid;}),
                    "One contrary reread or a recovered pair restores the original audio endpoint on resume");
                cp.Close();
                test(open() && cp.ReadSector(target,restored,entry) && restored==Sector(invalid) &&
                    !cp.QRepairAt(target) && cp.RemoveFiles(),"The revoked audio endpoint stays unresolved after reopening");
            }
        }
        image=fixture();
        for (DWORD pos=35;pos<=49;++pos) {
            auto q=packetAt(image,pos);
            q[2]=pos<42 ? 2 : 3;
            SubchannelFillCRC(q.data());
            image.rawSectors[pos]=Sector(q);
        }
        const auto validIndexes=image.rawSectors;
        const auto brokenStart=damage(image,25);
        test(Check(image,report,[&](const Target&,unsigned){return brokenStart;},running)==Status::Complete &&
            report.recovered==std::vector<DWORD>{25} && image.rawSectors==validIndexes,
            "Legitimate INDEX 02 and 03 progression preserves first-sector reconstruction");
        image=fixture();
        auto middle=packetAt(image,36);
        middle[5]=1;
        SubchannelFillCRC(middle.data());
        image.rawSectors[36]=Sector(middle);
        test(refusedEdge(image,49,lead),"An impossible mid-track elapsed clock vetoes the final endpoint");
        // The clock continues from INDEX 01 through all BCD subindexes.
        // Three sectors per index leave just one intact position per side.
        {
            DiscInfo album;
            album.includeSubchannel=true;
            auto& t=album.tracks.emplace_back();
            t.trackNumber=1;
            t.endLBA=296;
            album.leadOutLBA=297;
            for (DWORD at=0;at<297;++at) {
                Packet q{};
                BuildPositionQ(q.data(),0,1,BYTE(1+at/3),0,BYTE(at/75),BYTE(at%75),
                    0,BYTE(2+at/75),BYTE(at%75));
                album.rawSectors.push_back(Sector(q));
            }
            const auto original=album.rawSectors;
            std::vector<DWORD> targets;
            std::vector<Packet> invalid(297);
            for (DWORD at=4;at<297;at+=3) {
                targets.push_back(at);
                invalid[at]=damage(album,at);
            }
            auto identical=[&](const Target& target,unsigned pass)->std::optional<Packet>{
                if (pass==3) return {};
                return invalid[target.lba];
            };
            test(Check(album,report,identical,running)==Status::Complete && report.multiBit==targets &&
                report.crcOnly==targets && report.unresolved.empty() && report.programEdges.empty() &&
                report.pregap.empty() && report.originals.size()==98 && album.rawSectors==original,
                "All INDEX 02 through 99 interiors reconstruct with three reads, preserving PCM and P/R-W");
        }
        auto indexed=[&] {
            auto disc=fixture();
            for (DWORD pos=30;pos<50;++pos) {
                auto q=packetAt(disc,pos);
                q[2]=pos<43 ? 2 : 3;
                SubchannelFillCRC(q.data());
                disc.rawSectors[pos]=Sector(q);
            }
            return disc;
        };
        for (DWORD pos : {30ul,42ul,43ul,49ul}) {
            image=indexed();
            test(refusedEdge(image,pos,lead),"One-sided INDEX 02+ evidence cannot establish a transition or track end");
            auto valid=packetAt(image,pos);
            damage(image,pos);
            test(Check(image,report,[&](const Target&,unsigned){return valid;},running)==Status::Complete &&
                report.recovered==std::vector<DWORD>{pos} && report.crcOnly.empty() && report.reads==2,
                "A matching valid pair can recover a higher-index boundary");
        }
        for (auto pos : {26ul,47ul,48ul}) {
            image=indexed();
            auto q=packetAt(image,pos);
            if (pos==26) q[5]=0;
            else if (pos==47) q[2]=1;
            else q[5]=0x10;
            SubchannelFillCRC(q.data());
            image.rawSectors[pos]=Sector(q);
            test(refusedEdge(image,36,lead),"Distant index regression or elapsed jump blocks subindex reconstruction");
        }
        image=indexed();
        image.tracks[1].qIndexes=QTrackIndexes{20,24};
        test(refusedEdge(image,36,lead),"A subindex cannot override the confirmed INDEX 01 address");
        image=indexed();
        image.tracks[1].isAudio=false;
        test(refusedEdge(image,36,lead),"No higher-index CRC inference on data tracks");
        image=indexed();
        bool protectsPayload=true;
        for (int bit=0;bit<80;++bit) {
            auto q=packetAt(image,36);
            q[bit/8]^=BYTE(1<<(bit%8));
            auto candidate=image;
            candidate.rawSectors[36]=Sector(q);
            protectsPayload &= refusedEdge(candidate,36,lead);
        }
        test(protectsPayload,"All 80 payload bits must match the higher-index timeline");
        auto invalid=damage(image,36);
        for (bool disagree : {false,true}) {
            test(Check(image,report,[&](const Target&,unsigned pass)->std::optional<Packet>{
                if (pass<2) return invalid;
                if (!disagree) return {};
                auto other=invalid;
                if (pass==3) other[11]^=2;
                return other;
            },running)==Status::Complete && report.unresolved==std::vector<DWORD>{36},
                "Two identical bad reads or a dissenting fourth read cannot reconstruct a subindex");
        }
        for (DWORD at=31;at<36;++at) {
            Packet meta{};
            EncodeMCN(meta.data(),"0075677229726",BYTE(at));
            image.rawSectors[at]=Sector(meta);
        }
        const auto cleanLeft=packetAt(image,30);
        auto repeatIndex=[&](const Target& target,unsigned){return target.lba==36 ? invalid : cleanLeft;};
        auto sparse=image;
        test(Check(sparse,report,repeatIndex,running)==Status::Complete && report.multiBit==std::vector<DWORD>{36},
            "Metadata can separate a higher-index repair from its sixth-sector vote");
        damage(image,30);
        test(Check(image,report,repeatIndex,running)==Status::Complete && report.recovered==std::vector<DWORD>{30} &&
            report.unresolved==std::vector<DWORD>{36},"A reread repair cannot supply a subindex vote");
        image=indexed();
        invalid=damage(image,36);
        damage(image,27);
        auto wrong=packetAt(indexed(),27);
        wrong[2]=3;
        SubchannelFillCRC(wrong.data());
        auto fresh=packetAt(indexed(),27);
        test(Check(image,report,[&](const Target& t,unsigned pass){
            return t.lba==36 ? invalid : pass ? fresh : wrong;
        },running)==Status::Complete && report.recovered==std::vector<DWORD>{27} &&
            report.unresolved==std::vector<DWORD>{36},"A distant contrary vote survives a later valid pair");
        // A contradictory position must survive both an unresolved
        // neighboring read and a later pair that restores that neighbor.
        for (bool pair : {false,true}) {
            image=indexed();
            invalid=damage(image,36);
            damage(image,27);
            auto seed=[&](DWORD at) {
                RecoveryCheckpointEntry state;
                state.track=2;
                state.lba=at;
                state.status=CheckpointSectorStatus::Clean;
                state.subchannelValid=true;
                return cp.WriteSector(at,image.rawSectors[at],state);
            };
            auto conflict=[&](const Target& target,unsigned pass)->std::optional<Packet>{
                if (target.lba==36) return invalid;
                if (!pass) return wrong;
                if (pair) return fresh;
                return {};
            };
            test(open() && seed(27) && seed(36) && cp.Flush() &&
                Check(image,report,conflict,running,&cp)==Status::Complete &&
                report.subindexes.empty() && !report.unresolved.empty() && report.unresolved.back()==36 &&
                report.recovered.size()==size_t(pair),"Contrary position blocks the first subindex repair");
            cp.Close();
            auto retry=[&](const Target& target,unsigned pass)->std::optional<Packet>{
                if (target.lba==36) return invalid;
                if (!pass) return wrong;
                return {};
            };
            test(open() && cp.WasResumed() && cp.ReadSector(27,image.rawSectors[27],entry) &&
                entry.qVotes==std::vector<Packet>{wrong} && cp.ReadSector(36,image.rawSectors[36],entry) &&
                Check(image,report,retry,running,&cp)==Status::Complete &&
                report.recovered.empty() && report.subindexes.empty() && !report.unresolved.empty() && report.unresolved.back()==36 &&
                report.reads==(pair ? 4u : 8u) && image.rawSectors[36]==Sector(invalid),
                "A historical vote vetoes on restart but never supplies a second matching reread");
            const auto stateFile=cp.StatePath();
            cp.Close();
            {
                std::fstream file(std::filesystem::path(stateFile),std::ios::binary|std::ios::in|std::ios::out);
                // A second, superseded observation can leave unused space
                // at EOF. Corrupt the actual retained position instead.
                const std::vector<BYTE> data(std::istreambuf_iterator<char>(file), {});
                const auto found=std::search(data.begin(),data.end(),wrong.begin(),wrong.end());
                if (found!=data.end()) {
                    file.clear();
                    file.seekp(found-data.begin());
                    file.put(char(wrong.front()^1));
                }
            }
            const bool isolated=open() && cp.WasResumed() && !cp.HasSector(27) && cp.HasSector(36);
            test(cp.RemoveFiles() && isolated,
                "Damaged stored Q evidence invalidates only its own checkpoint sector");
        }
        image=fixture(25,25,20);
        auto displaced=indexed();
        for (DWORD at=30;at<50;++at) image.rawSectors[at]=displaced.rawSectors[at];
        auto earlyProgram=packetAt(image,24);
        earlyProgram[1]=2;
        earlyProgram[2]=2;
        SubchannelFillCRC(earlyProgram.data());
        image.rawSectors[24]=Sector(earlyProgram);
        test(refusedEdge(image,36,lead),"A displaced gapless INDEX 01 cannot follow its own INDEX 02");
        for (DWORD at : {20u,24u}) {
            image=indexed();
            auto early=packetAt(image,at);
            early[2]=2;
            SubchannelFillCRC(early.data());
            image.rawSectors[at]=Sector(early);
            test(refusedEdge(image,36,lead),"An INDEX 02 packet before INDEX 01 vetoes later reconstruction");
            image=indexed();
            invalid=damage(image,36);
            damage(image,at);
            test(Check(image,report,[&](const Target& target,unsigned pass)->std::optional<Packet>{
                if (target.lba==36) return invalid;
                if (!pass) return early;
                return {};
            },running)==Status::Complete && report.subindexes.empty() && !report.unresolved.empty() && report.unresolved.back()==36,
                "A single valid contrary reread inside the captured pregap also vetoes INDEX 02");
        }
        image=indexed();
        invalid=damage(image,36);
        entry={};
        entry.track=2;
        entry.lba=36;
        entry.status=CheckpointSectorStatus::Clean;
        entry.subchannelValid=true;
        test(open() && cp.WriteSector(36,image.rawSectors[36],entry) && cp.Flush() &&
            Check(image,report,repeatIndex,running,&cp)==Status::Complete &&
            report.multiBit==std::vector<DWORD>{36},"Checkpoint a higher-index CRC inference");
        cp.Close();
        test(open() && cp.WasResumed() && cp.ReadSector(36,image.rawSectors[36],entry) &&
            Check(image,report,repeatIndex,running,&cp)==Status::Complete && report.reads==0 &&
            report.resumedMultiBit==std::vector<DWORD>{36} && report.originals.size()==1 &&
            report.originals.front().packet==invalid,"Reopen and verify a higher-index repair with its original packet");
        image.rawSectors[27]=Sector(wrong);
        test(Check(image,report,repeatIndex,running,&cp)==Status::Complete &&
            report.unresolved==std::vector<DWORD>{36} && image.rawSectors[36]==Sector(invalid),
            "A newly contradictory distant index revokes a checkpoint reconstruction");
        cp.Close();
        test(open() && cp.ReadSector(36,restored,entry) && restored==Sector(invalid) &&
            !cp.QRepairAt(36) && cp.RemoveFiles(),"Revocation restores the original higher-index packet on disk");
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
        disc.rawSectors.front() == Sector(clean), "A late valid pair succeeds on the fourth pass");
    test(sequence({corrupt, corrupt, clean, std::nullopt}) && report.recovered.empty() &&
        disc.rawSectors.front() == Sector(corrupt), "One good reread cannot authorize Q replacement");
    const auto displaced = Position(lba + 1);
    test(sequence({displaced, displaced, displaced, displaced}) && report.unresolved.size() == 1 &&
        disc.rawSectors.front() == Sector(corrupt), "Matching Q from a neighboring LBA cannot repair the target");
    std::ostringstream log;
    report.passSpeeds={"pass 1 | actual read speed 16.0x (2823 kB/s)"};
    report.Write(log);
    test(log.str().find("# Q CRC recovery pass 1 | actual read speed 16.0x (2823 kB/s)") != std::string::npos,
        "Q text report retains per-pass readback for the copy and recovery logs");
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
    test(PlanRates({3528, 2117, 2823, 4234, 2117, 1764, 5645}, 5645, 0) ==
        std::vector<WORD>{3528, 2823, 2117, 1764},
        "Q recovery keeps four distinct slowest supported read rates in descending order");
    test(PlanRates({0, CD_SPEED_MAX, 2823, 1764, 4234}, 4234, 16) ==
        std::vector<WORD>{2823, 1764} && PlanRates({1764, 4234}, 2823, 0) == std::vector<WORD>{1764},
        "Q recovery respects the configured cap, starting speed and rounded kB/s values");
    test(PlanRates({1764}, 4234, 4).empty() && PlanRates({}, 1764, 0).empty() &&
        PlanRates({1764}, CD_SPEED_MAX, 0).empty() && PlanRates({1764}, 0, 0).empty(),
        "No invented speed when read rates or the starting setting are unavailable or out of range");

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
