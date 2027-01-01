#pragma once
#include "C2Sampling.h"
#include "PlayerCompatibility.h"
#include "ScsiDrive.h"
#include <array>

// Read-only cross-check. The accepted scan remains the extraction authority.
// A raw Q match requires the requested address, CRC, track, index and clock.
namespace BoundaryRescan {
struct Result {
    bool conflict=false;
    std::string text;
    std::vector<int> conflictingTracks;
};
struct Site {
    DWORD at;
    int target, expected;
    enum Kind { Previous, Pause, Program } kind;
    DWORD program;
    int matches=0;
    bool differs=false;
    std::optional<int> priorIndex;
};

template<class Drive, class Same, class Stop>
std::optional<Result> Run(Drive& drive, const DiscInfo& disc, const std::vector<int>& tracks,
                          Same same, Stop stop) {
    DiscRot::AudioRanges audio;
    if (stop() || !disc.mediaIdentity || !same()) return {};
    if (!C2Sampling::Programs(disc,audio))
        return Result{false,"Focused check unavailable for this audio layout."};
    std::vector<Site> sites;
    for (size_t i=0; i<disc.tracks.size(); ++i) {
        const auto& t=disc.tracks[i];
        if (!t.isAudio || std::find(tracks.begin(),tracks.end(),t.trackNumber)==tracks.end()) continue;
        const DWORD start=t.qIndexes ? t.qIndexes->index01LBA : t.startLBA;
        const DWORD edge=t.qIndexes ? t.qIndexes->index00LBA : t.pregapLBA;
        if (edge>start || start>t.endLBA) continue;
        if (edge && i && !t.pregapUnresolved && t.pregapStatus!=PregapStatus::TocOnly) {
            const auto& prev=disc.tracks[i-1];
            if (prev.isAudio && prev.session==t.session && prev.endLBA==edge-1)
                sites.push_back({edge-1,t.trackNumber,prev.trackNumber,Site::Previous,
                    prev.qIndexes ? prev.qIndexes->index01LBA : prev.startLBA});
        }
        if (edge<start && !t.pregapUnresolved && t.pregapStatus!=PregapStatus::TocOnly) {
            sites.push_back({edge,t.trackNumber,t.trackNumber,Site::Pause,start});
            if (start-edge>1) sites.push_back({start-1,t.trackNumber,t.trackNumber,Site::Pause,start});
        }
        sites.push_back({start,t.trackNumber,t.trackNumber,Site::Program,start});
    }
    if (sites.empty()) return Result{false,"No readable track start targets."};
    std::sort(sites.begin(),sites.end(),[](auto& a,auto& b){return a.at<b.at;});
    const auto space=C2Sampling::OutsideTargets(audio,sites,[](const auto& row){return row.at;});
    if (stop()) return {};
    std::vector<BYTE> page;
    int kb=0;
    if (drive.GetModePage2A(page) && page.size()>=14) kb=(page[12]<<8)|page[13];
    // The final pause frame can be zero or one. Both pause endpoints
    // and both passes must use the same convention for a given track.
    std::array<std::optional<int>,100> convention{};
    bool independent=true;
    std::ostringstream out;
    out << "Focused raw Q comparison with scanned boundaries (computer drive only)\n";
    for (int pass=1;pass<=2;++pass) {
        if (stop() || !same()) return {};
        const bool prepared=DiscRot::ReadEvictionSpace(space,DiscRot::EvictionSectors(kb),
            [&](DWORD first,DWORD count,BYTE* audio){return drive.ReadSectorsAudioOnly(first,count,audio);},stop);
        independent &= prepared;
        out << "Pass " << pass << (prepared ? " after cache preparation" : " (cache independence unverified)") << '\n';
        if (stop() || !same()) return {};
        for (auto& site:sites) {
            if (stop()) return {};
            ScsiDrive::PregapReadStats stats;
            const auto rows=drive.ReadPregapQBlock(site.at,1,ScsiDrive::PregapRead::RawPW,stats);
            out << "  Track " << site.target << " LBA " << site.at << " expected "
                << (site.kind==Site::Program ? "INDEX 01" : site.kind==Site::Pause ? "INDEX 00" : "previous program");
            if (rows.size()!=1 || !rows[0].crcChecked || rows[0].displacement || rows[0].lba!=site.at ||
                rows[0].relativeFrames<0) {
                out << " - no validated position\n";
                continue;
            }
            const auto& q=rows[0];
            const auto elapsed=static_cast<long long>(site.at)-site.program;
            bool ok=q.track==site.expected && !(q.control&4);
            if (site.kind==Site::Pause) {
                const auto delta=-elapsed-q.relativeFrames;
                auto& expected=convention[site.target];
                ok=ok && q.index==0 && (delta==0 || delta==1) && (!expected || *expected==delta);
                if (ok) expected=static_cast<int>(delta);
            } else {
                ok=ok && (site.kind==Site::Previous ? q.index>=1 : q.index==1) &&
                    q.relativeFrames==elapsed && (!site.priorIndex || *site.priorIndex==q.index);
                if (ok) site.priorIndex=q.index;
            }
            out << " - read track " << q.track << " index " << q.index << " relative " << q.relativeFrames
                << (ok ? " agrees\n" : " differs\n");
            site.matches+=ok;
            site.differs|=!ok;
        }
    }
    if (stop() || !same()) return {};
    Result result;
    int matched=0;
    for (const auto& site:sites) {
        matched+=site.matches==2;
        if (site.differs) {
            result.conflict=true;
            if (result.conflictingTracks.empty() || result.conflictingTracks.back()!=site.target)
                result.conflictingTracks.push_back(site.target);
        }
    }
    out << matched << "/" << sites.size() << " addresses agree twice"
        << (independent ? " after cache preparation." : ". Independence unverified.")
        << " No boundaries changed. Keep the stereo checks.";
    result.text=out.str();
    return result;
}
}
