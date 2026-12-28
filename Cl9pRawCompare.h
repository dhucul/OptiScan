#pragma once
#include "Cl9pTrackChecks.h"
#include <bit>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

// Compare recorded subchannel evidence only. No drive commands, PCM reads or
// changes to the optical, C2 or AccurateRip verdicts.
namespace Cl9pCompare {
using Sites=std::vector<Cl99Servo::RawSite>;
using Rows=std::map<unsigned,Sites>;

inline std::string Layout(const DiscInfo& disc,DWORD sectors) {
    std::vector<Cl9pTrackCheck> tracks;
    if (disc.sessionCount==1)
        Cl9pJitter::SelectAudioTracks(disc,sectors,tracks,[](const auto&){return true;});
    if (tracks.empty()) return {};
    std::ostringstream key;
    key << sectors;
    for (const auto& t:tracks) key << ' ' << t.first;
    return key.str();
}

// Older exports omit the complete TOC. Require identical verified track
// number, limits and BOTH full-track checksums for every sector compared.
inline bool SameTrack(const std::string& line,const Cl9pTrackCheck& t) {
    if (t.Mark()!=PeakMark::Verified) return false;
    std::ostringstream prefix,checksums;
    prefix << "start " << t.first << " end_exclusive " << t.end
           << " paired " << t.end-t.first << " c2 0 pcm_diff 0 disputed 0 tail20 ";
    checksums << " reference 1 result verified v1 " << std::hex << std::setfill('0')
              << std::setw(8) << t.v1 << " v2 " << std::setw(8) << t.v2 << " confidence1 ";
    if (!line.starts_with(prefix.str())) return false;
    const auto start=prefix.str().size();
    const auto split=line.find(' ',start);
    const auto expected=checksums.str();
    if (split==std::string::npos || line.compare(split,expected.size(),expected)!=0) return false;
    unsigned tail,c1,c2;
    std::string label;
    std::istringstream status(line.substr(split+expected.size()));
    const auto n=std::from_chars(line.data()+start,line.data()+split,tail);
    return n.ec==std::errc{} && n.ptr==line.data()+split && tail<=t.paired &&
           (status>>c1>>label>>c2) && label=="confidence2" && (c1 || c2) && (status>>std::ws).eof();
}

inline bool Number(std::string_view text,unsigned& n) {
    const auto end=text.data()+text.size();
    auto r=std::from_chars(text.data(),end,n);
    return r.ec==std::errc{} && r.ptr==end;
}

// Only event rows count. Require a complete, unduplicated set of seconds
// for each recorded event and the original three-of-four visit threshold.
struct Event {
    unsigned next=0,end=0,remaining=0;
    bool Complete() const { return next==end && !remaining; }

    bool Start(std::istringstream& in,unsigned total) {
        std::string verdict,count;
        if (!Complete() || !(in>>next>>end>>verdict>>count) || next>=end || end>total ||
            next%75 || end%75) return false;
        if (verdict=="unavailable" && count=="-") { next=end; return true; }
        if (!Number(count,remaining) || remaining>end-next) return false;
        if (verdict=="unavailable") {
            // Older exports mislabeled completed reads with fewer than three
            // controls. Require that exact record and still validate every event row.
            unsigned matched,nearby,controls;
            std::string note;
            return (in>>matched>>nearby>>controls) && matched<=remaining && controls<3 &&
                   nearby<=75*controls && std::getline(in,note) && note==" Too little nearby comparison data.";
        }
        return verdict=="disc_local" || verdict=="widespread" || verdict=="inconclusive";
    }

