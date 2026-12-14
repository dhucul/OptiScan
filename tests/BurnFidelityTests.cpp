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
    if ((q[0] & 15) != 1) return Point{0,0,-1,true};
    return Point{BcdToBin(q[1]), BcdToBin(q[2]),
        BcdToBin(q[3])*4500+BcdToBin(q[4])*75+BcdToBin(q[5])};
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
            test(read(31) && read(31)->sameMetadata &&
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
            std::ostringstream report;
            BurnAccurateRip check(report);
            const auto capture=check.Prepare(playback,same,[](DiscInfo& info, auto& records) {
                if (AccurateRip::CalculateDiscID1(info)!=0x0011b45e ||
                    AccurateRip::CalculateDiscID2(info)!=0x00a43601 ||
                    AccurateRip::CalculateCDDBID(info)!=0xae09350c) return false;
                AccurateRipPressing pressing;
                for (uint32_t crc : std::array<uint32_t,12>{0x42a5ed39,0x7f7c20fe,0xe44876a0,
                    0x2e7aa32d,0x2f25aff5,0x1dc8a872,0xff373d1f,0x5a1474cb,0xe6c6a209,
                    0x724741c7,0x4ee61fb2,0x397d90e4}) pressing.push_back({61,crc});
                records.push_back(pressing);
                return true;
            });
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
