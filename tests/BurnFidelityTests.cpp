#define NOMINMAX
#include "BurnFidelity.h"
#include "BurnVerification.h"
#include "WriteDiscInternal.h"
#include "BurnSource.h"
#include "BlankDiscPrompt.h"
#include <map>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <iostream>
#include <random>
#include <tuple>

namespace {
using namespace BurnFidelity;
Image Example() {
    Image im;
    im.sectors = 250;
    im.tracks = {{1, 2, 0}, {2, 50, 50}, {3, 100, 95}, {4, 150, 150}, {5, 200, 200}};
    im.sub.resize(im.sectors);
    for (DWORD i = 0; i < im.sectors; ++i) {
        int track = i >= 200 ? 5 : i >= 150 ? 4 : i >= 95 ? 3 : i >= 53 ? 2 : 1;
        DWORD start = track == 1 ? 2 : track == 2 ? 55 : track == 3 ? 99 : track == 4 ? 153 : 200;
        DWORD rel = i < start ? start - i : i - start;
        Q q{};
        BuildPositionQ(q.data(), 0, BYTE(track), BYTE(i >= start), 0, BYTE(rel/75), BYTE(rel%75),
            0, BYTE(2+i/75), BYTE(i%75));
        if (i == 3 || i == 22 || i == 43 || i == 151) EncodeMCN(q.data(), "0075677229726", BYTE(i%75));
        im.sub[i].fill(BYTE((i & 63) | (i < start ? 128 : 0)));
        Overlay(im.sub[i], q);
    }
    return im;
}

// Two tracks with a ten-frame countdown at LBA 1000. The long programs
// let a later index extend beyond the entire metadata search window.
Image BoundaryImage() {
    Image im;
    im.sectors = 2200;
    im.tracks = {{1,0,0},{2,1010,1000}};
    im.sub.resize(im.sectors);
    for (DWORD at=0; at<im.sectors; ++at) {
        const bool gap = at>=1000 && at<1010;
        const DWORD rel = at<1000 ? at : gap ? 1010-at : at-1010;
        Q q{};
        BuildPositionQ(q.data(),0,at<1000 ? 1 : 2,gap ? 0 : 1,0,BYTE(rel/75),BYTE(rel%75),
            0,BYTE((at+150)/75),BYTE(at%75));
        im.sub[at].fill(BYTE((at&63) | (gap ? 128 : 0)));
        Overlay(im.sub[at],q);
    }
    return im;
}

void PutIsrc(Image& im, DWORD at, const char* code) {
    Q q{};
    EncodeISRC(q.data(),code,BYTE(at%75));
    Overlay(im.sub[at],q);
}

void SetRelative(Image& im, DWORD at, BYTE frames, BYTE newGapTrack=0) {
    auto q=Extract(im.sub[at]);
    if (newGapTrack) {
        q[1]=BinToBcd(newGapTrack);
        q[2]=0;
    }
    q[3]=q[4]=0;
    q[5]=BinToBcd(frames);
    SubchannelFillCRC(q.data());
    Overlay(im.sub[at],q);
}

void SetIndex(Image& im, DWORD first, DWORD end, BYTE index) {
    for (DWORD i=first; i<end; ++i) {
        auto q=Extract(im.sub[i]);
        q[2]=BinToBcd(index);
        SubchannelFillCRC(q.data());
        Overlay(im.sub[i],q);
    }
}

std::vector<std::string> Isrcs(const Image& im, DWORD first, DWORD end) {
    std::vector<std::string> codes;
    for (DWORD at=first; at<end; ++at) {
        const auto q=Extract(im.sub[at]);
        if ((q[0]&15)==3) codes.push_back(PregapCrc::DecodeQMetadata(q).value_or("invalid"));
    }
    return codes;
}

std::optional<Point> ReadPosition(const Image& image, DWORD at) {
    if (at >= image.sectors) return {};
    const auto q = Extract(image.Subcode(Program + at));
    if (!Valid(q)) return {};
    if ((q[0] & 15) != 1) return Point::Marker(QEvidence::MatchingMetadata);
    return Point{BcdToBin(q[1]), BcdToBin(q[2]),
        BcdToBin(q[3])*4500+BcdToBin(q[4])*75+BcdToBin(q[5]),
        QEvidence::Position, BYTE(q[0]>>4)};
}

bool PlaybackMatches(const Image& played, const Image& archive) {
    if (!played.ready || played.sectors != archive.sectors || played.Bytes() != archive.Bytes())
        return false;
    std::map<std::string,int> ids;
    size_t current = 0;
    for (DWORD at = 0; at < played.sectors; ++at) {
        if (current+1 < played.tracks.size() && at == played.Expected(played.tracks[current+1]).edge) ++current;
        const auto& t = played.tracks[current];
        const bool pause = at < t.toc;
        const auto raw = played.Subcode(Program+at);
        for (size_t i = 0; i < raw.size(); ++i)
            if (bool(raw[i] & 128) != pause || ((raw[i] ^ archive.sub[at][i]) & 63)) return false;
        const auto before = Extract(archive.sub[at]);
        const auto after = Extract(raw);
        if (!Valid(after) || after[9] != BinToBcd(BYTE(at % 75))) return false;
        if (const auto id = PregapCrc::DecodeQMetadata(before)) ++ids[*id];
        if (const auto id = PregapCrc::DecodeQMetadata(after)) { --ids[*id]; continue; }
        const auto p = ReadPosition(played, at);
        if (!p || p->track != t.number || (p->index == 0) != pause ||
            p->relative != std::abs(int(t.toc)-int(at)) ||
            BcdToBin(after[7])*4500+BcdToBin(after[8])*75+BcdToBin(after[9]) != int(at)+150)
            return false;
    }
    return std::all_of(ids.begin(),ids.end(),[](const auto& pair){return pair.second == 0;});
}
}

