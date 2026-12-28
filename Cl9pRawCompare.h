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

inline bool ReadNumber(std::istringstream& in,unsigned& n) {
    std::string token;
    return (in>>token) && Number(token,n);
}

// Validate the optical record that authorizes a raw match, including the
// formatted Q evidence. A truncated "D" alone is not a complete warning.
using OpticalRows=std::map<unsigned,Cl99Servo::OpticalCheck>;
inline bool ReadOptical(std::istringstream& in,unsigned total,OpticalRows& rows) {
    Cl99Servo::OpticalCheck o;
    unsigned at;
    std::string mark,count;
    if (!ReadNumber(in,at) || at%75 || at>=total || total-at<75 || !(in>>mark) ||
        !ReadNumber(in,o.usable) || !ReadNumber(in,o.high) || !ReadNumber(in,o.qVisits) ||
        !(in>>count) || o.usable>7 || (o.high & ~o.usable) || o.qVisits>Cl99Servo::Visits)
        return false;
    if (mark=="D") {
        if (o.Mark()!='+') return false;
        o.repeated=true;
    } else if (mark.size()!=1 || mark[0]!=o.Mark()) return false;
    if (o.qVisits==Cl99Servo::Visits) {
        unsigned n;
        if (!Number(count,n) || n>75) return false;
        for (unsigned i=0;i<n;++i) {
            unsigned lba;
            if (!ReadNumber(in,lba) || lba<at || lba>=at+75 || o.qFailures[lba-at]) return false;
            o.qFailures[lba-at]=Cl99Servo::Visits;
        }
    } else if (count!="-1") return false;
    return (in>>std::ws).eof() && rows.emplace(at,o).second;
}

// Only event rows count. Require a complete, unduplicated set of seconds
// for each recorded event and the original three-of-four visit threshold.
struct Event {
    unsigned first=0,next=0,end=0,remaining=0,nearby=0,controls=0;
    struct Summary { unsigned first,end,corroborated; };
    std::vector<Summary> summaries;
    std::set<unsigned> seenControls,allControls;
    bool Complete() const { return next==end && !remaining && !nearby && !controls; }

    bool Start(std::istringstream& in,unsigned total) {
        std::string verdict,count;
        const auto previousEnd=end;
        if (!Complete() || !ReadNumber(in,first) || !ReadNumber(in,end) ||
            !(in>>verdict>>count) || first<previousEnd || first>=end ||
            end>total || first%75 || end%75) return false;
        seenControls.clear();
        if (verdict=="unavailable" && count=="-") {
            next=end;
            std::string a,b,c;
            return (in>>a>>b>>c) && a=="-" && b=="-" && c=="-";
        }
        next=first;
        unsigned matched;
        if (!Number(count,remaining) || remaining>end-first ||
            !ReadNumber(in,matched) || !ReadNumber(in,nearby) || !ReadNumber(in,controls) ||
            matched>remaining || controls>6 || nearby>75*controls) return false;
        summaries.push_back({first,end,matched});
        if (verdict=="unavailable") {
            // Only older completed low-control exports used a numeric count here.
            std::string note;
            return controls<3 && std::getline(in,note) && note==" Too little nearby comparison data.";
        }
        return verdict=="disc_local" || verdict=="widespread" || verdict=="inconclusive";
    }

