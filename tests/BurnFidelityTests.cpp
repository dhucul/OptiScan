#define NOMINMAX
#include "BurnFidelity.h"
#include "BurnSource.h"
#include <filesystem>
#include <algorithm>
#include <iostream>
#include <random>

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
    test(!bad.Analyze(running) && !bad.ready, "ambiguous damage disables raw");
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
    test(Verdict(same,same,same,exact,true)==Recording::Verified &&
        RecordingOutcome(Recording::Verified)==0 && RecordingOutcome(Recording::Simulated)==0,
        "only verified recording or successful simulation completes normally");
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
        Verdict(same,same,same,shifted,true)==Recording::Inconclusive &&
        Verdict(same,same,same,exact,false)==Recording::Inconclusive,
        "missing evidence, offset edges or partial reference prevent a verified result");
    test(RecordingOutcome(Recording::Differences)==3 && RecordingOutcome(Recording::Inconclusive)==4 &&
        RecordingOutcome(Recording::Failed)==1, "dispatch keeps written, unverified and failed outcomes distinct");
    auto partial = Example();
    partial.sub[180][67] ^= 0x40;
    partial.sub[180][68] ^= 0x40;
    auto unchanged = partial.sub;
    test(!partial.Analyze(running) && !partial.ready && partial.partial && partial.sub==unchanged &&
        partial.Changes()==im.Changes() && !partial.reason.empty(),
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
            if (at==31) return Point{0,0,-1,true};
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
            const auto read=[&](DWORD at)->std::optional<Point>{
                auto q=Extract(album.Subcode(Program+at));
                if (!Valid(q)) return {};
                if ((q[0]&15)!=1) return Point{0,0,-1,true};
                return Point{BcdToBin(q[1]),BcdToBin(q[2]),BcdToBin(q[3])*4500+BcdToBin(q[4])*75+BcdToBin(q[5])};
            };
            bool allBoundaries=true;
            for (const auto& t:album.tracks) {
                const auto check=Compare(t,read);
                allBoundaries &= check.gap==Match::Same && check.index==Match::Same;
            }
            test(allBoundaries,"all 12 gap and Q boundaries agree on rendered DAO readback");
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