int RunBurnFidelityTests() {
    using namespace BurnFidelity;
    int failures = 0;
    auto test = [&](bool ok, const char* msg) {
        std::cout << (ok ? "[PASS] " : "[FAIL] ") << msg << '\n';
        if (!ok) ++failures;
    };
    auto running = [] { return false; };
    auto im = Example();
    im.mode = BurnMode::Archival;
    auto original = im.sub;
    im.sub[95][67] ^= 0x40;
    im.sub[22][34] ^= 0x40;
    test(im.Analyze(running) && im.repaired == 2 && im.sub == original,
        "position and repeated MCN repairs restore Q without changing P or R-W");
    test(im.Changes() == "T2 2->0 (Q start -5), T3 4->5 (Q start +1), T4 3->0 (Q start -3)",
        "SAO warning identifies all incompatible gaps and exact Q shifts");
    auto bad = Example();
    bad.sub[95][67] ^= 0x40;
    bad.sub[95][68] ^= 0x40;
    test(!bad.Analyze(running) && !bad.ready, "ambiguous damage disables automatic raw writing");
    {
        auto saved = Example();
        saved.mode = BurnMode::RawAsSaved;
        saved.sub[95][67] ^= 0x40;
        saved.sub[95][68] ^= 0x40; // unrepairable
        saved.sub[22][34] ^= 0x40; // repairable in archival mode
        const auto savedBytes = saved.sub;
        const auto pcm = [](DWORD, DWORD, BYTE* data) { std::fill_n(data, AUDIO_SECTOR_SIZE, BYTE(0x33)); return true; };
        std::array<BYTE, Stride> buffer{};
        auto render = [&](DWORD sector) {
            return Render(saved, ULONGLONG(Program + sector)*Stride, buffer.data(), Stride, pcm);
        };
        const auto accept = [](const std::string&) { return true; };
        std::string message;
        test(saved.Analyze(running) && !saved.ready && !saved.CanWriteRaw() && !render(95) &&
            !saved.ConfirmAsSaved([&](const std::string& msg){ message=msg; return false; }) &&
            message.find("SUB: 2") != std::string::npos && !saved.CanWriteRaw() &&
            !AllowSAO(saved, false, accept), "As-saved writing needs consent and reports both damaged Q packets");
        test(saved.ConfirmAsSaved(accept) && saved.CanWriteRaw() && !saved.ready &&
            !saved.repaired && saved.sub == savedBytes && AllowSAO(saved, false, {}),
            "Explicit raw mode preserves repairable and unrepairable packets without certification");
        for (DWORD sector : {22ul, 95ul}) {
            test(render(sector) && buffer[0] == 0x33 &&
                std::equal(savedBytes[sector].begin(), savedBytes[sector].end(), buffer.begin()+AUDIO_SECTOR_SIZE),
                "DAO-96 stream includes every original P-W symbol at the damaged sector");
        }
        int asked=0;
        test(!AllowSAO(saved, true, [&](const std::string& msg){ ++asked; message=msg; return false; }) &&
            asked==1 && message.find("SAO")!=std::string::npos && message.find("cannot be preserved")!=std::string::npos &&
            AllowSAO(saved, true, accept), "Unavailable raw recorder asks before SAO and honors either choice");
        const auto matched = Match::Same;
        for (bool raw : {false,true})
            test(ReadbackResult(saved,raw,matched,matched,matched,matched,{matched})==Recording::Inconclusive &&
                ReadbackResult(saved,raw,matched,matched,matched,matched,{Match::Different})==Recording::Differences,
                "As-saved and SAO readback report differences but cannot certify the capture");
        test(!saved.Analyze([]{return true;}) && !saved.CanWriteRaw() &&
            !saved.ConfirmAsSaved(accept), "Cancelled reinspection clears raw approval");
        saved.sub.pop_back();
        test(!saved.Analyze(running) && !saved.ConfirmAsSaved(accept), "Raw override rejects truncated SUB");
        saved.sub = savedBytes;
        saved.tracks.back().toc = saved.sectors;
        test(!saved.Analyze(running) && !saved.ConfirmAsSaved(accept), "Raw override rejects out-of-bounds CUE");
    }
    {
        int prompts=0;
        const auto decline=[&](const std::string&) {
            ++prompts;
            return false;
        };
        Image cueOnly;
        test(AllowSAO(cueOnly,false,decline) && AllowSAO(im,false,decline) && prompts==0,
            "CUE-only and valid raw sources need no fallback consent at preflight");
        test(!AllowSAO(im,true,decline) && prompts==1 && !AllowSAO(bad,false,{}),
            "Unavailable raw recorder and damaged sources require explicit SAO approval");
        bad.mode=BurnMode::Archival;
        bad.reason="unconfirmed Q damage at LBA 52834";
        std::string notice;
        test(!AllowSAO(bad,false,[&](const auto& msg){notice=msg; return false;}) &&
            notice.find("52834")!=std::string::npos && notice.find("archival")!=std::string::npos &&
            notice.find("SAO")!=std::string::npos && AllowSAO(bad,false,[](const auto&){return true;}),
            "Damaged archival source explains the exact LBA and stops unless SAO is accepted");
    }
    bad = Example();
    bad.sub[154][42] ^= 0x40;
    bad.sub[158][53] ^= 0x40;
    bad.sub[158][54] ^= 0x40;
    auto damaged = bad.sub;
    test(!bad.Analyze(running) && bad.sub==damaged, "no partial repair when later evidence is unreliable");
    bad = Example();
    bad.sub.pop_back();
    test(!bad.Analyze(running), "short SUB rejected");
    bad = Example();
    bad.sub[50] = bad.sub[49];
    test(!bad.Analyze(running), "wrong absolute clock rejected");
    bad = Example();
    bad.sub[53][50] ^= 0x40;
    test(!bad.Analyze(running), "no repair when a short gap lacks corroboration");

    const auto same = Match::Same, diff = Match::Different, unknown = Match::Unknown;
    const Audio exact{same}, shifted{same,667}, failedAudio{diff,0,50};
    {
        using DiscAdvice::Action;
        test(ReadbackAdvice(Recording::Inconclusive,false,false,false).action==Action::Test &&
            ReadbackAdvice(Recording::Inconclusive,false,false,true).action==Action::None,
            "Unavailable recorder or readiness timeout needs testing, cancellation stays quiet");
        Image expected;
        expected.sectors=250;
        expected.tracks={{1,0,0},{2,100,100}};
        BYTE toc[32]={0,26,1,2, 0,0x10,1,0,0,0,0,0, 0,0x10,2,0,0,0,0,100,
            0,0x10,0xaa,0,0,0,0,250};
        auto parse=[&](size_t length=28){return RecordedTOC::Parse(expected,toc,length,false);};
        auto action=[&](Match layout) {
            return ReadbackAdvice(Verdict(layout,same,same,exact,true),layout==diff,false).action;
        };
        const auto match=parse();
        test(match.status==same && action(match.RecheckedWith(parse()))==Action::None,
            "A matching formatted TOC needs no recommendation");
        toc[1]=2;
        const auto header=parse(4);
        toc[1]=26;
        test(header.status==unknown && action(header.RecheckedWith(header))==Action::Test &&
            parse(27).status==unknown && parse(3).status==unknown,
            "Repeated header-only or truncated TOCs cannot establish a layout change");
        toc[22]=3;
        const auto noLeadOut=parse();
        toc[22]=0xaa;
        toc[19]=0;
        test(noLeadOut.status==unknown && parse().status==unknown,
            "Reject a missing lead-out and non-increasing recorded track starts");
        toc[19]=101;
        const auto moved=parse();
        toc[30]=0xff;
        test(moved.status==diff && action(moved.RecheckedWith(parse(sizeof(toc))))==Action::Replace,
            "Two matching changed layouts confirm a TOC difference regardless of trailing padding");
        auto advice=ReadbackAdvice(Recording::Differences,true,false);
        advice.matchedSource=true;
        DescribeRecordedTOC(advice,expected,moved,moved.RecheckedWith(parse()),false);
        test(advice.matchedSource && advice.timingWarning && advice.starts.Tracks()==std::vector<int>{2} &&
            advice.starts.items.front().shift==1,"Readback retains audio agreement and names the changed start");
        {
            BYTE shortened[]={0,18,1,1, 0,0x10,1,0,0,0,0,0, 0,0x10,0xaa,0,0,0,0,250};
            auto reread=[&]{return RecordedTOC::Parse(expected,shortened,sizeof(shortened),false);};
            const auto omitted=reread();
            DiscAdvice::Recommendation defect;
            DescribeRecordedTOC(defect,expected,omitted,omitted.RecheckedWith(match),false);
            test(defect.starts.missing.empty() && !defect.confirmedTimingDifference,
                "One shortened TOC cannot establish a missing track");
            DescribeRecordedTOC(defect,expected,omitted,omitted.RecheckedWith(reread()),false);
            DescribeRecordedTrack(defect,expected.tracks[1],{diff,diff,diff,unknown});
            DiscAdvice::Starts later;
            later.Add({2,DiscAdvice::Priority::Recovered,"recovered Q"});
            defect.starts.Merge(later);
            std::ostringstream log;
            defect.Print(log);
            test(defect.confirmedTimingDifference && defect.timingWarning &&
                defect.starts.missing==std::vector<int>{2} && defect.starts.Tracks().empty() &&
                log.str().find("Track 2 is missing from the recorded TOC")!=std::string::npos &&
                log.str().find("regular CD player")==std::string::npos,
                "Repeated TOC omission remains a recording defect after boundary and Q checks");
        }
        auto control=moved;
        control.mismatch[19]=100;
        control.mismatch[13]|=4;
        advice={};
        DescribeRecordedTOC(advice,expected,control,control.RecheckedWith(control),false);
        test(advice.controlDifference && !advice.timingWarning && advice.starts.items.empty(),
            "Track control alone is not a timing change");
        auto planned=expected;
        planned.playbackPlanned=true;
        planned.tracks[1].playbackEdge=85;
        planned.tracks[1].cueEdge=90;
        planned.tracks[1].edge=92;
        planned.tracks[1].index01=102;
        for (bool raw:{true,false}) {
            advice={};
            DescribeRecordedTrack(advice,planned.Expected(planned.tracks[1],raw),{diff,diff,diff,unknown});
            test(advice.confirmedTimingDifference && advice.starts.items.size()==2 &&
                std::any_of(advice.starts.items.begin(),advice.starts.items.end(),[](auto& s){return s.first==85;}) &&
                std::any_of(advice.starts.items.begin(),advice.starts.items.end(),[](auto& s){return s.first==100;}),
                "Playback warnings name the generated pause and program start, independent of the capture");
        }
        advice={};
        DescribeRecordedTrack(advice,expected.tracks[1],{diff,diff,diff,unknown});
        test(advice.starts.items.size()==1 && advice.starts.items.front().cause.find("INDEX 01")!=std::string::npos,
            "A shifted zero gap does not invent another pause address");
        advice={};
        DescribeRecordedTrack(advice,planned.tracks[1],{same,same,diff,same});
        test(advice.timingWarning && !advice.confirmedTimingDifference && advice.starts.items.front().first==100,
            "Preserved captured timing can differ from the TOC without indicating a new recording defect");
        toc[19]=102;
        test(action(moved.RecheckedWith(parse()))==Action::Test &&
            action(moved.RecheckedWith({}))==Action::Test &&
            action(match.RecheckedWith(moved))==Action::Test &&
            action(moved.RecheckedWith(match))==Action::Test,
            "Failed or conflicting TOC rechecks cannot recommend replacement");
    }
    using WriteDiscInternal::WriteMethod;
    {
        auto saved = Example();
        saved.mode = BurnMode::RawAsSaved;
        const auto accept = [](const std::string&) { return true; };
        const auto read = [&](DWORD at) { return ReadPosition(saved, at); };
        test(saved.Analyze(running) && saved.ConfirmAsSaved(accept) && !saved.ready &&
            saved.sub == original && saved.tracks[1].index01 == 55 && saved.tracks[1].edge == 53,
            "As-saved analysis retains original Q and independently finds a shifted track start");
        const auto raw = CheckTrackQ(saved,1,same,read,true);
        test(raw.gap==same && raw.index==same && raw.captured==same && raw.timing==diff &&
            EvaluateReadback(saved,WriteMethod::RawPW,same,raw,exact)==Recording::Inconclusive &&
            IncompleteReadback(saved,WriteMethod::RawPW,same,{raw},unknown)==Recording::Inconclusive,
            "Faithful as-saved timing can differ from CUE without a false difference or certification");
        auto altered = CheckTrackQ(saved,1,same,[&](DWORD at) {
            auto point = read(at);
            if (at==56 && point) ++point->relative;
            return point;
        },true);
        test(altered.captured==diff &&
            EvaluateReadback(saved,WriteMethod::RawPW,same,altered,exact)==Recording::Differences &&
            IncompleteReadback(saved,WriteMethod::RawPW,same,{altered},unknown)==Recording::Differences,
            "A changed elapsed clock in the saved Q survives both complete and cancelled verification");
        const auto generated = CheckTrackQ(saved,1,same,[](DWORD at)->std::optional<Point> {
            if (at<50) return Point{1,1,int(at)-2};
            return Point{2,1,int(at)-50};
        },false);
        test(generated.gap==same && generated.index==same && generated.timing==same &&
            generated.captured==unknown &&
            EvaluateReadback(saved,WriteMethod::SAO,same,generated,exact)==Recording::Inconclusive &&
            EvaluateReadback(saved,WriteMethod::SAO,same,raw,exact)==Recording::Differences,
            "As-saved fallback verifies the generated CUE layout instead of the displaced raw boundary");

        saved.sub[55][67] ^= 0x40;
        const auto damagedStart = saved.sub;
        test(saved.Analyze(running) && saved.ConfirmAsSaved(accept) && saved.sub==damagedStart &&
            !saved.tracks[1].knownStart && saved.tracks[2].knownStart &&
            CheckTrackQ(saved,1,same,read,true).index==unknown,
            "A repairable CRC at as-saved INDEX 01 remains unknown without disturbing other tracks");
        saved = Example();
        saved.mode = BurnMode::RawAsSaved;
        saved.sub[56][67] ^= 0x40;
        const auto missing = saved.sub;
        test(saved.Analyze(running) && saved.sub==missing && !saved.tracks[1].knownStart,
            "A bad as-saved CRC cannot corroborate the preceding start");

        saved.sub = original;
        saved.sub[57][67] ^= 0x40;
        const auto intactRead = [&](DWORD at) { return ReadPosition(im,at); };
        test(saved.Analyze(running) && saved.tracks[1].knownStart &&
            CheckTrackQ(saved,1,same,intactRead,true).captured==unknown,
            "An intact readback cannot validate a damaged supporting Q packet from the saved capture");

        saved.sub = original;
        Q catalog{}, changedCatalog{};
        EncodeMCN(catalog.data(),"0075677229726",57);
        EncodeMCN(changedCatalog.data(),"0075677229733",57);
        Overlay(saved.sub[57],catalog);
        auto catalogCheck = [&](const Q& packet) {
            std::ostringstream details;
            ReadbackRetries reader(details);
            return CheckTrackQ(saved,1,same,[&](DWORD at) {
                if (at!=57) return read(at);
                return reader.Position(saved,at,[&](DWORD,DWORD,ReadbackRetries::Mode,
                    ScsiDrive::PregapReadStats& stats,bool) {
                    stats.trace.present = true;
                    stats.trace.bytes = packet;
                    return std::vector<ScsiDrive::QPosition>{};
                });
            },true);
        };
        test(saved.Analyze(running) && saved.ConfirmAsSaved(accept) && catalogCheck(catalog).captured==same &&
            EvaluateReadback(saved,WriteMethod::RawPW,same,catalogCheck(changedCatalog),exact)==Recording::Differences,
            "As-saved raw readback distinguishes matching and changed catalog packets at a shifted boundary");
    }
    {
        auto saved = BoundaryImage();
        saved.mode = BurnMode::RawAsSaved;
        const auto approve = [](const std::string&) { return true; };
        auto put = [&](DWORD at, BYTE track, BYTE flags) {
            auto q = Extract(saved.sub[at]);
            q[0] = BYTE(1 | (flags << 4));
            q[1] = track;
            SubchannelFillCRC(q.data());
            Overlay(saved.sub[at],q);
        };
        put(10,2,1);
        put(1010,2,1);
        const auto bytes = saved.sub;
        const auto lead = [&] { return Extract(saved.Subcode(12)); };
        test(saved.Analyze(running) && saved.ConfirmAsSaved(approve) && saved.sub==bytes &&
            lead()[2]==2 && (lead()[0]>>4)==0,
            "Misplaced and isolated CRC-valid PRE flags cannot change the as-saved lead-in");
        for (DWORD at=1011; at<saved.sectors; ++at) put(at,2,2);
        BYTE toc[28]={0,26,1,2,0,0x10,1,0,0,0,0,0,0,0x10,2,0,0,0,3,242,0,0x10,0xaa,0,0,0,8,152};
        test(saved.Analyze(running) && saved.ConfirmAsSaved(approve) && (lead()[0]>>4)==2 &&
            !SameTOC(saved,toc,sizeof(toc)) && SameTOC(saved,toc,sizeof(toc),false),
            "Corroborated flags reach the as-saved TOC and only raw readback checks them");
        toc[13] |= 2;
        test(SameTOC(saved,toc,sizeof(toc)), "Matching as-saved lead-in flags pass readback");
        for (DWORD at=1011; at<saved.sectors; ++at) saved.sub[at].fill(0);
        test(saved.Analyze(running) && (lead()[0]>>4)==0 && saved.reason.find("T2")!=std::string::npos,
            "A lone in-track vote and an out-of-track duplicate cannot authorize pre-emphasis");
        saved.sub = bytes;
        for (DWORD at=1014; at<saved.sectors; ++at) saved.sub[at].fill(0);
        put(1011,2,2);
        put(1012,2,1);
        put(1013,2,2);
        test(saved.Analyze(running) && (lead()[0]>>4)==0 && saved.reason.find("T2")!=std::string::npos,
            "Evenly divided program flags fall back to default audio with a track warning");
    }
    {
        auto source = BoundaryImage();
        source.mode = BurnMode::Archival;
        source.sub[1500].fill(0);
        test(!source.Analyze(running) && source.partial, "Damaged archive has only partial timing evidence");
        const auto frozen = CheckTrackQ(source,1,same,[&](DWORD at) {
            auto point = ReadPosition(source,at);
            if (at==1009 && point) point->relative=10;
            return point;
        },false);
        test(frozen.gap==same && frozen.index==same && frozen.timing==diff && frozen.captured==unknown &&
            EvaluateReadback(source,WriteMethod::SAO,same,frozen,exact)==Recording::Differences &&
            IncompleteReadback(source,WriteMethod::SAO,same,{frozen},unknown)==Recording::Differences &&
            IncompleteReadback(source,WriteMethod::RawPW,same,{frozen},unknown)==Recording::Inconclusive,
            "Cancelling after an SAO countdown mismatch retains the difference against the written CUE");
        test(IncompleteReadback(source,WriteMethod::SAO,same,{{same,same,same,diff}},unknown)==Recording::Differences &&
            IncompleteReadback(source,WriteMethod::SAO,same,{{same,same,same,unknown}},same)==Recording::Inconclusive,
            "Cancelled SAO retains contrary source evidence and cannot upgrade incomplete checks");
    }
    {
        // The saved Q clock lags three frames just before INDEX 01.
        // The SAO writer used the CUE; the drive generated a fresh countdown.
        auto lagged = BoundaryImage();
        lagged.mode = BurnMode::Archival;
        lagged.sub[1009] = lagged.sub[1006];
        test(!lagged.Analyze(running) && lagged.partial && lagged.tracks[1].knownStart &&
            !lagged.tracks[1].exactEdge && lagged.Expected(lagged.tracks[1],false).edge == 1000,
            "A displaced source Q clock cannot hide a written SAO boundary");
        for (const auto& [number, prior, edge, start] : std::array{
                std::array<DWORD,4>{16,228382,238362,238475},
                std::array<DWORD,4>{17,238475,262475,262627},
                std::array<DWORD,4>{18,262627,276897,277147},
                std::array<DWORD,4>{19,277147,287137,287475}}) {
            Image source;
            source.mode = BurnMode::Archival;
            source.partial = true;
            source.sectors = 299110;
            source.tracks = {{int(number)-1,prior,prior},{int(number),start,edge}};
            auto& track = source.tracks[1];
            track.exactEdge = false;
            track.edge = start;
            bool sampled = false;
            auto observed = [&](DWORD at)->std::optional<Point> {
                if (at == edge-1) sampled = true;
                if (at < edge) return Point{int(number)-1,1,int(at-prior)};
                if (at < start) return Point{int(number),0,int(start-at)};
                return Point{int(number),1,int(at-start)};
            };
            const auto rawCheck = CheckTrackQ(source,1,same,observed,true);
            const auto recorded = CheckTrackQ(source,1,same,observed,false);
            test(rawCheck.gap==unknown && sampled && recorded.gap==same && recorded.index==same &&
                recorded.timing==same && recorded.captured==unknown && !track.exactEdge &&
                UnconfirmedPregaps(source,{{same,same,same,unknown},recorded},false).empty(),
                "SAO verifies both sides of a 19-track CUE gap independently of incomplete captured Q");
            auto missing = CheckTrackQ(source,1,same,[&](DWORD at) {
                return at == edge-1 ? std::nullopt : observed(at);
            },false);
            test(missing.gap==unknown && missing.timing==same &&
                ArchivalSaoResult(same,missing.gap,same,same,unknown,exact)==Recording::Inconclusive,
                "A matching countdown alone cannot prove the missing preceding position");
            missing.Update(recorded);
            const auto contradiction = CheckTrackQ(source,1,same,[&](DWORD at)->std::optional<Point>{
                if (at == edge-1) return Point{int(number),0,int(start-at)};
                return observed(at);
            },false);
            test(missing.gap==same && contradiction.gap==diff,
                "SAO recheck accepts a recovered predecessor and rejects a longer recorded pause");
        }
        const auto result = ArchivalSaoResult(same,same,same,same,unknown,exact);
        test(result==Recording::SaoLayoutMatch && RecordingOutcome(result)==5 &&
            CompletionOutcome(RecordingOutcome(result),true)==5 &&
            WithDatabase(result,Database::Verified)==result &&
            WithDatabase(result,Database::Mismatch)==Recording::ReferenceMismatch,
            "A matching SAO recording reports layout and audio separately from archive preservation");
        test(ArchivalSaoResult(same,same,same,same,diff,exact)==Recording::Differences &&
            ArchivalSaoResult(same,same,same,diff,unknown,exact)==Recording::Differences &&
            ArchivalSaoResult(same,same,same,same,unknown,failedAudio)==Recording::Differences &&
            ArchivalSaoResult(same,same,same,unknown,unknown,exact)==Recording::Inconclusive,
            "SAO never conceals contrary timing, metadata, audio or missing clock evidence");
    }
    test(Verdict(same,same,same,exact,true)==Recording::Verified &&
        RecordingOutcome(Recording::Verified)==0 && RecordingOutcome(Recording::Simulated)==0,
        "exact verification and successful simulation complete normally");
    test(Verdict(diff,same,same,exact,true)==Recording::Differences &&
        Verdict(same,diff,same,exact,true)==Recording::Differences &&
        Verdict(same,same,diff,exact,true)==Recording::Differences &&
        Verdict(same,same,same,failedAudio,true)==Recording::Differences &&
        Verdict(unknown,same,diff,shifted,false)==Recording::Differences,
        "known TOC, gap, Q or audio differences win over incomplete evidence");
    test(Verdict(unknown,same,same,exact,true)==Recording::Inconclusive &&
        Verdict(same,unknown,same,exact,true)==Recording::Inconclusive &&
        Verdict(same,same,unknown,exact,true)==Recording::Inconclusive &&
        Verdict(same,same,same,Audio{},true)==Recording::Inconclusive &&
        Verdict(same,unknown,same,shifted,true)==Recording::Inconclusive &&
        Verdict(same,same,same,exact,false)==Recording::Inconclusive,
        "missing evidence or partial reference prevents verification even with matching overlap");
    test(Verdict(same,same,same,shifted,true)==Recording::VerifiedWithOffset &&
        RecordingOutcome(Recording::VerifiedWithOffset)==0 &&
        Verdict(same,same,same,shifted,false)==Recording::Inconclusive &&
        Verdict(same,same,same,shifted,true,diff)==Recording::Differences &&
        Describe(shifted).find("Audio verified with offset (+667 samples, last 667 source samples unchecked)")!=std::string::npos &&
        Describe(Audio{same,-612}).find("first 612 source samples unchecked")!=std::string::npos,
        "aligned audio identifies the unchecked source edge and requires all layout checks");
    test(RecordingOutcome(Recording::Differences)==3 && RecordingOutcome(Recording::Inconclusive)==4 &&
        RecordingOutcome(Recording::Failed)==1, "dispatch keeps written, unverified and failed outcomes distinct");
    const auto prompt = BlankDiscPrompt::Message(L'D',L'G');
    test((BlankDiscPrompt::Buttons & MB_TYPEMASK) == MB_OKCANCEL &&
        BlankDiscPrompt::Accepted(IDOK) && !BlankDiscPrompt::Accepted(IDYES) &&
        !BlankDiscPrompt::Accepted(IDCANCEL) && !BlankDiscPrompt::Accepted(0),
        "blank-disc dialog offers OK/Cancel and continues only on OK");
    test(prompt.find(L"drive D: and click OK") != std::wstring::npos &&
        prompt.find(L"source disc in drive G:") != std::wstring::npos &&
        prompt.find(L"Cancel") != std::wstring::npos &&
        BlankDiscPrompt::Message(L'D',L'D').find(L"Remove the source disc") != std::wstring::npos &&
        BlankDiscPrompt::Message(L'D').find(L"source disc") == std::wstring::npos,
        "blank-disc instructions distinguish selected burner, source drive and disc swap");

    for (DWORD edge : {1000ul,1010ul}) {
        Image plan;
        plan.sectors=2200;
        plan.tracks={{1,0,0},{3,1010,edge}};
        auto check=[&](std::optional<Point> prior) {
            return CheckTrackQ(plan,1,same,[&](DWORD at)->std::optional<Point> {
                if (at==edge-1) return prior;
                return Point{3,int(at>=1010),std::abs(int(at)-1010)};
            }).gap;
        };
        test(check(Point{1,2,999})==same && check(Point{2,1,999})==diff &&
            check(Point{1,0,2})==diff && check(Point{3,1,1})==diff && check({})==unknown,
            "Playback requires a program position on the actual previous track across each boundary");
    }
    {
        auto archive=BoundaryImage();
        archive.mode=BurnMode::Archival;
        for (DWORD at=1000;at<archive.sectors;++at) {
            auto q=Extract(archive.sub[at]);
            q[0]|=0x10;
            SubchannelFillCRC(q.data());
            Overlay(archive.sub[at],q);
        }
        BYTE toc[28]={0,26,1,2,0,0x10,1,0,0,0,0,0,0,0x10,2,0,0,0,3,242,0,0x10,0xaa,0,0,0,8,152};
        test(archive.Analyze(running) && !SameTOC(archive,toc,sizeof(toc)) &&
            SameTOC(archive,toc,sizeof(toc),false), "Missing planned raw PRE flag changes TOC verdict");
        toc[13]|=1;
        auto read=[&](DWORD at){return ReadPosition(archive,at);};
        test(SameTOC(archive,toc,sizeof(toc)) && CheckTrackQ(archive,1,same,read).captured==same,
            "Unchanged archival pre-emphasis verifies in the TOC and program area");
        std::ostringstream details;
        ReadbackRetries reader(details);
        auto qAt=[&](DWORD at,BYTE control) {
            return reader.Position(archive,at,[&](DWORD,DWORD,ReadbackRetries::Mode,
                ScsiDrive::PregapReadStats&,bool) {
                return std::vector<ScsiDrive::QPosition>{{at,2,1,0,1,true,control}};
            });
        };
        test(qAt(1011,1)==read(1011) && CheckTrackQ(archive,1,same,[&](DWORD at) {
            return at==1011 ? qAt(at,0) : read(at);
        }).captured==diff,"A changed raw position control bit survives the retry reader");
    }
    {
        int submits=0;
        const auto submission=Submit(true,false,[&]{++submits;return true;});
        test(AfterRecorderReopen(submission,false,false)==Result::Written &&
            AfterRecorderReopen(submission,true,true)==Result::Written && submits==1 &&
            AfterRecorderReopen(Result::Unavailable,false,false)==Result::Failed &&
            AfterRecorderReopen(Result::Failed,true,false)==Result::Failed,
            "Completed raw recording survives a failed reopen or late cancellation without fallback");
        const TrackReadback changed{same,same,diff,same};
        const Image playback;
        test(IncompleteReadback(playback,WriteMethod::RawPW,same,{},unknown)==Recording::Inconclusive &&
            IncompleteReadback(playback,WriteMethod::RawPW,diff,{},unknown)==Recording::Differences &&
            IncompleteReadback(playback,WriteMethod::RawPW,same,{changed},unknown)==Recording::Differences &&
            IncompleteReadback(im,WriteMethod::RawPW,same,{changed},unknown)==Recording::Inconclusive &&
            IncompleteReadback(im,WriteMethod::RawPW,same,{{same,same,same,diff}},unknown)==Recording::Differences &&
            IncompleteReadback(playback,WriteMethod::RawPW,same,{},diff)==Recording::Differences,
            "Interrupted readback retains known differences against the selected reference");
    }
    {
        std::vector<OpticalDrive::TrackWriteInfo> cue(3);
        for (auto& track : cue) track.isAudio=true;
        cue[0].startLBA=32; cue[0].endLBA=999;
        cue[1].hasPregap=true; cue[1].pregapLBA=1000;
        cue[1].startLBA=1150; cue[1].endLBA=1999;
        cue[2].startLBA=2000; cue[2].endLBA=2999;
        auto ranges=WriteDiscInternal::ImapiAudioRanges(cue,3000);
        std::vector<DWORD> consumed;
        for (const auto& range : ranges)
            for (DWORD at=range.startLBA;at<=range.endLBA;++at) consumed.push_back(at);
        bool contiguous=consumed.size()==3000;
        for (size_t i=0;i<consumed.size();++i) contiguous &= consumed[i]==i;
        test(contiguous && ranges.size()==3 && ranges[0].endLBA==1149 && ranges[1].startLBA==1150 &&
            !ranges[1].hasPregap && cue.front().startLBA==32 && cue.front().endLBA==999,
            "Shared DAO and TAO input includes the hidden prefix and all pregap sectors exactly once");
        cue[0].endLBA=900;
        test(WriteDiscInternal::ImapiAudioRanges(cue,3000).empty(),
            "Fallback refuses a discontinuity from a filtered data track");
    }

    auto played = Example();
    test(played.mode == BurnMode::Playback && played.Analyze(running) &&
        played.Changes() == im.Changes() && PlaybackMatches(played,im) &&
        played.sub[22] == original[22] && im.sub == original,
        "default playback aligns P, indexes and clocks while preserving R-W and catalog data");
    const auto playbackRead = [&](DWORD at){ return ReadPosition(played, at); };
    const auto archiveRead = [&](DWORD at){ return ReadPosition(im, at); };
    const auto second = played.Expected(played.tracks[1]);
    test(second.index01 == 50 && second.edge == 48 && im.Expected(im.tracks[1]).index01 == 55 &&
        Compare(second, playbackRead).gap == same && Compare(im.tracks[1], playbackRead).gap == diff &&
        Compare(im.tracks[1], archiveRead).index == same &&
        CheckTiming(im.tracks[1],95,archiveRead) == diff && CheckTiming(second,95,playbackRead) == same,
        "archival preserves independent Q while playback matches CUE and SAO starts");
    test(played.Expected(played.tracks[2]).edge == 96 &&
        Compare(played.Expected(played.tracks[2]),playbackRead).gap == same &&
        CheckTiming(played.Expected(played.tracks[2]),147,playbackRead) == same &&
        CheckTiming(im.tracks[2],150,archiveRead) == diff,
        "an early Q start is moved forward with its four-frame countdown intact");
    test(played.Expected(played.tracks[3]).edge==147 && played.tracks[3].cueEdge==150 &&
        played.tracks[2].cueEdge==95 && played.tracks[1].cueEdge==50 &&
        played.Expected(played.tracks[4]).edge==200 && played.Expected(played.tracks.front()).edge==0,
        "playback keeps the input CUE and preserves both nonzero and zero durations");
    auto cueLayout=[](const Image& image) {
        std::vector<OpticalDrive::TrackWriteInfo> tracks(image.tracks.size());
        for (size_t i=0; i<tracks.size(); ++i) {
            auto& track=tracks[i];
            track.trackNumber=image.tracks[i].number;
            track.startLBA=image.tracks[i].toc;
            track.pregapLBA=image.tracks[i].cueEdge;
            track.hasPregap=track.pregapLBA<track.startLBA;
            track.endLBA=(i+1<tracks.size()?image.tracks[i+1].cueEdge:image.sectors)-1;
        }
        WriteDiscInternal::ApplyPlaybackPregaps(image,tracks);
        return tracks;
    };
    const auto saoLayout=cueLayout(played);
    const auto archivalLayout=cueLayout(im);
    test(saoLayout[0].endLBA==47 && saoLayout[1].pregapLBA==48 && saoLayout[1].hasPregap &&
        saoLayout[1].startLBA==50 && saoLayout[1].endLBA==95 && saoLayout[2].pregapLBA==96 &&
        saoLayout[3].pregapLBA==147 && !saoLayout[4].hasPregap && saoLayout[4].endLBA==249 &&
        archivalLayout[0].endLBA==49 && !archivalLayout[1].hasPregap && archivalLayout[2].pregapLBA==95,
        "SAO follows the playback layout without moving INDEX 01 or changing archival fallback");
    // A valid CRC alone cannot strengthen a contradictory clock. Insert a
    // false extra INDEX 00 in front of the two-frame pause.
    auto conflictingClock=Example();
    SetRelative(conflictingClock,52,39,2);
    test(conflictingClock.Analyze(running) && conflictingClock.tracks[1].unconfirmedClock &&
        conflictingClock.Expected(conflictingClock.tracks[1]).edge==50 &&
        !cueLayout(conflictingClock)[1].hasPregap && cueLayout(conflictingClock)[2].pregapLBA==96 &&
        ReadPosition(conflictingClock,49)->track==1 &&
        ReadbackResult(conflictingClock,true,same,same,same,same,exact)==Recording::Inconclusive,
        "contradictory Q cannot add an extra frame or verify its own rewritten clock");
    auto interiorClock=Example();
    SetRelative(interiorClock,96,2); // first and last countdown packets still agree
    test(interiorClock.Analyze(running) && interiorClock.tracks[2].unconfirmedClock &&
        cueLayout(interiorClock)[2].pregapLBA==95,
        "all countdown packets must follow the same convention, including interior positions");
    auto alternate=Example();
    SetRelative(alternate,53,1);
    SetRelative(alternate,54,0);
    test(alternate.Analyze(running) && !alternate.tracks[1].unconfirmedClock &&
        cueLayout(alternate)[1].pregapLBA==48,
        "a consistent countdown ending at zero remains eligible for playback");
    auto frozenGap=Example();
    SetRelative(frozenGap,53,0);
    SetRelative(frozenGap,54,0);
    auto frozenBad=frozenGap;
    SetRelative(frozenBad,56,0);
    test(frozenGap.Analyze(running) && cueLayout(frozenGap)[1].pregapLBA==48 &&
        frozenBad.Analyze(running) && frozenBad.tracks[1].unconfirmedClock &&
        !cueLayout(frozenBad)[1].hasPregap,
        "a displaced frozen zero countdown needs a direct transition and running elapsed clocks");
    auto metadataFailure=Example();
    PutIsrc(metadataFailure,140,"USABC2600001");
    PutIsrc(metadataFailure,150,"USABC2600003");
    PutIsrc(metadataFailure,160,"USABC2600002");
    const auto beforeISRC=metadataFailure.sub;
    test(!metadataFailure.Analyze(running) && !metadataFailure.ready &&
        metadataFailure.reason.find("conflicting ISRC")!=std::string::npos &&
        metadataFailure.playbackPlanned && metadataFailure.sub==beforeISRC &&
        cueLayout(metadataFailure)[1].pregapLBA==48 &&
        cueLayout(metadataFailure)[0].endLBA==47 && cueLayout(metadataFailure)[2].pregapLBA==96 &&
        metadataFailure.Expected(metadataFailure.tracks[1]).edge==48 &&
        ReadbackResult(metadataFailure,false,same,same,same,same,exact)==Recording::Verified,
        "raw ISRC failure retains independent playback gaps for SAO and its readback");
    metadataFailure.sub[180][67]^=0x40;
    metadataFailure.sub[180][68]^=0x40;
    test(!metadataFailure.Analyze(running) && !metadataFailure.playbackPlanned &&
        metadataFailure.partial && !cueLayout(metadataFailure)[1].hasPregap &&
        metadataFailure.Expected(metadataFailure.tracks[1]).edge==50,
        "a later failed SUB validation clears previously planned SAO boundaries");
    auto overlap=Example();
    overlap.tracks[1].toc=overlap.tracks[1].cueEdge=4;
    test(overlap.Analyze(running) && overlap.Expected(overlap.tracks[1]).edge==4,
        "a shifted gap cannot consume the previous TOC start");
    auto noClocks = [](DWORD)->std::optional<Point>{return {};};
    test(CheckTiming(second,95,noClocks) == unknown &&
        CheckTiming(second,95,[](DWORD at)->std::optional<Point>{return Point{2,1,at==51?7:0};}) == diff &&
        CheckTiming(played.Expected(played.tracks[2]),147,[&](DWORD at){
            auto p=playbackRead(at);
            if (p && at<100) p->relative=0;
            return p;
        }) == diff, "absent clocks stay unknown and frozen or inconsistent clocks fail compatibility");
    test(Verdict(same,same,same,exact,true,diff) == Recording::Differences &&
        Verdict(same,same,same,exact,true,unknown) == Recording::Inconclusive,
        "timing failures cannot pass playback verification even when audio and indexes match");

    const auto& shiftedTrack=im.tracks[1];
    const auto& alignedTrack=im.tracks[4];
    const auto archiveResult=[&](const Track& t,const Lookup& read) {
        const auto outcome=Compare(im.Expected(t),read);
        return ReadbackResult(im,true,same,outcome.gap,outcome.index,CheckCapturedTiming(im,t,read),exact);
    };
    test(CheckTiming(shiftedTrack,95,archiveRead)==diff &&
        archiveResult(shiftedTrack,archiveRead)==Recording::Verified &&
        archiveResult(im.tracks[0],archiveRead)==Recording::Verified,
        "archival verifies a captured offset and an exact catalog frame against the source");
    // A new clock defect after INDEX 01 leaves the start and gap intact.
    for (DWORD changedAt : {201ul,51ul,56ul,53ul,54ul}) {
        const auto& t=changedAt==201 ? alignedTrack : shiftedTrack;
        auto changed=im;
        auto q=Extract(changed.sub[changedAt]);
        q[5]=0x09;
        SubchannelFillCRC(q.data());
        Overlay(changed.sub[changedAt],q);
        const auto altered=[&](DWORD at){return ReadPosition(changed,at);};
        test(Compare(t,altered).index==same && Compare(t,altered).gap==same &&
            CheckCapturedTiming(im,t,altered)==diff && archiveResult(t,altered)==Recording::Differences,
            "new archival clock damage fails even on a track with a known TOC/Q offset");
    }
    const auto missingClock=[&](DWORD at){return at==56 ? std::nullopt : archiveRead(at);};
    const auto twoFaults=[&](DWORD at){
        auto p=missingClock(at);
        if (at==57 && p) ++p->relative;
        return p;
    };
    test(archiveResult(shiftedTrack,missingClock)==Recording::Inconclusive &&
        archiveResult(shiftedTrack,twoFaults)==Recording::Differences &&
        ReadbackResult(im,true,same,same,same,unknown,exact)==Recording::Inconclusive,
        "missing source timing is inconclusive and never masks a confirmed archival difference");
    test(archiveResult(im.tracks[0],[&](DWORD at){
            return at==3 ? std::optional<Point>{Point{1,1,1}} : archiveRead(at);
        })==Recording::Differences,
        "replacing a captured metadata slot with a valid position fails the archival comparison");
    test(ReadbackResult(im,true,same,same,same,diff,exact)==Recording::Differences &&
        ReadbackResult(im,false,same,same,same,same,exact)==Recording::Inconclusive &&
        ReadbackResult(im,false,same,diff,diff,same,exact)==Recording::Differences &&
        ReadbackResult(played,true,same,same,same,diff,exact)==Recording::Differences &&
        ReadbackResult(played,false,same,same,same,same,exact)==Recording::Verified,
        "archival verifies captured timing only on raw, playback requires consistent timing even on SAO");

    auto finalCatalog=BoundaryImage();
    finalCatalog.mode=BurnMode::Archival;
    Q finalId{};
    EncodeMCN(finalId.data(),"0075677229726",BYTE(1009%75));
    Overlay(finalCatalog.sub[1009],finalId);
    const auto catalogRead=[&](DWORD at){return ReadPosition(finalCatalog,at);};
    const auto corruptCountdown=[&](DWORD at){
        auto p=catalogRead(at);
        if (at==1008 && p) ++p->relative;
        return p;
    };
    test(finalCatalog.Analyze(running) &&
        CheckCapturedTiming(finalCatalog,finalCatalog.tracks[1],catalogRead)==same &&
        CheckCapturedTiming(finalCatalog,finalCatalog.tracks[1],corruptCountdown)==diff,
        "archival checks both supporting clocks when a catalog packet ends the countdown");

    const char* codeA="USABC2600001";
    const char* codeB="USABC2600002";
    for (bool useIsrc : {false,true}) {
        auto countdown=finalCatalog;
        for (DWORD at=1000;at<1009;++at) SetRelative(countdown,at,BYTE(1009-at));
        if (useIsrc) PutIsrc(countdown,1009,codeA);
        auto read=[&](DWORD at){return ReadPosition(countdown,at);};
        test(countdown.Analyze(running) && CheckTrackQ(countdown,1,same,read).gap==same &&
            CheckTrackQ(countdown,1,same,read).captured==same &&
            Compare(countdown.tracks[1],[&](DWORD at){return at==1007 ? std::nullopt : read(at);}).gap==unknown,
            "A matching final metadata slot supports a consistent zero-ending countdown");
        SetRelative(countdown,1008,2);
        test(CheckTrackQ(countdown,1,same,read).gap==unknown,
            "Mixed countdown conventions cannot bridge a final metadata slot");
    }
    for (bool conflict : {false,true}) {
        auto adjacent=BoundaryImage();
        PutIsrc(adjacent,998,codeA);
        PutIsrc(adjacent,999,conflict ? codeB : codeA);
        auto captured=adjacent.sub;
        const bool ready=adjacent.Analyze(running);
        test(adjacent.playbackPlanned && (conflict ?
            !ready && adjacent.sub==captured && adjacent.reason.find("conflicting ISRC")!=std::string::npos :
            ready && Isrcs(adjacent,0,1000)==std::vector<std::string>{codeA,codeA}),
            "Adjacent boundary identifiers assigned to one owner must agree even without interior codes");
    }
    auto straddling=BoundaryImage();
    PutIsrc(straddling,999,codeA);
    PutIsrc(straddling,1000,codeA);
    test(straddling.Analyze(running) && Isrcs(straddling,0,1000)==std::vector<std::string>{codeA} &&
        Isrcs(straddling,1000,2200)==std::vector<std::string>{codeA},
        "A boundary assignment cannot vouch for a second identifier across the CUE edge");
    auto boundary=BoundaryImage();
    for (DWORD at : {500ul,900ul}) PutIsrc(boundary,at,codeA);
    for (DWORD at : {1000ul,1110ul,1210ul}) PutIsrc(boundary,at,codeB);
    auto incoming=boundary;
    test(incoming.Analyze(running) && !incoming.tracks[1].exactEdge &&
        incoming.tracks[1].firstPosition==1001 && PlaybackMatches(incoming,boundary) &&
        Isrcs(incoming,0,1000)==std::vector<std::string>{codeA,codeA} &&
        Isrcs(incoming,1000,2200)==std::vector<std::string>{codeB,codeB,codeB},
        "ISRC covering the first countdown position stays on the incoming track");
    auto outgoing=boundary;
    PutIsrc(outgoing,1000,codeA);
    test(outgoing.Analyze(running) && Isrcs(outgoing,0,1000)==std::vector<std::string>{codeA,codeA,codeA} &&
        Isrcs(outgoing,1000,2200)==std::vector<std::string>{codeB,codeB},
        "a corroborated outgoing ISRC stays with its track across a CUE edge");
    auto ambiguous=boundary;
    PutIsrc(ambiguous,1000,"USABC2600003");
    const auto conflictingSub=ambiguous.sub;
    test(!ambiguous.Analyze(running) && !ambiguous.ready && ambiguous.sub==conflictingSub &&
        ambiguous.reason.find("ISRC")!=std::string::npos,
        "conflicting identifiers disable raw playback without reassigning or dropping codes");
    auto preserved=boundary;
    preserved.mode=BurnMode::Archival;
    test(preserved.Analyze(running) && preserved.sub==boundary.sub,
        "archival leaves every original boundary ISRC at its captured address");

    auto indexed=BoundaryImage();
    SetIndex(indexed,500,1000,2);
    SetIndex(indexed,1500,1800,2);
    SetIndex(indexed,1800,2200,3);
    PutIsrc(indexed,999,codeA);
    Q tail{};
    EncodeMCN(tail.data(),"0075677229726",BYTE(2199%75));
    Overlay(indexed.sub[2199],tail);
    const auto indexedSource=indexed;
    test(indexed.Analyze(running) && indexed.ready && PlaybackMatches(indexed,indexedSource) &&
        Isrcs(indexed,500,1000)==std::vector<std::string>{codeA} &&
        Extract(indexed.sub[999])[2]==2 && Extract(indexed.sub[2199])[2]==3,
        "stable INDEX 02 and 03 accept ISRC and MCN beyond the reach of INDEX 01");
    auto transition=indexedSource;
    SetIndex(transition,995,999,3);
    test(transition.Analyze(running) && Isrcs(transition,500,992)==std::vector<std::string>{codeA} &&
        Extract(transition.sub[994])[2]==2 && Extract(transition.sub[995])[2]==3 &&
        Extract(transition.sub[999])[2]==3 && Isrcs(transition,992,1000).empty(),
        "relocation skips a nearby index change and protects three neighboring position frames");

    auto withIds=Example();
    Q isrc{};
    EncodeISRC(isrc.data(),"USABC2600123",49);
    Overlay(withIds.sub[49],isrc);
    for (DWORD at=210; at<250; ++at) {
        auto q=Extract(withIds.sub[at]);
        q[2]=2;
        q[0]=0x21;
        SubchannelFillCRC(q.data());
        Overlay(withIds.sub[at],q);
    }
    const auto savedIds=withIds;
    test(withIds.Analyze(running) && PlaybackMatches(withIds,savedIds) &&
        Extract(withIds.sub[49])[1] == 2 && (Extract(withIds.sub[49])[0]&15)==1 &&
        Isrcs(withIds,0,48)==std::vector<std::string>{"USABC2600123"} &&
        savedIds.sub[210] == withIds.sub[210] && savedIds.sub[249] == withIds.sub[249],
        "boundary ISRC stays on its track with a fresh timestamp, later indexes and control bits survive");
    auto lastIndex=savedIds;
    Q catalog{};
    EncodeMCN(catalog.data(),"0075677229726",BYTE(249%75));
    Overlay(lastIndex.sub[249],catalog);
    test(lastIndex.Analyze(running) && Extract(lastIndex.sub[249])[2]==2 &&
        Extract(lastIndex.sub[249])[1]==5,
        "moving metadata out of a later index never inserts a backwards index transition");
    auto crowded=Example();
    crowded.tracks[1].toc=9;
    crowded.tracks[1].cueEdge=7;
    PutIsrc(crowded,3,codeA);
    const auto crowdedInput=crowded.sub;
    test(!crowded.Analyze(running) && !crowded.ready && crowded.sub==crowdedInput &&
        !crowded.reason.empty(),"no safe identifier slot disables raw without a partial rewrite");
    auto cancelled=Example();
    int normalizationPolls=0;
    test(!cancelled.Analyze([&]{return ++normalizationPolls==2;}) && !cancelled.ready &&
        cancelled.sub==original,"cancelling normalization publishes no partial program");
    auto invalidId=Example();
    auto broken=Extract(invalidId.sub[22]);
    broken[2]=0xfa;
    SubchannelFillCRC(broken.data());
    Overlay(invalidId.sub[22],broken);
    test(invalidId.Analyze(running) && (Extract(invalidId.sub[22])[0]&15)==1 &&
        CheckTiming(invalidId.tracks[0],50,[&](DWORD at){return ReadPosition(invalidId,at);})==same,
        "malformed identifier is replaced by a timed position in playback mode");

    auto partial = Example();
    partial.sub[180][67] ^= 0x40;
    partial.sub[180][68] ^= 0x40;
    auto unchanged = partial.sub;
    test(!partial.Analyze(running) && !partial.ready && partial.partial && partial.sub==unchanged &&
        partial.Changes()==im.Changes() && !partial.reason.empty() && partial.Expected(partial.tracks[1]).edge==50,
        "damage outside a boundary disables raw but retains every SAO timing warning");
    auto sao = [](DWORD at)->std::optional<Point>{return Point{2,1,int(at)-50};};
    test(Compare(partial.tracks[1],sao).gap==diff && Compare(partial.tracks[1],sao).index==diff,
        "SAO readback uses salvaged positions instead of assuming the CUE was exact");
    test(!bad.ready && bad.partial && !bad.tracks[1].exactEdge && bad.tracks[1].knownStart &&
        bad.Changes().find("T2 ?->0")!=std::string::npos && bad.tracks[2].edge==95,
        "a damaged INDEX 00 leaves only its own gap unknown");
    partial = Example();
    partial.sub[55][67] ^= 0x40;
    partial.sub[55][68] ^= 0x40;
    test(!partial.Analyze(running) && !partial.tracks[1].knownStart &&
        Compare(partial.tracks[1],sao).index==unknown && partial.tracks[3].index01==153,
        "missing INDEX 01 is unknown while other tracks remain useful");
    partial = Example();
    partial.sub[156][64] ^= 0x40;
    partial.sub[156][65] ^= 0x40;
    int polls=0;
    test(!partial.Analyze([&]{return ++polls>=4;}) && !partial.partial && !partial.ready,
        "cancelled salvage cannot publish incomplete boundaries");
    bad = Example();
    test(!bad.Analyze([] { return true; }), "cancelled raw analysis cannot write");
    Capability cap{true,true,true,true};
    test(cap.CanPrepare(false,true) && !cap.CanPrepare(true,true) && !cap.CanPrepare(false,false),
        "raw requires validated image and real write");
    test(!Capability{false,true,true,true}.CanPrepare(false,true) &&
        !Capability{true,false,true,true}.CanPrepare(false,true) &&
        !Capability{true,true,false,true}.CanPrepare(false,true) &&
        !Capability{true,true,true,false}.CanPrepare(false,true),
        "missing writer, media, RAW96 or mode confirmation retains SAO");
    int calls = 0;
    auto reject = [&]{ ++calls; return false; };
    test(Submit(false,false,reject)==Result::Unavailable && Submit(true,true,reject)==Result::Failed && !calls,
        "unsupported and cancelled paths issue no raw writes");
    test(Submit(true,false,reject)==Result::Failed && calls==1 &&
        Submit(true,false,[]{return true;})==Result::Written, "never fall back after WriteMedia starts");
    if (im.ready) {
        auto toc = Extract(im.Subcode(12));
        auto first = Extract(im.Subcode(0));
        auto lead = Extract(im.Subcode(Program+im.sectors));
        test(Valid(first) && first[2]==0xa0 && first[3]==0x95 && first[7]==1 &&
            Valid(toc) && toc[2]==2 && toc[8]==2 && toc[9]==0x50 &&
            Extract(im.Subcode(Program+53))[2]==0 && Extract(im.Subcode(Program+55))[2]==1,
            "DAO lead-in keeps CUE start, program retains later Q start");
        test(Valid(lead) && lead[1]==0xaa && lead[2]==1 && lead[8]==5 && lead[9]==0x25 &&
            Extract(im.Subcode(Program-1))[2]==0 && im.Subcode(Program+95)==original[95],
            "first pause, repaired program and lead-out have separate positions");
        std::array<BYTE,100> buffer{};
        auto pcm = [](DWORD lba, DWORD, BYTE* p){memset(p, int(lba), AUDIO_SECTOR_SIZE);return true;};
        test(Render(im, (Program+53)*Stride+AUDIO_SECTOR_SIZE-2, buffer.data(), 100, pcm) &&
            buffer[0]==53 && buffer[99]==54 && !memcmp(buffer.data()+2,original[53].data(),96),
            "arbitrary stream seek across audio and raw subcode");
        test(!Render(im, im.Bytes()-1, buffer.data(), 2, pcm) &&
            !Render(im, Program*Stride, buffer.data(), 1, [](DWORD,DWORD,BYTE*){return false;}),
            "out of range or failed program read never writes padding");
        auto lookup = [&](DWORD i)->std::optional<Point> {
            auto q=Extract(original[i]);
            if ((q[0]&15)!=1) return {};
            return Point{q[1],q[2],BcdToBin(q[4])*75+BcdToBin(q[5])};
        };
        auto changed = [](DWORD i)->std::optional<Point>{return Point{2,1,int(i)-50};};
        test(Compare(im.tracks[1], lookup).gap==Match::Same &&
            Compare(im.tracks[4],lookup).gap==Match::Same &&
            Compare(im.tracks[1], changed).gap==Match::Different &&
            Compare(im.tracks[1], changed).index==Match::Different,
            "readback distinguishes preserved Q, confirmed zero and normalized pregap");
        test(Compare(im.tracks[1], [](DWORD)->std::optional<Point>{return {};}).gap==Match::Unknown,
            "absent readback evidence is inconclusive");
        const auto clocks=[](DWORD at)->std::optional<Point>{
            if (at==31) return Point::Marker(QEvidence::MatchingMetadata);
            return Point{1, at<32?0:1, std::abs(int(at)-32)};
        };
        test(Compare(Track(1,32,0), clocks).gap==Match::Same &&
            Compare(Track(1,32,0), [&](DWORD at) {return at==30 ? std::nullopt : clocks(at);}).gap==Match::Unknown,
            "Track 1 metadata needs matching countdown and elapsed clocks");
        BYTE data[52]={0,50,1,5};
        for (int i=0;i<6;++i) {
            data[6+i*8]=BYTE(i==5?0xaa:i+1);
            data[11+i*8]=BYTE(i==5?im.sectors:im.tracks[i].toc);
        }
        test(SameTOC(im,data,sizeof(data)) && !SameTOC(im,data,48),"validate complete TOC including lead-out");
        data[51]--;
        test(!SameTOC(im,data,sizeof(data)), "changed lead-out fails even when starts match");
    }
    {
        using Modes=ReadbackRetries::Mode;
        using Positions=std::vector<ScsiDrive::QPosition>;
        auto qImage=BoundaryImage();
        // From a 19-track SAO readback. Drive-generated Q was non-position
        // immediately before a start, a zero gap and an INDEX 00 respectively.
        for (const auto& [number,prior,edge,start,hole] : std::array{
            std::array<DWORD,5>{4,21577,46740,46840,46839},
            std::array<DWORD,5>{5,46840,58640,58640,58639},
            std::array<DWORD,5>{16,228382,238362,238475,238361}}) {
            Image source;
            source.mode=BurnMode::Archival;
            source.partial=true;
            source.sectors=299110;
            source.tracks={{int(number)-1,prior,prior},{int(number),start,edge}};
            std::ostringstream report;
            ReadbackRetries driveRetries(report,true);
            Q driveCatalog{};
            EncodeMCN(driveCatalog.data(),"0075677229726",BYTE(hole%75));
            const auto query=[&](DWORD,DWORD,Modes,ScsiDrive::PregapReadStats& stats,bool)->Positions {
                stats.trace.present=true;
                stats.trace.bytes=driveCatalog;
                return {};
            };
            const auto marker=driveRetries.Position(source,hole,query);
            auto read=[&](DWORD at)->std::optional<Point> {
                if (at==hole) return marker;
                if (at<edge) return Point{int(number)-1,1,int(at-prior)};
                if (at<start) return Point{int(number),0,int(start-at-1)};
                return Point{int(number),1,int(at-start)};
            };
            const auto check=CheckTrackQ(source,1,same,read);
            test(marker && marker->evidence==QEvidence::GeneratedMetadata &&
                check.timing==same && check.index==same && check.captured==unknown &&
                (number==4 ? check.gap==same : check.gap==unknown && check.bracketed),
                "Regenerated catalog slots support countdowns but cannot prove a hidden predecessor");
            const auto absent=CheckTrackQ(source,1,same,[&](DWORD at){
                return at==hole ? std::nullopt : read(at);
            });
            const auto summary=UnconfirmedPregaps(source,{{same,same,same,unknown},absent});
            test(absent.gap==unknown && !absent.bracketed &&
                summary.find("T"+std::to_string(number)+" (CUE "+std::to_string(start-edge)+" frames)")!=std::string::npos,
                "Missing readback lists the exact CUE length, including a known zero");
            const auto split=CheckTrackQ(source,1,same,[&](DWORD at){
                auto p=read(at);
                if (at==hole-1) ++p->relative;
                return p;
            });
            test(split.gap!=same && !split.bracketed,
                "Conflicting adjacent clocks cannot corroborate an obscured edge");
            driveCatalog[10]^=1;
            test(!driveRetries.Position(source,hole,query),"Missing CRC evidence cannot bridge a generated metadata slot");
        }
        std::ostringstream qLog;
        ReadbackRetries recovery(qLog);
        unsigned qCalls=0;
        const auto recovered=recovery.Position(qImage,1000,
            [&](DWORD at,DWORD count,Modes,ScsiDrive::PregapReadStats&,bool retry)->Positions {
                ++qCalls;
                if (!retry || count<=9 || at>1000 || at+count<=1000) return {};
                return {{999,1,1,0,999,true},{1000,2,0,3,10,true}};
            });
        test(qCalls==5 && recovery.qRecovered==1 && recovered && recovered->track==2 &&
            recovered->index==0 && recovered->relative==10,
            "missing Q recovers only after two wider commands agree at the exact LBA");
        const auto invalid=recovery.Position(qImage,1000,
            [](DWORD,DWORD,Modes,ScsiDrive::PregapReadStats&,bool)->Positions {
                return {{1000,2,0,0,10,false},{999,2,0,0,10,true}};
            });
        const auto split=recovery.Position(qImage,1000,
            [](DWORD,DWORD count,Modes,ScsiDrive::PregapReadStats&,bool retry)->Positions {
                if (!retry) return {};
                return {{1000,2,0,0,count==24?10:9,true}};
            });
        const auto duplicate=recovery.Position(qImage,1000,
            [](DWORD,DWORD count,Modes,ScsiDrive::PregapReadStats&,bool)->Positions {
                if (count!=24) return {};
                return {{1000,2,0,0,10,true},{1000,2,0,1,10,true}};
            });
        test(!invalid && split && split->evidence==QEvidence::Conflict && duplicate &&
            duplicate->evidence==QEvidence::UnconfirmedPosition && recovery.qRecovered==1,
            "Q retries reject missing CRCs, nearby positions, split clocks and duplicate votes");
        const auto direct=recovery.Position(qImage,1000,
            [](DWORD,DWORD,Modes,ScsiDrive::PregapReadStats&,bool retry)->Positions {
                return {{1000,1,1,0,retry?0:999,true}};
            });
        test(direct && direct->track==1 && direct->relative==999,
            "a CRC-checked contrary position is never retried until the planned gap matches");
        // Exercise the final verdict, including the two optional elapsed
        // positions where missing Q and conflicting Q have different meanings.
        const auto verdictAt=[&](const Image& image,DWORD at,const std::optional<Point>& sample,
                                 bool otherDamage=false, bool rawWritten=true) {
            const auto target=image.Expected(image.tracks.back());
            const auto read=[&](DWORD pos) {
                if (pos==at) return sample;
                auto p=ReadPosition(image,pos);
                if (otherDamage && pos==target.toc+2 && p) ++p->relative;
                return p;
            };
            const auto outcome=Compare(target,read);
            const auto timing=image.mode==BurnMode::Archival ? CheckCapturedTiming(image,target,read)
                : CheckTiming(target,image.sectors,read);
            return ReadbackResult(image,rawWritten,same,outcome.gap,outcome.index,timing,exact);
        };
        test(qImage.Analyze(running) && verdictAt(qImage,1011,{})==Recording::Verified &&
            verdictAt(qImage,1012,{})==Recording::Verified,
            "one missing supplementary clock still permits playback verification");
        for (DWORD at : {1011ul,1012ul}) {
            ReadbackRetries elapsed(qLog);
            const auto disputed=elapsed.Position(qImage,at,
                [&](DWORD,DWORD count,Modes,ScsiDrive::PregapReadStats&,bool retry)->Positions {
                    if (!retry) return {};
                    return {{at,2,1,0,count==21?9:int(at-1010),true}};
                });
            test(verdictAt(qImage,at,disputed)==Recording::Inconclusive && !elapsed.qRecovered &&
                (at!=1011 || verdictAt(qImage,at,disputed,true)==Recording::Differences),
                "split elapsed clocks prevent verification without masking a definite difference");
        }
        const auto mixed=recovery.Position(qImage,1011,
            [](DWORD,DWORD,Modes,ScsiDrive::PregapReadStats&,bool)->Positions {
                return {{1011,2,1,0,1,true},{1011,2,1,1,9,true}};
            });
        test(verdictAt(qImage,1011,mixed)==Recording::Inconclusive &&
            verdictAt(qImage,1009,mixed)==Recording::Inconclusive &&
            qLog.str().find("conflicting Q")!=std::string::npos,
            "contradictory positions in one transfer cannot confirm elapsed or countdown timing");

        // An SAO recorder may place metadata at the final countdown frame.
        // Only identical raw packets can corroborate one another, including
        // when the two votes straddle the sequential audio pass.
        {
            constexpr DWORD at=1009;
            Q mcn{},otherMcn{},isrcVote{};
            EncodeMCN(mcn.data(),"0075677229726",BYTE(at%75));
            EncodeMCN(otherMcn.data(),"0075677229733",BYTE(at%75));
            EncodeISRC(isrcVote.data(),codeA,BYTE(at%75));
            auto control=mcn;
            control[0]^=0x10;
            SubchannelFillCRC(control.data());
            for (const auto& next : {mcn,otherMcn,isrcVote,control}) {
                for (bool splitPass : {false,true}) {
                    ReadbackRetries generated(qLog,true);
                    ReadbackRetries::Samples samples;
                    unsigned votes=0;
                    bool after=false;
                    auto reply=[&](DWORD,DWORD,Modes mode,ScsiDrive::PregapReadStats& stats,bool retry)->Positions {
                        if (mode==Modes::RawPW && retry && (!splitPass || !votes || after)) {
                            stats.trace.present=true;
                            stats.trace.bytes=votes++ ? next : mcn;
                        }
                        return {};
                    };
                    samples[at]=generated.Position(qImage,at,reply);
                    if (splitPass) {
                        after=true;
                        generated.RecheckMissing(qImage,samples,reply);
                    }
                    const auto& point=samples.at(at);
                    const auto result=verdictAt(qImage,at,point,false,false);
                    const bool agree=next==mcn;
                    test(votes==2 && point && (agree ?
                        point->evidence==QEvidence::GeneratedMetadata && point->packet==mcn &&
                            generated.qRecovered==1 && result==Recording::Verified :
                        point->evidence==QEvidence::Conflict && !generated.qRecovered &&
                            result==Recording::Inconclusive),
                        splitPass ? "SAO metadata agreement across audio readback requires identical packets" :
                            "SAO metadata votes compare packet type, identifier and control bits");
                }
            }
        }

        constexpr DWORD slot=1011;
        const auto rawRead=[&](const Image& image,const Q& observed,unsigned changeOn,
                               bool displacedPositions=false, bool generated=false) {
            unsigned rawCalls=0;
            std::ostringstream log;
            ReadbackRetries checks(log,generated);
            const auto point=checks.Position(image,slot,
                [&](DWORD,DWORD,Modes mode,ScsiDrive::PregapReadStats& stats,bool retry)->Positions {
                    if (mode!=Modes::RawPW) return {};
                    ++rawCalls;
                    if (!retry && changeOn>1) return {};
                    stats.trace.present=true;
                    stats.trace.bytes=rawCalls==changeOn ? observed : Extract(image.sub[slot]);
                    if (displacedPositions) return {{slot,2,1,1,1,true},{slot,2,1,2,9,true}};
                    return {};
                });
            return std::make_tuple(verdictAt(image,slot,point,false,!generated),rawCalls,log.str());
        };
        for (bool useIsrc : {false,true}) {
            auto archive=BoundaryImage();
            archive.mode=BurnMode::Archival;
            Q captured{},changedId{};
            if (useIsrc) {
                EncodeISRC(captured.data(),codeA,BYTE(slot%75));
                EncodeISRC(changedId.data(),codeB,BYTE(slot%75));
            } else {
                EncodeMCN(captured.data(),"0075677229726",BYTE(slot%75));
                EncodeMCN(changedId.data(),"0075677229733",BYTE(slot%75));
            }
            Overlay(archive.sub[slot],captured);
            test(archive.Analyze(running) && std::get<0>(rawRead(archive,captured,1))==Recording::Verified,
                "exact archival metadata at an elapsed clock verifies against the validated SUB");
            test(std::get<0>(rawRead(archive,captured,1,false,true))==Recording::Inconclusive,
                "Matching advisory metadata does not certify a drive-generated archival copy");
            for (unsigned changeOn : {1u,2u,3u}) {
                const auto [saoStatus,saoCommands,saoLog]=rawRead(archive,changedId,changeOn,false,true);
                test(saoStatus==Recording::Differences && saoCommands==changeOn &&
                    saoLog.find("Q LBA 1011 metadata mismatch")!=std::string::npos,
                    "Archival SAO keeps a definite metadata mismatch regardless of earlier or later matching packets");
                const auto [status,commands,report]=rawRead(archive,changedId,changeOn);
                test(status==Recording::Differences && commands==changeOn &&
                    report.find("Q LBA 1011 metadata mismatch")!=std::string::npos &&
                    report.find(useIsrc?"expected ISRC USABC2600001":"expected MCN 0075677229726")!=std::string::npos &&
                    report.find(useIsrc?"observed ISRC USABC2600002":"observed MCN 0075677229733")!=std::string::npos,
                    useIsrc ? "a valid changed ISRC survives later matching packets" :
                        "a valid changed catalog number survives later matching packets");
            }
            test(std::get<0>(rawRead(archive,captured,1,true))==Recording::Inconclusive &&
                std::get<0>(rawRead(archive,changedId,1,true))==Recording::Differences,
                "displaced position conflicts cannot clear a raw archival metadata difference");
            // A later raw packet is checked against the original capture,
            // including the case where the first pass returned no metadata.
            ReadbackRetries lateArchive(qLog);
            ReadbackRetries::Samples archiveSamples;
            archiveSamples[slot]=lateArchive.Position(archive,slot,
                [](DWORD,DWORD,Modes,ScsiDrive::PregapReadStats&,bool)->Positions { return {}; });
            const auto lateMetadata=[&](DWORD,DWORD,Modes mode,ScsiDrive::PregapReadStats& stats,bool)->Positions {
                if (mode==Modes::RawPW) {
                    stats.trace.present=true;
                    stats.trace.bytes=changedId;
                }
                return {};
            };
            test(lateArchive.RecheckMissing(archive,archiveSamples,lateMetadata) &&
                verdictAt(archive,slot,archiveSamples.at(slot))==Recording::Differences &&
                !lateArchive.qRecovered && !lateArchive.CanRecheck(),
                useIsrc ? "changed ISRC on the post-audio pass cannot verify an archive" :
                    "changed catalog number on the post-audio pass cannot verify an archive");
            auto wrongFrame=changedId;
            wrongFrame[9]=BinToBcd(BYTE((slot+1)%75));
            SubchannelFillCRC(wrongFrame.data());
            auto badCRC=changedId;
            badCRC[11]^=1;
            test(std::get<0>(rawRead(archive,wrongFrame,1))==Recording::Verified &&
                std::get<0>(rawRead(archive,badCRC,1))==Recording::Verified &&
                verdictAt(archive,slot,mixed)==Recording::Inconclusive,
                "wrong-frame or bad-CRC metadata can recover while conflicting archival evidence cannot pass");
            test(std::get<0>(rawRead(qImage,changedId,1))==Recording::Verified,
                "regenerated metadata does not impose archival packet matching on playback");
        }
        // The first pass may leave a single vote. Keep it, and only update
        // the verdict with matching commands for the same absolute address.
        using Samples=ReadbackRetries::Samples;
        {
            ReadbackRetries settled(qLog);
            Samples samples;
            const auto observed=[&](DWORD,DWORD,Modes,ScsiDrive::PregapReadStats& stats,bool)->Positions {
                if (stats.trace.requested==1010) return {{1010,2,1,0,0,true}};
                if (stats.trace.requested==1011) return {{1011,2,1,0,9,true}};
                return {{1012,2,1,0,2,true},{1012,2,1,1,7,true}};
            };
            for (DWORD at : {1010ul,1011ul,1012ul}) samples[at]=settled.Position(qImage,at,observed);
            const auto snapshot=samples;
            unsigned lateCalls=0;
            test(!settled.CanRecheck() && !settled.RecheckMissing(qImage,samples,
                [&](DWORD,DWORD,Modes,ScsiDrive::PregapReadStats&,bool)->Positions {
                    ++lateCalls;
                    return {};
                }) && !lateCalls && samples==snapshot,
                "clean, contrary and conflicting Q readings never trigger a post-audio retry");
        }
        // One CRC-valid clock may turn up only once, in either pass. A
        // contradictory one must block verification even when two others agree.
        for (bool late : {false,true}) {
            for (DWORD at : {1011ul,1012ul}) {
                ReadbackRetries tentative(qLog);
                Samples samples;
                bool afterAudio=false;
                const auto query=[&](DWORD,DWORD count,Modes,ScsiDrive::PregapReadStats&,bool retry)->Positions {
                    if (retry && afterAudio==late && count==(late?1ul:24ul))
                        return {{at,2,1,0,9,true}};
                    return {};
                };
                samples[at]=tentative.Position(qImage,at,query);
                const auto lookup=[&](DWORD pos) {
                    return pos==at ? samples.at(at) : ReadPosition(qImage,pos);
                };
                auto checks=CheckTrackQ(qImage,1,same,lookup);
                const auto initialTiming=checks.timing;
                afterAudio=true;
                const bool updated=tentative.RecheckMissing(qImage,samples,query);
                if (updated) checks.Update(CheckTrackQ(qImage,1,same,lookup));
                test(updated==late && initialTiming==(late?same:unknown) &&
                    samples[at] && samples[at]->evidence==QEvidence::UnconfirmedPosition &&
                    samples[at]->relative==9 && !tentative.qRecovered && checks.timing==unknown &&
                    ReadbackResult(qImage,true,same,checks.gap,checks.index,checks.timing,exact)==Recording::Inconclusive,
                    late ? "one contrary elapsed clock after audio readback prevents a false pass" :
                        "one contrary elapsed clock before audio readback survives an empty recheck");
            }
        }
        {
            const Point tentative{2,1,1,QEvidence::UnconfirmedPosition};
            const auto readClock=[&](DWORD at)->std::optional<Point> {
                if (at==1011) return tentative;
                if (at==1012) return {};
                return ReadPosition(qImage,at);
            };
            test(verdictAt(qImage,1011,tentative)==Recording::Verified &&
                CheckTrackQ(qImage,1,same,readClock).timing==unknown &&
                verdictAt(qImage,1011,Point{1,1,1,QEvidence::UnconfirmedPosition})==Recording::Inconclusive &&
                verdictAt(qImage,1011,Point{2,0,1,QEvidence::UnconfirmedPosition})==Recording::Inconclusive,
                "a matching single retry cannot supply a required clock and contrary track or index blocks verification");
            auto archive=BoundaryImage();
            archive.mode=BurnMode::Archival;
            test(archive.Analyze(running) && verdictAt(archive,1011,tentative)==Recording::Inconclusive,
                "one matching position cannot verify an archival sample");
        }
        {
            // Last program frame and INDEX 01 are initially unreadable. On
            // recheck the earlier start is definite but INDEX 01 is disputed.
            Image zeroGap;
            zeroGap.sectors=2200;
            zeroGap.tracks={{1,0,0},{2,1010,1010}};
            Samples samples;
            ReadbackRetries early(qLog);
            bool afterAudio=false;
            const auto query=[&](DWORD,DWORD count,Modes,ScsiDrive::PregapReadStats& stats,bool)->Positions {
                const DWORD at=stats.trace.requested;
                if (at>=1009 && at<=1010 && !afterAudio) return {};
                if (at==1009) return {{at,2,1,0,0,true}};
                if (at==1010) return {{at,2,1,0,count==1?1:0,true}};
                return {{at,2,1,0,int(at-1010),true}};
            };
            const auto lookup=[&](DWORD at) {
                if (!samples.contains(at)) samples[at]=early.Position(zeroGap,at,query);
                return samples.at(at);
            };
            auto checks=CheckTrackQ(zeroGap,1,same,lookup);
            const bool pending=checks.gap==unknown && checks.index==unknown;
            afterAudio=true;
            if (early.RecheckMissing(zeroGap,samples,query)) checks.Update(CheckTrackQ(zeroGap,1,same,lookup));
            test(pending && samples.at(1010) && samples.at(1010)->evidence==QEvidence::Conflict &&
                checks.index==diff && checks.gap==diff && checks.timing==unknown &&
                ReadbackResult(zeroGap,true,same,checks.gap,checks.index,checks.timing,exact)==Recording::Differences,
                "disputed INDEX 01 cannot hide a confirmed start one frame early on a zero-gap track");
            for (bool disputedEdge : {false,true}) {
                const auto disputed=[&](DWORD at)->std::optional<Point> {
                    if (at==(disputedEdge?1000ul:999ul)) return Point::Marker(QEvidence::Conflict);
                    if (at==999) return Point{2,0,11};
                    if (at==1000) return Point{1,1,1000};
                    return ReadPosition(qImage,at);
                };
                test(Compare(qImage.Expected(qImage.tracks.back()),disputed).gap==diff,
                    "a conflict on one side of the pregap edge cannot mask a definite difference on the other");
            }
        }
        enum class Late { Clean, Prior, Split, BadAddress, Single, Different, Disputed };
        for (auto scenario : {Late::Clean,Late::Prior,Late::Split,Late::BadAddress,
                              Late::Single,Late::Different,Late::Disputed}) {
            std::ostringstream report;
            ReadbackRetries delayed(report);
            Samples samples;
            const auto initial=[&](DWORD,DWORD count,Modes,ScsiDrive::PregapReadStats& stats,
                                   bool retry)->Positions {
                if (retry && count==24 && (scenario==Late::Prior || scenario==Late::Split))
                    return {{1010,2,1,0,scenario==Late::Split?1:0,true}};
                stats.trace.result="CRC mismatch";
                return {};
            };
            samples[1010]=delayed.Position(qImage,1010,initial);
            samples[1009]=ReadPosition(qImage,1009);
            const auto cached=[&](DWORD at) {
                return samples.contains(at) ? samples.at(at) : ReadPosition(qImage,at);
            };
            auto checks=CheckTrackQ(qImage,1,same,cached);
            const bool pending=delayed.CanRecheck() && checks.gap==unknown &&
                checks.index==unknown && checks.timing==unknown;
            std::vector<DWORD> windows;
            bool focused=true;
            const auto later=[&](DWORD first,DWORD count,Modes,ScsiDrive::PregapReadStats& stats,
                                 bool retry)->Positions {
                focused &= retry && stats.trace.requested==1010 && first<=1010 && first+count>1010;
                windows.push_back(count);
                if (scenario==Late::BadAddress)
                    return {{1009,2,1,0,0,true},{1010,2,1,0,0,false}};
                if (scenario==Late::Single) {
                    if (count!=1) return {};
                    return {{1010,2,1,0,0,true},{1010,2,1,1,0,true}};
                }
                const int elapsed=scenario==Late::Different || (scenario==Late::Disputed && count==5) ? 1 : 0;
                return {{1010,2,1,0,elapsed,true}};
            };
            const bool updated=delayed.RecheckMissing(qImage,samples,later);
            if (updated) checks.Update(CheckTrackQ(qImage,1,same,cached));
            const auto status=ReadbackResult(qImage,true,same,checks.gap,checks.index,checks.timing,exact);
            const auto attempts=windows.size();
            const bool once=!delayed.CanRecheck() && !delayed.RecheckMissing(qImage,samples,later) &&
                windows.size()==attempts;
            const bool valid=pending && focused && once && samples[1009]==ReadPosition(qImage,1009) &&
                report.str().find("requested slot CRC mismatch")!=std::string::npos;
            switch (scenario) {
            case Late::Clean:
                test(valid && updated && status==Recording::Verified && delayed.qRecovered==1 &&
                    windows==std::vector<DWORD>{1,5},
                    "post-audio Q recovery updates all three checks using two short transfers");
                break;
            case Late::Prior:
                test(valid && updated && status==Recording::Verified && attempts==1 && delayed.qRecovered==1,
                    "one vote before and one after audio readback can jointly confirm an exact Q frame");
                break;
            case Late::Split:
            case Late::Disputed:
                test(valid && updated && status==Recording::Inconclusive && !delayed.qRecovered &&
                    samples[1010] && samples[1010]->evidence==QEvidence::Conflict &&
                    attempts==(scenario==Late::Split?1u:2u),
                    scenario==Late::Split ? "an earlier contrary Q vote survives the audio pass" :
                        "split post-audio Q votes remain inconclusive");
                break;
            case Late::BadAddress:
            case Late::Single:
                test(valid && (scenario==Late::Single ?
                    updated && samples[1010] && samples[1010]->evidence==QEvidence::UnconfirmedPosition :
                    !updated && !samples[1010]) && !delayed.qRecovered &&
                    !windows.empty() && windows.back()==8 && status==Recording::Inconclusive,
                    scenario==Late::Single ? "one post-audio command with duplicates cannot confirm INDEX 01" :
                        "neighboring or unchecked Q cannot fill a missing start after audio readback");
                break;
            case Late::Different:
                test(valid && updated && status==Recording::Differences && checks.index==diff &&
                    checks.timing==diff, "two contrary post-audio commands report the actual timing difference");
                break;
            }
        }
        {
            TrackReadback prior{diff,unknown,diff,diff};
            prior.Update({same,same,same,same});
            test(prior==TrackReadback{diff,same,diff,diff},
                "rescoring a recovered boundary cannot erase other confirmed differences");
            ReadbackRetries limited(qLog);
            Samples samples;
            unsigned commands=0;
            bool bounded=true;
            const auto absent=[&](DWORD first,DWORD count,Modes,ScsiDrive::PregapReadStats& stats,
                                  bool retry)->Positions {
                if (retry) ++commands;
                bounded &= first<=stats.trace.requested && first+count>stats.trace.requested &&
                    first+count<=qImage.sectors;
                return {};
            };
            for (DWORD at : {0ul,1ul,2ul,3ul,qImage.sectors-1}) samples[at]=limited.Position(qImage,at,absent);
            test(commands==45 && limited.CanRecheck() && !limited.RecheckMissing(qImage,samples,absent) &&
                commands==48 && bounded && !limited.CanRecheck(),
                "wide and post-audio Q reads share the 48-command disc limit");
        }
        // Lower-LBA optional clocks used to consume all remaining commands
        // before the only unverified start could receive its second vote.
        for (bool movedGap : {false,true}) {
            Image layout;
            const int programs=movedGap?7:5;
            const DWORD start=DWORD(programs-1)*1000;
            const DWORD critical=movedGap?start-6:start;
            layout.sectors=start+1000;
            for (int i=0; i<programs; ++i) layout.tracks.emplace_back(i+1,DWORD(i)*1000,DWORD(i)*1000);
            if (movedGap) {
                layout.playbackPlanned=true;
                layout.tracks.back().playbackEdge=critical;
            }
            Samples samples;
            ReadbackRetries scheduled(qLog);
            bool afterAudio=false;
            unsigned commands=0,criticalRetries=0;
            DWORD firstLate=MAXDWORD;
            const auto query=[&](DWORD,DWORD count,Modes,ScsiDrive::PregapReadStats& stats,bool retry)->Positions {
                const DWORD at=stats.trace.requested;
                if (retry) ++commands;
                if (afterAudio && firstLate==MAXDWORD) firstLate=at;
                if (at<critical && at%1000==1) return {};
                if (at==critical) {
                    if (afterAudio) ++criticalRetries;
                    if (!afterAudio && (movedGap || count!=24)) return {};
                }
                if (at>=critical && at<start) return {{at,programs,0,0,int(start-at),true}};
                return {{at,int(at/1000)+1,1,0,int(at%1000),true}};
            };
            const auto lookup=[&](DWORD at) {
                if (!samples.contains(at)) samples[at]=scheduled.Position(layout,at,query);
                return samples.at(at);
            };
            bool othersMatch=true;
            for (size_t i=0; i+1<layout.tracks.size(); ++i) {
                const auto check=CheckTrackQ(layout,i,same,lookup);
                othersMatch &= check.gap==same && check.index==same && check.timing==same;
            }
            auto lastCheck=CheckTrackQ(layout,layout.tracks.size()-1,same,lookup);
            const bool pending=lastCheck.gap==unknown && scheduled.CanRecheck();
            afterAudio=true;
            if (scheduled.RecheckMissing(layout,samples,query))
                lastCheck.Update(CheckTrackQ(layout,layout.tracks.size()-1,same,lookup));
            test(othersMatch && pending && firstLate==critical && criticalRetries==(movedGap?2u:1u) &&
                commands<=48 && scheduled.qRecovered==1 && lastCheck.gap==same &&
                lastCheck.index==same && lastCheck.timing==same,
                movedGap ? "six missing optional clocks leave room to recover a TOC-aligned playback pregap" :
                    "post-audio retries reach the fifth track start before four optional clocks");
        }
        unsigned extra=0;
        ReadbackRetries budget(qLog);
        for (DWORD at=0; at<12; ++at)
            budget.Position(qImage,at,[&](DWORD,DWORD,Modes,ScsiDrive::PregapReadStats&,bool retry) {
                if (retry) ++extra;
                return Positions{};
            });
        test(extra==48 && !budget.qRecovered,"unreadable Q has a bounded retry budget for the disc");
    }
    std::vector<BYTE> source(160*AUDIO_SECTOR_SIZE), disc;
    std::mt19937 rng(42);
    for (auto& b:source) b=BYTE(rng());
    auto from = [](const std::vector<BYTE>& v) {
        return [&v](DWORD at,DWORD count,BYTE* p) {
            if ((at+count)*AUDIO_SECTOR_SIZE>v.size()) return false;
            memcpy(p,v.data()+at*AUDIO_SECTOR_SIZE,count*AUDIO_SECTOR_SIZE);
            return true;
        };
    };
    {
        std::vector<BYTE> sparse(700*AUDIO_SECTOR_SIZE);
        std::copy_n(source.begin(),60*AUDIO_SECTOR_SIZE,sparse.begin());
        std::vector<BYTE> shiftedSparse(sparse.size());
        std::copy(sparse.begin(),sparse.end()-4*667,shiftedSparse.begin()+4*667);
        const auto aligned=CompareAudio(700,from(sparse),from(shiftedSparse));
        test(aligned.match==same && aligned.shift==667,
            "Informative leading audio recovers a constant offset when all six primary probes are silent");
        std::fill(sparse.begin(),sparse.end(),BYTE{0});
        test(CompareAudio(700,from(sparse),from(sparse)).match==same,
            "Exactly matching silence still verifies without choosing an offset");
        auto periodic=sparse;
        for (size_t i=0;i<periodic.size();i+=8) periodic[i]=1;
        auto displaced=periodic;
        std::rotate(displaced.begin(),displaced.begin()+4,displaced.end());
        const auto ambiguousAudio=CompareAudio(700,from(periodic),from(displaced));
        test(ambiguousAudio.match==unknown && Describe(ambiguousAudio).find("alignment")!=std::string::npos,
            "Ambiguous periodic clocks do not turn an unknown displacement into a difference");
    }
    for (int delta : {0,667,-612}) {
        disc=source;
        std::rotate(disc.begin(), delta<0?disc.begin()-4*delta:disc.end()-4*delta, disc.end());
        auto a=CompareAudio(160,from(source),from(disc));
        test(a.match==Match::Same && a.shift==delta, "sample-accurate full overlap comparison");
    }
    disc=source;
    disc[47*AUDIO_SECTOR_SIZE+22]^=1;
    test(CompareAudio(160,from(source),from(disc)).firstDifference==47, "readback catches interior audio damage");
    test(CompareAudio(160,from(source),[](DWORD,DWORD,BYTE*){return false;}).match==Match::Unknown,
        "failed audio read does not pass verification");
    {
        Image sample;
        sample.sectors=160;
        sample.tracks={{1,0,0}};
        std::vector<std::vector<BYTE>> originalAudio;
        for (auto it=source.begin(); it!=source.end(); it+=AUDIO_SECTOR_SIZE)
            originalAudio.emplace_back(it,it+AUDIO_SECTOR_SIZE);
        uint32_t v1=0,v2=0;
        test(AccurateRip::CalculateCRCs(originalAudio,1,1,v1,v2) && v2!=0,
            "synthetic readback has an independent reference checksum");
        int requests=0;
        const auto fetch=[&](DiscInfo& info, std::vector<AccurateRipPressing>& records) {
            ++requests;
            std::cout << "Offline reference\n";
            records={{{61,v2}}}; // No Frame450 probe, requires measured offset.
            return info.leadOutLBA==160 && info.tracks.size()==1 && info.rawSectors.empty();
        };
        std::ostringstream details;
        auto* console=std::cout.rdbuf();
        for (int delta : {0,667,-612,588,-1,2940,-2939,2941,-2940}) {
            BurnAccurateRip check(details);
            const auto capture=check.Prepare(sample,same,fetch);
            disc=source;
            std::rotate(disc.begin(),delta<0?disc.begin()-4*delta:disc.end()-4*delta,disc.end());
            const auto comparison=CompareAudio(160,from(source),from(disc),capture);
            const bool covered=delta<=2940 && delta>=-2939;
            test(comparison.match==same && comparison.shift==delta && capture &&
                check.Finish(comparison)==(covered?Database::Verified:Database::Inconclusive),
                "post-burn AccurateRip uses only observed samples across offset and sector boundaries");
        }
        test(std::cout.rdbuf()==console && details.str().find("Offline reference")!=std::string::npos &&
            details.str().find("CRC V1")!=std::string::npos,
            "IDs and checksum details go to the log and the console sink is restored");
        // A successful transport can still return bad PCM. Require two
        // independent matching blocks before feeding the corrected read to AR.
        for (int scenario=0; scenario<6; ++scenario) {
            const int delta=scenario==0?667:scenario==1?-6:0;
            disc=source;
            std::rotate(disc.begin(),delta<0?disc.begin()-4*delta:disc.end()-4*delta,disc.end());
            auto initial=disc;
            initial[47*AUDIO_SECTOR_SIZE+22]^=1;
            auto secondPass=disc;
            if (scenario==2 || scenario==3) secondPass=initial;
            std::ostringstream retryLog;
            ReadbackRetries retries(retryLog);
            BurnAccurateRip readback(retryLog);
            const auto collect=readback.Prepare(sample,same,fetch);
            const auto block=[&](DWORD at,DWORD count,DWORD different,BYTE* dest) {
                return retries.Confirm(160,at,count,different,dest,
                    [&](unsigned pass,DWORD start,DWORD length,BYTE* out) {
                        if (scenario==4 && pass==1) return false;
                        return from(pass ? secondPass : scenario==2 ? initial : disc)(start,length,out);
                    });
            };
            const auto a=CompareAudio(160,from(source),from(scenario==5?disc:initial),collect,block);
            const auto arResult=readback.Finish(a);
            const bool shouldMatch=scenario<2 || scenario==5;
            const auto advice=ReadbackAdvice(shouldMatch ? Recording::Verified : Recording::Differences,
                a.confirmedDifference, false);
            test(advice.action==(shouldMatch ? DiscAdvice::Action::None : scenario==2 ?
                DiscAdvice::Action::Replace : DiscAdvice::Action::Test),
                "only agreeing rereads that still differ from the BIN recommend a replacement");
            test(a.shift==delta && retries.audioBlocks==(scenario==5?0u:1u) &&
                (shouldMatch ? (a.match==same && arResult==Database::Verified) :
                    (a.match==diff && a.firstDifference==47 && arResult!=Database::Verified)),
                scenario==0 ? "a positive offset survives a transient read and AccurateRip sees confirmed PCM" :
                scenario==1 ? "a negative offset survives confirmation without offsetting the AR capture twice" :
                scenario==2 ? "repeated damage remains a readback difference" :
                scenario==3 ? "one good retry cannot hide disagreement" :
                scenario==4 ? "a failed second retry cannot promote a mismatch" :
                "clean audio avoids all extra reads");
        }
        {
            ReadbackRetries edgeReads(details);
            std::vector<BYTE> region(24*AUDIO_SECTOR_SIZE);
            bool safe=true;
            for (DWORD at : {0ul,144ul}) {
                const DWORD count=std::min<DWORD>(24,160-at);
                safe &= edgeReads.Confirm(160,at,count,at,region.data(),
                    [&](unsigned,DWORD pos,DWORD length,BYTE* out) {
                        return length<=27 && pos+length<=160 && from(source)(pos,length,out);
                    });
                safe &= !memcmp(region.data(),source.data()+at*AUDIO_SECTOR_SIZE,count*AUDIO_SECTOR_SIZE);
            }
            test(safe,"confirmation respects sector zero, transfer limits and the final partial block");
            unsigned transfers=0;
            const auto retryRead=[&](unsigned,DWORD pos,DWORD length,BYTE* out) {
                ++transfers;
                return from(source)(pos,length,out);
            };
            for (unsigned i=0; i<6; ++i) edgeReads.Confirm(160,24,24,24,region.data(),retryRead);
            const unsigned beforeLimit=transfers;
            test(edgeReads.audioBlocks==8 && !edgeReads.Confirm(160,24,24,24,region.data(),retryRead)
                && transfers==beforeLimit,"reaching the retry budget stops further audio rereads");
        }
        // Neither an inconsistent probe nor a broken source file should
        // prevent the independent database check of the recorded sectors.
        for (int scenario : {0,1,2}) {
            BurnAccurateRip independent(details);
            const auto observer=independent.Prepare(sample,same,fetch);
            int probes=0;
            const auto unstable=[&](DWORD at,DWORD count,BYTE* dst) {
                if (count==1 && ++probes==1) {
                    if (scenario==0) {
                        memcpy(dst,source.data()+at*AUDIO_SECTOR_SIZE+4,AUDIO_SECTOR_SIZE);
                        return true;
                    }
                    if (scenario==1) return false;
                }
                if (scenario==2 && count>1 && at>=24) return false;
                return from(source)(at,count,dst);
            };
            const auto local=CompareAudio(sample.sectors,unstable,from(source),observer);
            const auto db=independent.Finish(local);
            test(local.match==unknown && local.shift==0 && db==Database::Verified &&
                WithDatabase(Verdict(same,same,same,local,true),db)==Recording::Inconclusive,
                scenario==0 ? "conflicting probes still allow a full independent AccurateRip check" :
                scenario==1 ? "an unreadable BIN probe does not discard readable disc sectors" :
                "a later BIN failure leaves local audio incomplete while AccurateRip still verifies");
        }
        {
            std::ostringstream incompleteLog;
            BurnAccurateRip interrupted(incompleteLog);
            const auto receive=interrupted.Prepare(sample,same,fetch);
            const auto failedRead=[](DWORD,DWORD,BYTE*){return false;};
            const auto incompleteAudio=CompareAudio(sample.sectors,failedRead,
                [&](DWORD at,DWORD count,BYTE* dest){return at<24 && from(source)(at,count,dest);},receive);
            test(incompleteAudio.match==unknown && interrupted.Finish(incompleteAudio)==Database::Inconclusive &&
                incompleteLog.str().find("Read 24 of 160 sectors")!=std::string::npos,
                "independent AccurateRip capture stops at an actual disc read failure");
        }
        {
            // A long track enables the existing Frame450 mismatch decision.
            Image longer;
            longer.sectors=560;
            longer.tracks={{1,0,0}};
            std::vector<BYTE> recorded(longer.sectors*AUDIO_SECTOR_SIZE);
            for (auto& b : recorded) b=BYTE(rng());
            std::ostringstream mismatchLog;
            BurnAccurateRip referenceCheck(mismatchLog);
            auto receive=referenceCheck.Prepare(longer,same,[](DiscInfo&,auto& records) {
                records={{{60,12345,9999,true}}};
                return true;
            });
            const auto localAudio=CompareAudio(longer.sectors,from(recorded),from(recorded),receive);
            const auto reference=referenceCheck.Finish(localAudio);
            const auto combined=WithDatabase(Verdict(same,unknown,same,localAudio,true),reference);
            test(localAudio.match==same && reference==Database::Mismatch &&
                combined==Recording::ReferenceMismatch && RecordingOutcome(combined)==3 &&
                std::string(Describe(combined)).find("AccurateRip mismatch")!=std::string::npos &&
                std::string(Describe(combined)).find("Source matched")==std::string::npos &&
                WithDatabase(Recording::Differences,reference)==Recording::Differences &&
                WithDatabase(Recording::Failed,reference)==Recording::Failed,
                "a confirmed AccurateRip mismatch outranks an unknown pregap without claiming a local match");

            // A persistent BIN difference outside the first-track CRC must
            // survive while a later transient disc read is still recovered.
            constexpr DWORD width=AUDIO_SECTOR_SIZE;
            std::vector<std::vector<BYTE>> sectors;
            for (auto it=recorded.begin(); it!=recorded.end(); it+=width)
                sectors.emplace_back(it,it+width);
            uint32_t crc1=0,crc2=0,probe=0,unused=0;
            test(AccurateRip::CalculateCRCs(sectors,1,1,crc1,crc2) &&
                AccurateRip::CalculateCRCs({sectors[450]},2,3,probe,unused),
                "multi-block readback fixture has an independent pressing reference");
            auto binCopy=recorded,initial=recorded;
            binCopy[2*width+44]^=1;
            initial[47*width+22]^=1;
            for (bool useDatabase : {false,true}) {
                ReadbackRetries retries(mismatchLog);
                BurnAccurateRip check(mismatchLog);
                ObserveAudio collect;
                if (useDatabase) collect=check.Prepare(longer,same,[&](DiscInfo&,auto& records) {
                    records={{{61,crc2,probe,true}}};
                    return true;
                });
                const auto audio=CompareAudio(longer.sectors,from(binCopy),from(initial),collect,
                    [&](DWORD at,DWORD count,DWORD different,BYTE* block) {
                        return retries.Confirm(longer.sectors,at,count,different,block,
                            [&](unsigned,DWORD pos,DWORD length,BYTE* out) {
                                return from(recorded)(pos,length,out);
                            });
                    });
                const auto db=useDatabase ? check.Finish(audio) : Database::Skipped;
                test(retries.audioBlocks==2 && audio.match==diff && audio.firstDifference==2 &&
                    (!useDatabase || db==Database::Verified) &&
                    WithDatabase(Verdict(same,same,same,audio,true),db)==Recording::Differences,
                    useDatabase ? "later transient audio recovers for AccurateRip without erasing the first BIN difference" :
                        "a persistent difference keeps later recovery active without an AccurateRip reference");
            }
            auto manyErrors=recorded;
            for (DWORD at=2; at<longer.sectors; at+=24) manyErrors[at*width]^=1;
            unsigned attempts=0;
            DWORD received=0;
            bool inOrder=true;
            const auto limited=CompareAudio(longer.sectors,from(recorded),from(manyErrors),
                [&](DWORD at,DWORD count,const BYTE* data) {
                    inOrder &= at==received && !memcmp(data,manyErrors.data()+at*width,count*width);
                    received+=count;
                },[&](DWORD,DWORD,DWORD,BYTE*) { ++attempts; return false; });
            test(limited.match==diff && limited.firstDifference==2 && attempts==8 &&
                inOrder && received==longer.sectors,
                "eight retry attempts bound repeated errors while the observer still receives every disc sector");
        }
        BurnAccurateRip damage(details);
        const auto observe=damage.Prepare(sample,same,fetch);
        disc=source;
        disc[47*AUDIO_SECTOR_SIZE+22]^=1;
        auto damagedAudio=CompareAudio(160,from(source),from(disc),observe);
        test(damagedAudio.match==diff && damagedAudio.firstDifference==47 &&
            damage.Finish(damagedAudio)!=Database::Verified &&
            details.str().find("AccurateRip incomplete")==std::string::npos,
            "a damaged readback cannot verify using reference BIN bytes and retains the first difference");
        BurnAccurateRip shortRead(details);
        const auto readPart=shortRead.Prepare(sample,same,fetch);
        readPart(0,1,source.data());
        test(shortRead.Finish(exact)==Database::Inconclusive &&
            details.str().find("Read 1 of 160 sectors")!=std::string::npos,
            "a short read never hashes an incomplete recording");
        BurnAccurateRip skipped(details), offline(details), absent(details);
        const int before=requests;
        test(!skipped.Prepare(sample,diff,fetch) && requests==before &&
            skipped.Finish(exact)==Database::Skipped &&
            !offline.Prepare(sample,same,[](DiscInfo&,auto&){return false;}) &&
            offline.Finish(exact)==Database::Unavailable &&
            !absent.Prepare(sample,same,[](DiscInfo& d,auto&){d.accurateRipLookupAttempted=true;return false;}) &&
            absent.Finish(exact)==Database::NoRecords,
            "TOC mismatch suppresses lookup and unavailable service differs from no pressing");
        test(WithDatabase(Recording::Verified,Database::NoRecords)==Recording::Verified &&
            WithDatabase(Recording::VerifiedWithOffset,Database::Unavailable)==Recording::VerifiedWithOffset &&
            WithDatabase(Recording::VerifiedWithOffset,Database::Mismatch)==Recording::ReferenceMismatch &&
            RecordingOutcome(Recording::ReferenceMismatch)==3 &&
            WithDatabase(Recording::Differences,Database::Verified)==Recording::Differences &&
            WithDatabase(Recording::Inconclusive,Database::Verified)==Recording::Inconclusive,
            "database mismatches are visible and no database result overrides a failed local check");
        namespace fs=std::filesystem;
        const auto folder=fs::temp_directory_path()/("OptiScanBurnTest-"+std::to_string(GetCurrentProcessId()));
        const auto first=SaveBurnLog(folder,details.str()), secondLog=SaveBurnLog(folder,"another recording");
        std::ifstream input(first,std::ios::binary);
        std::string stored((std::istreambuf_iterator<char>(input)),{});
        input.close();
        test(!first.empty() && !secondLog.empty() && first!=secondLog && first.parent_path()==folder/L"BurnLogs" &&
            first.extension()==L".log" && stored.find(details.str())!=std::string::npos &&
            SaveBurnLog(first,"not a directory").empty(),
            "each burn log is separate, earlier details survive and a blocked directory fails cleanly");
        if (!first.empty()) fs::remove(first);
        if (!secondLog.empty()) fs::remove(secondLog);
        fs::remove(folder/L"BurnLogs");
        fs::remove(folder);
    }
    // Optional read-only integration check for the 12-track preservation fixture.
    wchar_t fixture[32768]{};
    const DWORD n=GetEnvironmentVariableW(L"OPTISCAN_TEST_PREGAP_SUB",fixture,32768);
    if (n && n<32768) {
        const std::filesystem::path file(fixture);
        std::string associationError;
        BurnSource sourceCheck;
        test(sourceCheck.Check(std::filesystem::path(file).replace_extension(L".bin").wstring(),
            std::filesystem::path(file).replace_extension(L".cue").wstring(), file.wstring(),
            associationError)==BurnSource::State::Associated, "12-track image passes CUE and manifest validation");
        if (!associationError.empty()) std::cout << associationError << '\n';
        Image album;
        album.mode=BurnMode::Archival;
        album.sectors=176830;
        album.tracks={{1,32,0},{2,14937,14927},{3,29797,29797},{4,52305,52280},{5,63312,63312},
            {6,75240,75200},{7,87245,87172},{8,102692,102647},{9,117460,117457},
            {10,130967,130967},{11,146267,146172},{12,163202,163197}};
        const bool valid=album.Load(fixture,running);
        std::cout<<"Raw fixture: "<<album.reason<<" "<<album.Changes()<<" repairs="<<album.repaired<<'\n';
        test(valid && album.repaired==135 && album.tracks[2].edge==29800 &&
            album.tracks[2].index01==29802 && album.tracks[3].edge==52280 &&
            album.tracks[4].index01==63315 && album.tracks[6].index01==87244 &&
            album.tracks[9].index01==130970, "12-track SUB preserved with selective repairs");
        if (valid) {
            const auto read=[&](DWORD at){return ReadPosition(album,at);};
            bool allBoundaries=true, capturedClocks=true;
            for (const auto& t:album.tracks) {
                const auto check=Compare(t,read);
                allBoundaries &= check.gap==Match::Same && check.index==Match::Same;
                capturedClocks &= CheckCapturedTiming(album,t,read)==same;
            }
            test(allBoundaries,"all 12 gap and Q boundaries agree on rendered DAO readback");
            test(capturedClocks,"12-track archival checks match source clocks across all captured TOC/Q offsets");
            const auto changedFirstCountdown=[&](DWORD at){
                auto p=read(at);
                if (at==29 && p) ++p->relative;
                return p;
            };
            test(read(31) && read(31)->evidence==QEvidence::MatchingMetadata &&
                CheckCapturedTiming(album,album.tracks.front(),changedFirstCountdown)==diff,
                "12-track archive detects damage before the LBA 31 catalog packet");
            Image playback=album;
            playback.mode=BurnMode::Playback;
            test(playback.Load(fixture,running) && playback.repaired==135 &&
                PlaybackMatches(playback,album) && playback.Subcode(12)==album.Subcode(12) &&
                playback.Subcode(Program+playback.sectors)==album.Subcode(Program+album.sectors),
                "12-track playback validates Q clocks, P and R-W on every sector and preserves all identifiers");
            // Read-only streaming comparison, including the PCM around every
            // moved boundary. The two cursors must consume exactly the BIN.
            const auto bin=std::filesystem::path(file).replace_extension(L".bin");
            std::ifstream sourceFile(bin,std::ios::binary), reference(bin,std::ios::binary);
            // Use the original disc's known AR v2 records, without network access.
            const auto knownPressing=[](DiscInfo& info, auto& records) {
                if (AccurateRip::CalculateDiscID1(info)!=0x0011b45e ||
                    AccurateRip::CalculateDiscID2(info)!=0x00a43601 ||
                    AccurateRip::CalculateCDDBID(info)!=0xae09350c) return false;
                AccurateRipPressing pressing;
                for (uint32_t crc : std::array<uint32_t,12>{0x42a5ed39,0x7f7c20fe,0xe44876a0,
                    0x2e7aa32d,0x2f25aff5,0x1dc8a872,0xff373d1f,0x5a1474cb,0xe6c6a209,
                    0x724741c7,0x4ee61fb2,0x397d90e4}) pressing.push_back({61,crc});
                records.push_back(pressing);
                return true;
            };
            {
                std::ostringstream report;
                BurnAccurateRip check(report);
                const auto capture=check.Prepare(playback,same,knownPressing);
                DWORD cursor=0;
                const auto readPcm=[&](DWORD at,DWORD count,BYTE* dest){
                    if (at!=cursor || count!=1) return false;
                    ++cursor;
                    return bool(sourceFile.read(reinterpret_cast<char*>(dest),AUDIO_SECTOR_SIZE));
                };
                std::vector<BYTE> stream(24*Stride);
                std::array<char,AUDIO_SECTOR_SIZE> expectedPcm{};
                bool identical=playback.ready && sourceFile && reference;
                for (DWORD i=0; identical && i<playback.sectors; i+=24) {
                    const DWORD count=std::min<DWORD>(24,playback.sectors-i);
                    identical=Render(playback,ULONGLONG(Program+i)*Stride,stream.data(),count*Stride,readPcm);
                    for (DWORD j=0; identical && j<count; ++j) {
                        const auto* rendered=stream.data()+j*Stride;
                        identical=reference.read(expectedPcm.data(),AUDIO_SECTOR_SIZE) &&
                            !memcmp(expectedPcm.data(),rendered,AUDIO_SECTOR_SIZE);
                        if (capture) capture(i+j,1,rendered);
                    }
                }
                test(identical && cursor==playback.sectors && reference.peek()==std::char_traits<char>::eof(),
                    "12-track playback stream matches every PCM byte in the source BIN");
                const auto verified=check.Finish(exact);
                test(capture && verified==Database::Verified,
                    "12-track rendered PCM and original TOC verify against all known AccurateRip v2 records");
                if (verified!=Database::Verified) std::cout << report.str();
            }
            // Replay the reported Plextor symptoms using the known 12-track
            // image. Mask Q only in the initial window and flip a single byte
            // at the last sector of the 6096..6119 command in memory.
            {
                std::ostringstream retryReport;
                ReadbackRetries recovery(retryReport);
                const auto missingQ=[&](DWORD at) {
                    return recovery.Position(playback,at,
                        [&](DWORD begin,DWORD count,ReadbackRetries::Mode,
                            ScsiDrive::PregapReadStats&,bool retry)->std::vector<ScsiDrive::QPosition> {
                            if (!retry && (at==102647 || at==102691 || at==163197)) return {};
                            if (at<begin || at>=begin+count) return {};
                            const auto p=ReadPosition(playback,at);
                            if (!p || !p->IsPosition()) return {};
                            return {{at,p->track,p->index,retry?3:0,p->relative,true}};
                        });
                };
                bool restored=true;
                for (size_t idx : {7u,11u}) {
                    const auto target=playback.Expected(playback.tracks[idx]);
                    const auto end=idx==11?playback.sectors:playback.Expected(playback.tracks[idx+1]).edge;
                    const auto positions=Compare(target,missingQ);
                    restored &= positions.gap==same && positions.index==same &&
                        CheckTiming(target,end,missingQ)==same;
                }
                test(restored && recovery.qRecovered>=3,
                    "12-track readback recovers missing Q at 102647, 102691 and 163197");
                // Replay the later burn where INDEX 01 was still missing after
                // every wide retry. Keep the two surrounding countdown clocks.
                ReadbackRetries trackSeven(retryReport);
                ReadbackRetries::Samples samples;
                unsigned wideRetries=0;
                const auto readSeven=[&](DWORD at) {
                    if (!samples.contains(at))
                        samples[at]=trackSeven.Position(playback,at,
                            [&](DWORD,DWORD,ReadbackRetries::Mode,ScsiDrive::PregapReadStats&,bool retry)
                                ->std::vector<ScsiDrive::QPosition> {
                                if (retry) ++wideRetries;
                                if (at==87245) return {};
                                const auto p=ReadPosition(playback,at);
                                if (!p || !p->IsPosition()) return {};
                                return {{at,p->track,p->index,0,p->relative,true}};
                            });
                    return samples.at(at);
                };
                auto seven=CheckTrackQ(playback,6,same,readSeven);
                test(seven.gap==unknown && seven.index==unknown && seven.timing==unknown &&
                    wideRetries==9 && trackSeven.CanRecheck() && !samples.at(87245),
                    "12-track playback keeps track 7 inconclusive after nine failed Q retries at LBA 87245");
                BurnAccurateRip secondCheck(retryReport);
                const auto receive=secondCheck.Prepare(playback,same,knownPressing);
                std::ifstream fixturePcm(bin,std::ios::binary);
                const auto pcmRead=[&](DWORD at,DWORD count,BYTE* dest) {
                    fixturePcm.seekg(std::streamoff(at)*AUDIO_SECTOR_SIZE);
                    return bool(fixturePcm.read(reinterpret_cast<char*>(dest),
                        std::streamsize(count)*AUDIO_SECTOR_SIZE));
                };
                const auto simulated=[&](DWORD at,DWORD count,BYTE* dest) {
                    if (!pcmRead(at,count,dest)) return false;
                    if (at==6096 && count==24) dest[23*AUDIO_SECTOR_SIZE+1]^=4;
                    return true;
                };
                const auto confirmed=CompareAudio(playback.sectors,pcmRead,simulated,receive,
                    [&](DWORD at,DWORD count,DWORD different,BYTE* dest) {
                        return recovery.Confirm(playback.sectors,at,count,different,dest,
                            [&](unsigned,DWORD pos,DWORD length,BYTE* out){return pcmRead(pos,length,out);});
                    });
                unsigned focusedReads=0;
                const auto recoveredSeven=trackSeven.RecheckMissing(playback,samples,
                    [&](DWORD first,DWORD count,ReadbackRetries::Mode,ScsiDrive::PregapReadStats& stats,
                        bool retry)->std::vector<ScsiDrive::QPosition> {
                        ++focusedReads;
                        if (!retry || stats.trace.requested!=87245 || first>87245 || first+count<=87245) return {};
                        const auto p=ReadPosition(playback,87245);
                        if (!p || !p->IsPosition()) return {};
                        return {{87245,p->track,p->index,0,p->relative,true}};
                    });
                if (recoveredSeven) seven.Update(CheckTrackQ(playback,6,same,readSeven));
                test(recoveredSeven && focusedReads==2 && wideRetries==9 && trackSeven.qRecovered==1 &&
                    seven.gap==same && seven.index==same && seven.timing==same &&
                    samples.at(87173) && samples.at(87173)->relative==72 &&
                    ReadbackResult(playback,true,same,seven.gap,seven.index,seven.timing,confirmed)==Recording::Verified &&
                    retryReport.str().find("Q LBA 87245 after audio readback")!=std::string::npos,
                    "12-track post-audio Q recheck confirms the 72-frame pregap and INDEX 01 at 87245");
                test(receive && confirmed.match==same && recovery.audioBlocks==1 &&
                    secondCheck.Finish(confirmed)==Database::Verified &&
                    retryReport.str().find("Initial audio difference at source LBA 6119")!=std::string::npos,
                    "12-track transient error at LBA 6119 retains first evidence and verifies all original AR records");
            }
            const DWORD gaps[]{32,10,2,25,3,40,72,45,3,3,95,5};
            const auto plannedSAO=cueLayout(playback);
            bool allPlayback=playback.ready;
            std::vector<int> mismatches;
            for (size_t i=0; i<album.tracks.size(); ++i) {
                const auto& t=album.tracks[i];
                const auto target=playback.Expected(playback.tracks[i]);
                const DWORD end=i+1<album.tracks.size()?album.tracks[i+1].cueEdge:album.sectors;
                const auto playbackEnd=i+1<playback.tracks.size()?playback.Expected(playback.tracks[i+1]).edge:playback.sectors;
                const auto positions=[&](DWORD at){return ReadPosition(playback,at);};
                const auto boundaries=Compare(target,positions);
                allPlayback &= plannedSAO[i].startLBA==t.toc && plannedSAO[i].pregapLBA==target.edge &&
                    plannedSAO[i].endLBA+1==playbackEnd && target.index01==t.toc && target.index01-target.edge==gaps[i] &&
                    boundaries.gap==same && boundaries.index==same && CheckTiming(target,playbackEnd,positions)==same;
                if (CheckTiming(t,end,read)==diff) mismatches.push_back(t.number);
            }
            test(allPlayback && mismatches==std::vector<int>{3,5,7,10},
                "12-track playback matches all recovered durations and TOC starts, archival flags TOC/Q on 3,5,7,10");
            {
                auto damagedQ=album;
                damagedQ.mode=BurnMode::Playback;
                SetRelative(damagedQ,29799,39,3);
                test(damagedQ.Analyze(running) && damagedQ.tracks[2].unconfirmedClock &&
                    damagedQ.Expected(damagedQ.tracks[2]).edge==29797 &&
                    !cueLayout(damagedQ)[2].hasPregap && cueLayout(damagedQ)[4].pregapLBA==63309,
                    "12-track LBA 29799 conflicting countdown rejects the false three-frame gap only");
                auto conflictingId=album;
                conflictingId.mode=BurnMode::Playback;
                PutIsrc(conflictingId,75190,"USABC2600001");
                PutIsrc(conflictingId,75200,"USABC2600003");
                PutIsrc(conflictingId,75210,"USABC2600002");
                test(!conflictingId.Analyze(running) && !conflictingId.ready &&
                    conflictingId.reason.find("conflicting ISRC")!=std::string::npos &&
                    cueLayout(conflictingId)[2].pregapLBA==29795 && cueLayout(conflictingId)[4].pregapLBA==63309 &&
                    cueLayout(conflictingId)[6].pregapLBA==87173 && cueLayout(conflictingId)[9].pregapLBA==130964 &&
                    conflictingId.Expected(conflictingId.tracks[2]).edge==29795,
                    "12-track SAO retains the recovered durations after a track 6 ISRC conflict");
            }
            const auto expected=album.Changes();
            // Introduce an unrepairable interior error only in the memory copy.
            album.sub[1000][40]^=0x40;
            album.sub[1000][41]^=0x40;
            test(!album.Analyze(running) && album.partial && !album.ready &&
                album.Changes()==expected, "12-track SAO warnings survive an unrelated bad packet");
        }
    }
    return failures;
}