    bool Read(std::istringstream& in,Rows& rows,unsigned total) {
        unsigned at,visits,bad,count;
        std::string role;
        if (!ReadNumber(in,at) || !(in>>role) || !ReadNumber(in,visits) ||
            !ReadNumber(in,bad) || !ReadNumber(in,count) || visits!=4 || count>75 || bad>300 ||
            at%75 || at>=total || total-at<75) return false;
        // Validate control evidence too, but never use it for a match.
        const bool control=role=="control";
        if (control) {
            if (!controls || count>nearby || (first<=at && at<end) || !seenControls.insert(at).second)
                return false;
            allControls.insert(at);
            --controls;
            nearby-=count;
        } else {
            if (role!="event" || at!=next || next>=end || count>remaining || rows.contains(at)) return false;
            remaining-=count;
            next+=75;
        }
        Sites sites;
        std::array<bool,75> seen{};
        unsigned reads=0;
        for (unsigned k=0;k<count;++k) {
            unsigned lba,j,other,mask;
            std::string token;
            if (!(in>>token)) return false;
            std::string_view rest=token;
            const auto field=[&](unsigned& n) {
                const auto sep=rest.find(':');
                if (sep==std::string_view::npos || !Number(rest.substr(0,sep),n)) return false;
                rest.remove_prefix(sep+1);
                return true;
            };
            if (!field(lba) || !field(j) || !field(other) || !Number(rest,mask) ||
                lba<at || lba>=at+75 || seen[lba-at] || j>=other || other>96 ||
                mask>15 || std::popcount(mask)<3) return false;
            seen[lba-at]=true;
            reads+=std::popcount(mask);
            if (!control) sites.push_back({lba,Cl99Servo::Byte(j),Cl99Servo::Byte(other),Cl99Servo::Byte(mask)});
        }
        if (reads>bad || !(in>>std::ws).eof()) return false;
        if (!control) rows.emplace(at,std::move(sites));
        return true;
    }

    bool Consistent(const Rows& rows,const OpticalRows& optical) const {
        if (!Complete()) return false;
        for (const auto& [at,o]:optical)
            if ((o.repeated || o.Mark()=='+') && allControls.contains(at)) return false;
        for (const auto& s:summaries) {
            unsigned matched=0;
            for (unsigned at=s.first;at<s.end;at+=75) {
                const auto o=optical.find(at);
                const auto row=rows.find(at);
                if (o==optical.end() || !o->second.repeated || row==rows.end()) return false;
                for (const auto& site:row->second)
                    if (o->second.qFailures[site.lba-at]==Cl99Servo::Visits) ++matched;
            }
            if (matched!=s.corroborated) return false;
        }
        return true;
    }
};

struct Peer {
    Rows rows;
    bool legacy=false;
    std::string reason;

    bool Parse(std::istream& in,bool jitter,unsigned total,const std::string& layout,
               const std::vector<Cl9pTrackCheck>& tracks) {
        rows.clear();
        reason.clear();
        legacy=false;
        Rows evidence;
        std::string line;
        if (!std::getline(in,line) || line!="# completed=true" || layout.empty()) return false;
        Event event;
        std::map<std::string,std::string> meta;
        OpticalRows optical;
        std::vector<bool> matched(tracks.size());
        while (std::getline(in,line) && line.starts_with("# ")) {
            const auto cut=line.find('=');
            if (cut==std::string::npos) continue;
            const auto key=line.substr(2,cut-2);
            const auto value=line.substr(cut+1);
            if (key=="raw_pw" || key=="raw_second") {
                std::istringstream fields(value);
                if (key=="raw_pw" ? !event.Start(fields,total) : !event.Read(fields,evidence,total)) return false;
            } else if (key=="optical") {
                std::istringstream fields(value);
                if (!ReadOptical(fields,total,optical)) return false;
            } else if (key=="completed") return false;
            else if (key=="raw_toc" || key=="drive" || key=="samples" || key=="whole_seconds_planned" ||
                     key=="trailing_sectors_excluded" || key=="q_sectors_traversed" ||
                     key=="q_sectors_planned" || key.starts_with("track_")) {
                if (!meta.emplace(key,value).second) return false;
            }
        }
        if (!event.Consistent(evidence,optical) || meta["drive"]!="ATAPI iHAS124 F CL9P") return false;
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
        for (auto it=evidence.begin();it!=evidence.end();) {
            const auto at=it->first;

            if (legacy) {
                DWORD cursor=at;
                for (size_t i=0;i<tracks.size();++i)
                    if (matched[i] && tracks[i].first<=cursor && cursor<tracks[i].end) cursor=tracks[i].end;
                if (cursor<at+75) { it=evidence.erase(it); continue; }
            }
            ++it;
        }
        rows=std::move(evidence);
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