    bool Read(std::istringstream& in,Rows& rows) {
        unsigned at,visits,bad,count;
        std::string role;
        if (!(in>>at>>role>>visits>>bad>>count) || visits!=4 || count>75 || bad>300) return false;
        if (role=="control") return true;
        if (role!="event" || at!=next || next>=end || count>remaining || rows.contains(at)) return false;
        auto& sites=rows[at];
        std::array<bool,75> seen{};
        unsigned reads=0;
        for (unsigned k=0;k<count;++k) {
            unsigned lba,j,other,mask;
            char a,b,c;
            if (!(in>>lba>>a>>j>>b>>other>>c>>mask) || a!=':' || b!=':' || c!=':' ||
                lba<at || lba>=at+75 || seen[lba-at] || j>=other || other>96 ||
                mask>15 || std::popcount(mask)<3) return false;
            seen[lba-at]=true;
            reads+=std::popcount(mask);
            sites.push_back({lba,Cl99Servo::Byte(j),Cl99Servo::Byte(other),Cl99Servo::Byte(mask)});
        }
        remaining-=count;
        next+=75;
        return reads<=bad && (in>>std::ws).eof();
    }
};

struct Peer {
    Rows rows;
    bool legacy=false;
    std::string reason;

    bool Parse(std::istream& in,bool jitter,unsigned total,const std::string& layout,
               const std::vector<Cl9pTrackCheck>& tracks) {
        std::string line;
        if (!std::getline(in,line) || line!="# completed=true" || layout.empty()) return false;
        Event event;
        std::map<std::string,std::string> meta;
        std::set<unsigned> warnings;
        std::vector<bool> matched(tracks.size());
        while (std::getline(in,line) && line.starts_with("# ")) {
            const auto cut=line.find('=');
            if (cut==std::string::npos) continue;
            const auto key=line.substr(2,cut-2);
            const auto value=line.substr(cut+1);
            if (key=="raw_pw" || key=="raw_second") {
                std::istringstream fields(value);
                if (key=="raw_pw" ? !event.Start(fields,total) : !event.Read(fields,rows)) return false;
            } else if (key=="optical") {
                std::istringstream fields(value);
                unsigned at;
                char mark;
                if (!(fields>>at>>mark)) return false;
                if (mark=='D' && (at%75 || at>=total || !warnings.insert(at).second)) return false;
            } else if (key=="completed") return false;
            else if (key=="raw_toc" || key=="drive" || key=="samples" || key=="whole_seconds_planned" ||
                     key=="trailing_sectors_excluded" || key=="q_sectors_traversed" ||
                     key=="q_sectors_planned" || key.starts_with("track_")) {
                if (!meta.emplace(key,value).second) return false;
            }
        }
        if (!event.Complete() || meta["drive"]!="ATAPI iHAS124 F CL9P") return false;
        // Check the actual exported rows through EOF, including the final
        // sector. A partial or truncated file can still start with completed=true.
        if (jitter) {
            if (!line.starts_with("lba,raw_jitter_candidate,") ||
                meta["samples"]!=std::to_string(total/75) || meta["whole_seconds_planned"]!=meta["samples"] ||
                meta["trailing_sectors_excluded"]!=std::to_string(total%75)) return false;
        } else if (!line.starts_with("host_start_lba,q_sectors,q_matches,") ||
                   meta["q_sectors_traversed"]!=std::to_string(total) ||
                   meta["q_sectors_planned"]!=std::to_string(total)) return false;
        const auto commas=std::count(line.begin(),line.end(),',');
        unsigned next=0;
        while (std::getline(in,line)) {
            const auto pos=line.find(',');
            unsigned at,n=75;
            if (in.eof() || pos==std::string::npos || std::count(line.begin(),line.end(),',')!=commas ||
                !Number(std::string_view(line).substr(0,pos),at) || at!=next) return false;
            if (!jitter && !Number(std::string_view(line).substr(pos+1,line.find(',',pos+1)-pos-1),n)) return false;
            if (!n || n>total-next) return false;
            next+=n;
        }
        if (!in.eof() || in.bad() || next!=(jitter ? total/75*75 : total)) return false;
        legacy=!meta.contains("raw_toc");
        if (!legacy && meta["raw_toc"]!=layout) return false;
        for (size_t i=0;i<tracks.size();++i) {
            const auto& t=tracks[i];
            const auto it=meta.find("track_"+std::to_string(t.number));
            matched[i]=it!=meta.end() && SameTrack(it->second,t);
            if (!legacy && it!=meta.end() && t.Mark()==PeakMark::Verified &&
                it->second.find(" result verified ")!=std::string::npos && !matched[i]) return false;
        }
        for (auto it=rows.begin();it!=rows.end();) {
            const auto at=it->first;
            if (!warnings.contains(at)) return false;
            if (legacy) {
                DWORD cursor=at;
                for (size_t i=0;i<tracks.size();++i)
                    if (matched[i] && tracks[i].first<=cursor && cursor<tracks[i].end) cursor=tracks[i].end;
                if (cursor<at+75) { it=rows.erase(it); continue; }
            }
            ++it;
        }
        return true;
    }
};

inline void Annotate(Cl99Servo::Rescan& group,const Peer& peer,bool currentJitter) {
    for (auto& s:group.seconds) s.matchMark=' ';
    for (auto& e:group.raw) {
        e.comparison.clear();
        if (e.rows.empty()) continue;
        const std::string label=currentJitter ? "Menu 33" : "Menu 31";
        if (!peer.reason.empty()) { e.comparison=label+peer.reason; continue; }
        unsigned seconds=0,here=0,there=0,exact=0,all=0;
        for (const auto& row:e.rows) {
            if (row.control || row.visits!=4 || row.lba<e.first || row.lba>=e.end) continue;
            const auto it=peer.rows.find(row.lba);
            if (it==peer.rows.end()) continue;
            ++seconds;
            here+=unsigned(row.sites.size());
            there+=unsigned(it->second.size());
            unsigned count=0;
            for (const auto& site:row.sites) {
                const auto found=std::find_if(it->second.begin(),it->second.end(),[&](const auto& s){
                    return s.lba==site.lba && s.slot==site.slot && s.secondSlot==site.secondSlot;
                });
                if (found==it->second.end()) continue;
                ++count;
                if (found->passes==15 && site.passes==15) ++all;
            }
            exact+=count;
            const auto s=std::lower_bound(group.seconds.begin(),group.seconds.end(),row.lba,
                [](const auto& sec,unsigned at){return sec.lba<at;});
            if (s!=group.seconds.end() && s->lba==row.lba)
                s->matchMark=char('0'+(std::min)(9u,count));
        }
        if (!seconds) {
            e.comparison=label+" has no comparable raw warning seconds here.";
            continue;
        }
        std::ostringstream text;
        text << "Menus 31 + 33   " << exact << (exact==1 ? " exact match in " : " exact matches in ")
             << seconds << " shared s"
             << "  (" << all << " on all 8 reads).\n    Raw sites in shared seconds   Menu 31 = "
             << (currentJitter ? here : there) << "   Menu 33 = " << (currentJitter ? there : here)
             << (peer.legacy ? "   Older log, verified tracks only." : "");
        e.comparison=text.str();
    }
}

inline void Prepare(const DiscInfo& disc,LiteOnMeasurementResult& result,
                    std::vector<Cl99Servo::Rescan>& groups,const std::vector<Cl9pTrackCheck>& tracks,
                    const std::filesystem::path& folder,bool jitter) {
    result.rawToc=Layout(disc,result.totalSectors);
    if (std::none_of(groups.begin(),groups.end(),[](const auto& g){return !g.raw.empty();})) return;
    Peer peer;
    const auto path=folder/(jitter ? L"fete_sweep.csv" : L"jitter_scan.csv");
    std::error_code ec;
    if (result.rawToc.empty()) peer.reason=" comparison skipped. Current TOC unavailable.";
    else if (!std::filesystem::is_regular_file(path,ec)) peer.reason=" comparison unavailable. Run it on this CD first.";
    else {
        std::ifstream in(path);
        if (!in || std::filesystem::file_size(path,ec)>16*1024*1024 ||
            !peer.Parse(in,!jitter,result.totalSectors,result.rawToc,tracks))
            peer.reason=" comparison skipped. Incompatible disc or incomplete log.";
    }
    for (auto& group:groups) Annotate(group,peer,jitter);
}
} // namespace Cl9pCompare
