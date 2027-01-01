#define NOMINMAX
#include "DiagnosticEvidence.h"
#include <fstream>
#include <charconv>
#include <cstdio>
#include <iomanip>
#include <sstream>

namespace Diagnostics {
namespace fs=std::filesystem;
namespace {
std::string Digest(const std::string& text) {
    std::ostringstream out;
    out<<std::hex<<HashBytes(reinterpret_cast<const BYTE*>(text.data()),text.size());
    return out.str();
}
std::string CandidateKey(const History& h);
std::string Encode(const History& h) {
    std::ostringstream out;
    out<<CandidateKey(h)<<' '<<h.score<<' '<<h.clusters<<' '<<std::quoted(h.confirmation)<<' '<<h.sites.size()<<'\n';
    if (!h.balancePlan.empty()) {
        out<<"R2 "<<h.speedRanges.size()<<'\n';
        for (auto [lo,hi]:h.speedRanges) out<<lo<<' '<<hi<<'\n';
    }
    for (auto [lba,flags]:h.sites) out<<lba<<' '<<flags<<'\n';
    return out.str();
}
constexpr unsigned followUpTypes=FollowUpTiming|FollowUpFailure|FollowUpC2|FollowUpDifferent;
// Legacy balance maps identify flagged locations but omit the reason. Use only
// positive observations from their detailed rows, and only as display labels
// for existing flags. Never infer failed reads from a count of successful reads.
void LegacyFollowUpLabels(std::ifstream& in,std::streamoff summaryStart,History& h) {
    if (std::none_of(h.sites.begin(),h.sites.end(),[](const auto& site) {
        return (site.second&FollowUpIssue) && !(site.second&followUpTypes);
    })) return;
    const auto length=(std::min)(summaryStart,std::streamoff{128*1024});
    std::string tail(static_cast<size_t>(length),' ');
    in.seekg(summaryStart-length);
    if (!in.read(tail.data(),length)) return;
    constexpr std::string_view header="\nPhase,RequestX,LBA,Region,Successful,QualifiedTimings,BestMs,WorstMs,C2,PCMDisagreement,TimingOutlier\n";
    const auto start=tail.rfind(header);
    const auto end=tail.rfind("\n--- Diagnostic history (UTC) ---\n");
    if (start==std::string::npos || end==std::string::npos || end<start+header.size()) return;
    std::istringstream rows(tail.substr(start+header.size(),end-start-header.size()));
    auto number=[](std::string_view field,DWORD& value) {
        const auto last=field.data()+field.size();
        const auto result=std::from_chars(field.data(),last,value);
        return result.ec==std::errc{} && result.ptr==last;
    };
    std::string line;
    while (std::getline(rows,line)) {
        if (!line.starts_with("retest,") && !line.starts_with("confirm,")) continue;
        if (std::count(line.begin(),line.end(),',')!=10) continue;
        std::istringstream fields(line);
        std::array<std::string,11> row;
        for (auto& field:row) std::getline(fields,field,',');
        DWORD at=0,c2=0;
        if (!number(row[2],at) || (!row[8].empty() && !number(row[8],c2)) ||
            (row[9]!="0" && row[9]!="1") || (row[10]!="0" && row[10]!="1")) continue;
        auto it=h.sites.find(at);
        if (it==h.sites.end() || !(it->second&FollowUpIssue)) continue;
        if (row[10]=="1") it->second|=FollowUpTiming;
        if (row[9]=="1") it->second|=FollowUpDifferent;
        if (c2) it->second|=FollowUpC2;
    }
}

bool CompatibleSpeeds(const History& a,const History& b) {
    if (a.balancePlan!=b.balancePlan || a.speedRanges.size()!=b.speedRanges.size() ||
        a.speedRequests!=b.speedRequests || a.speedRanges.size()!=a.speedRequests.size()) return false;
    // Compare the union across both runs and all phases at this request.
    std::map<int,std::pair<WORD,WORD>> combined;
    for (size_t i=0;i<a.speedRanges.size();++i) {
        auto& [low,high]=combined.try_emplace(a.speedRequests[i],a.speedRanges[i]).first->second;
        low=(std::min)({low,a.speedRanges[i].first,b.speedRanges[i].first});
        high=(std::max)({high,a.speedRanges[i].second,b.speedRanges[i].second});
        if (!WithinSpeedTolerance(low,high)) return false;
    }
    return true;
}

bool Load(const fs::path& path,const std::string& key,History& h,bool balance=false) {
    std::ifstream in(path,std::ios::binary|std::ios::ate);
    if (!in || in.tellg()<32) return false;
    const auto size=in.tellg();
    // Read only the bounded summary at the end, even for very large sector maps.
    in.seekg(-32,std::ios::end);
    std::string marker,hash;
    unsigned length=0;
    if (!(in>>marker>>length>>hash) || marker!="OSD1" || !length || length>12000000 ||
        std::streamoff(length)+32>size) return false;
    in.seekg(-32-std::streamoff(length),std::ios::end);
    std::string payload(length,' ');
    if (!in.read(payload.data(),length) || Digest(payload)!=hash) return false;
    std::istringstream rows(payload);
    std::string stored;
    unsigned count=0;
    if (!(rows>>stored>>h.score>>h.clusters>>std::quoted(h.confirmation)>>count) || stored!=key || count>450000) return false;
    if (!h.balancePlan.empty()) {
        size_t ranges=0;
        if (!(rows>>marker>>ranges) || marker!="R2" || ranges!=h.speedRanges.size()) return false;
        for (auto& [lo,hi]:h.speedRanges) {
            if (!(rows>>lo>>hi) || !WithinSpeedTolerance(lo,hi)) return false;
        }
    }
    const unsigned allowed=balance ? 4095u|followUpTypes : h.method.starts_with("MultiPass ") ? 32767u : 4095u;
    for (unsigned n=0;n<count;++n) {
        DWORD at; unsigned bits;
        if (!(rows>>at>>bits) || at>=450000 || (bits&~allowed) ||
            ((bits&followUpTypes) && !(bits&FollowUpIssue)) ||
            !h.sites.emplace(at,bits).second)
            return false;
    }
    if (!(rows>>std::ws).eof()) return false;
    if (balance) LegacyFollowUpLabels(in,std::streamoff(size)-32-length,h);
    return true;
}

// Use the UTC report stamp, which survives copying or syncing the report.
std::string LocalScanTime(const std::string& suffix) {
    constexpr auto unavailable="date and time unavailable";
    constexpr char pattern[]="########_######_###Z_####.txt";
    if (suffix.size()!=sizeof(pattern)-1) return unavailable;
    for (size_t i=0;i<suffix.size();++i) {
        if (pattern[i]=='#' ? suffix[i]<'0' || suffix[i]>'9' : suffix[i]!=pattern[i]) return unavailable;
    }
    SYSTEMTIME utc{},local{};
    FILETIME checked{};
    if (sscanf_s(suffix.c_str(),"%4hu%2hu%2hu_%2hu%2hu%2hu_%3huZ",
            &utc.wYear,&utc.wMonth,&utc.wDay,&utc.wHour,&utc.wMinute,&utc.wSecond,&utc.wMilliseconds)!=7 ||
        !SystemTimeToFileTime(&utc,&checked) || !SystemTimeToTzSpecificLocalTimeEx(nullptr,&utc,&local))
        return unavailable;
    constexpr const char* months[]={"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
    char formatted[64]{};
    std::snprintf(formatted,sizeof formatted,"%s %d, %d at %d:%02d:%02d %s (local)",
        months[local.wMonth-1],local.wDay,local.wYear,(local.wHour+11)%12+1,
        local.wMinute,local.wSecond,local.wHour<12 ? "AM" : "PM");
    return formatted;
}

bool MeasuresC2(const History& h) {
    return h.method.find("READ-CD-C2")!=std::string::npos || h.method.find("Plextor D8 C2")!=std::string::npos;
}

std::string FollowUpReason(unsigned flags) {
    std::string text;
    auto add=[&](unsigned flag,const char* label) {
        if (!(flags&flag)) return;
        if (!text.empty()) text+=", ";
        text+=label;
    };
    add(FollowUpTiming,"timing variation");
    add(FollowUpFailure,"failed read");
    add(FollowUpC2,"C2 pointers");
    add(FollowUpDifferent,"audio mismatch");
    return text.empty() ? "flagged (type unknown)" : text;
}

void CompareFollowUps(std::ostream& out,const History& old,const History& now) {
    // Follow-up targets can change. A missing flag does not establish recovery.
    std::set<DWORD> locations;
    size_t before=0,after=0;
    for (auto [at,bits]:old.sites) if (bits&FollowUpIssue) {locations.insert(at);++before;}
    for (auto [at,bits]:now.sites) if (bits&FollowUpIssue) {locations.insert(at);++after;}
    if (locations.empty()) return;
    const size_t shared=before+after-locations.size();
    out<<(after ? "  [WARN] " : "  ")<<"Follow-up checks: ";
    if (shared && shared==locations.size())
        out<<(shared==1 ? "same location" : "same "+std::to_string(shared)+" locations")<<" flagged in both scans";
    else if (!after) out<<"only the previous scan had flags";
    else if (!before) out<<"only the current scan had flags";
    else if (!shared) out<<"different locations flagged in each scan";
    else out<<before<<" flagged previously, "<<after<<" now, "<<shared<<" in both";
    out<<".\n";
    auto reason=[](const History& h,DWORD at) {
        const auto it=h.sites.find(at);
        return it!=h.sites.end() && (it->second&FollowUpIssue) ? FollowUpReason(it->second) : std::string{};
    };
    size_t shown=0;
    // Show recurring locations first, even if there are many one-off flags.
    for (bool common:{true,false}) {
        if (shown>=5) break;
        for (DWORD at:locations) {
            const auto previous=reason(old,at),current=reason(now,at);
            if (common!=(!previous.empty() && !current.empty())) continue;
            out<<"    LBA "<<at;
            if (at==0) out<<" (first sector)";
            if (previous==current) out<<": "<<current<<" in both scans";
            else if (previous.empty()) out<<": "<<current<<" (current scan only)";
            else if (current.empty()) out<<": "<<previous<<" (previous scan only)";
            else out<<": previously "<<previous<<", now "<<current;
            out<<'\n';
            if (++shown==5) break;
        }
    }
    if (locations.size()>shown) out<<"    Plus "<<locations.size()-shown<<" other flagged locations.\n";
}

std::string CompareBalance(const History& old,const History& now) {
    std::ostringstream out;
    const int change=now.score-old.score;
    out<<"  Primary balance score: "<<old.score<<" previously, "<<now.score<<" now (";
    if (change) out<<(change>0 ? "+" : "")<<change<<(std::abs(change)==1 ? " point" : " points");
    else out<<"unchanged";
    out<<")\n";

    struct Counts {
        unsigned before=0,after=0,both=0;
        void add(unsigned prior,unsigned current,unsigned mask) {
            before+=bool(prior&mask);
            after+=bool(current&mask);
            both+=bool(prior&mask) && bool(current&mask);
        }
    };
    const bool c2=MeasuresC2(now);
    unsigned primary=0,confirmed=0;
    Counts failed,pointers,timing,audio,repeated;
    for (auto [at,bits]:now.sites) {
        const auto it=old.sites.find(at);
        if (it==old.sites.end()) continue;
        const auto prior=it->second;
        if (prior&bits&Sampled) {
            ++primary;
            failed.add(prior,bits,Failure);
            if (c2) pointers.add(prior,bits,C2);
            timing.add(prior,bits,Timing);
            audio.add(prior,bits,Different);
        }
        if (prior&bits&Confirmed) {
            ++confirmed;
            repeated.add(prior,bits,Persistent);
        }
    }
    out<<"  Shared test locations: "<<primary<<" primary, "<<confirmed<<" confirmation\n";
    auto describe=[&](const char* label,const Counts& count) {
        if (!count.before && !count.after) return;
        out<<"  "<<label<<": "<<count.before<<" previously, "<<count.after<<" now";
        if (count.after>count.both) out<<" ("<<count.after-count.both<<" new)";
        out<<'\n';
    };
    if (!primary) out<<"  [WARN] No shared primary locations to compare.\n";
    else if (!failed.before && !failed.after && !pointers.before && !pointers.after &&
             !timing.before && !timing.after && !audio.before && !audio.after) {
        out<<"  [OK] Shared primary locations: no failed reads, "<<(c2 ? "C2 pointers, " : "")
           <<"unstable timing or audio differences.\n";
    } else {
        out<<(failed.after>failed.both || audio.after>audio.both ? "  [ERROR] New read failures or audio differences.\n" :
            "  [WARN] Primary checks flagged issues at shared locations.\n");
        describe("Failed reads",failed);
        describe("Locations with C2 pointers",pointers);
        describe("Unstable timing",timing);
        describe("Audio differences",audio);
    }
    if (!c2) out<<"  C2 pointers: not measured.\n";
    if (!confirmed) out<<"  Repeated faults: no shared confirmation locations.\n";
    else if (!repeated.before && !repeated.after) out<<"  Repeated faults at shared locations: none in either scan.\n";
    else describe("Faults repeated during confirmation",repeated);

    CompareFollowUps(out,old,now);
    return out.str();
}
}

namespace {
std::string CandidateKey(const History& h) {
    if (!h.comparable || h.fingerprint.empty() || h.drive.empty() || h.layout.empty() ||
        h.method.empty() || h.speeds.empty() || !h.coverage) return {};
    if (!h.balancePlan.empty()) {
        if (h.speedRanges.empty() || std::any_of(h.speedRanges.begin(),h.speedRanges.end(),
            [](const auto& p){return !WithinSpeedTolerance(p.first,p.second);})) return {};
        return Digest("balance-v3\n"+h.layout+"\n"+h.fingerprint+"\n"+h.drive+"\n"+
            h.method+"\n"+h.balancePlan+"\n"+std::to_string(h.coverage));
    }
    // Older multi-pass maps counted unavailable Q packets as anomalies
    // and omitted confirmation conflicts from the final audio verdict.
    const char* version=h.method.starts_with("MultiPass ") ? "v2\n" : "v1\n";
    return Digest(version+h.layout+"\n"+h.fingerprint+"\n"+h.drive+"\n"+h.method+
        "\n"+h.speeds+"\n"+std::to_string(h.coverage));
}

}

// A scan identity records exact ranges. Lookups first group compatible
// plans since a five-percent tolerance cannot be represented by a hash.
std::string HistoryKey(const History& h) {
    const auto group=CandidateKey(h);
    if (group.empty() || h.balancePlan.empty()) return group;
    std::ostringstream key;
    key<<group;
    for (auto [lo,hi]:h.speedRanges) key<<' '<<lo<<'-'<<hi;
    return Digest(key.str());
}

std::string CompareHistory(const History& old,const History& now,DiscAdvice::Recommendation* advice) {
    const auto key=CandidateKey(now);
    if (key.empty() || key!=CandidateKey(old) || !CompatibleSpeeds(old,now)) return "History unavailable: incompatible or incomplete scans.\n";
    if (now.score>=0 || old.score>=0) {
        if (old.score<0 || old.score>100 || now.score<0 || now.score>100)
            return "History unavailable: missing or invalid balance score.\n";
        return CompareBalance(old,now);
    }
    std::ostringstream out;
    const bool multi=now.method.starts_with("MultiPass ");
    unsigned newIssues=0,repeat=0,cleared=0;
    std::ostringstream added,recurring,absent;
    const unsigned issues=C2|Failure|Recovered|(multi ? Different : 0u);
    auto flags=[](const History& h,DWORD at) {
        const auto it=h.sites.find(at);
        return it==h.sites.end() ? 0u : it->second;
    };
    for (auto [at,bits]:now.sites) if (bits&issues) {
        if (multi && !(flags(old,at)&Sampled)) continue;
        if (flags(old,at)&issues) {
            if (++repeat<=10 && multi) recurring<<' '<<at;
        } else if (++newIssues<=10 && multi) added<<' '<<at;
    }
    for (auto [at,bits]:old.sites) if ((bits&issues) &&
        (!multi || (flags(now,at)&Sampled)) && !(flags(now,at)&issues)) {
        if (++cleared<=10 && multi) absent<<' '<<at;
    }
    out<<"Previous -> current (matching sampled audio and measurement settings)\n";
    auto metric=[&](const char* label,unsigned bit,unsigned required) {
        unsigned before=0,after=0,shared=0,repeated=0;
        for (auto [at,bits]:now.sites) {
            const auto prior=flags(old,at);
            if ((bits & prior & required) != required) continue;
            before+=bool(prior&bit);
            after+=bool(bits&bit);
            repeated+=bool(bits&prior&bit);
            ++shared;
        }
        if (!required)
            for (auto [at,bits]:old.sites) if (!flags(now,at)) before+=bool(bits&bit);
        // Compare positive observations on the same grid only. A first
        // isolated C2 hit after a clean baseline still needs confirmation.
        if (advice && bit==C2 && (repeated || (before && after>before))) {
            auto observation = repeated ? DiscAdvice::Replace(
                "C2 activity recurred at the same address in compatible scans.",
                "Confirm both scans used this disc. Securely back up and verify the audio.") :
                DiscAdvice::Test("C2 activity increased at different addresses.",
                    "Back up and confirm these ranges independently on the same physical disc.");
            observation.detail="C2-flagged sectors " + std::to_string(before) + " -> " + std::to_string(after) +
                ", shared affected addresses " + std::to_string(repeated) +
                ". Confirm the same physical disc, back up and recheck affected LBAs independently.";
            if (!repeated) {
                auto locations=[&](const History& h,const History& other) {
                    std::ostringstream text;
                    unsigned count=0;
                    for (auto [at,bits]:h.sites) {
                        if (!(bits&C2) || (multi && !(bits&flags(other,at)&Sampled))) continue;
                        if (++count>5) {text<<" ...";break;}
                        text<<" "<<at;
                    }
                    return text.str();
                };
                observation.detail+=" Earlier LBAs"+locations(old,now)+". Current LBAs"+locations(now,old)+".";
            }
            advice->Consider(observation);
        }
        // Multi-pass uses SampleFailure for an unresolved vote. Only Disc
        // Rot uses it to report a failed adaptive read.
        const bool failedRead = bit==Failure || (!multi && bit==SampleFailure) ||
            (multi && bit==ConfirmationFailure);
        if (advice && repeated && (failedRead || bit==Different || bit==ConfirmationDifference)) {
            auto conflict=DiscAdvice::Replace(failedRead ?
                "The same audio address failed in compatible scans." :
                "Audio reads disagreed at the same address in compatible scans.",
                "Confirm both scans used this disc. Securely back up and verify the audio.").For(DiscAdvice::Evidence::AudioRead);
            conflict.audioConflict=!failedRead;
            advice->Consider(conflict);
        }
        out<<label<<": ";
        if (required && !shared) out<<"no shared samples";
        else {
            out<<before<<" -> "<<after;
            if (required) out<<" ("<<shared<<" shared LBAs)";
        }
        out<<'\n';
    };
    if (multi) {
        out<<"Shared addresses only. Unvisited sectors are excluded.\n";
        metric("Primary unresolved audio",PrimaryUnresolved,Sampled);
        metric("Unresolved audio",SampleFailure,Sampled);
    } else out<<"Error clusters: "<<old.clusters<<" -> "<<now.clusters<<'\n';
    if (MeasuresC2(now))
        metric("C2 sectors",C2,multi ? Sampled : 0u);
    metric(multi ? "Primary failed reads" : "Failed reads",Failure,multi ? Sampled : 0u);
    if (!now.confirmation.empty() && now.confirmation==old.confirmation) {
        metric("Repeated faults",Persistent,Confirmed);
        if (multi) {
            metric("Confirmation failed reads",ConfirmationFailure,Sampled|Confirmed);
            metric("Confirmation audio differences",ConfirmationDifference,Sampled|Confirmed);
        }
    } else out<<"Repeated faults: no matching confirmation speeds\n";
    if (!multi) metric("Sample read failures",SampleFailure,Sampled);
    metric(multi ? "Primary audio differences" : "Audio differences",Different,Sampled);
    metric("Raw Q anomalies",QError,QChecked);
    out<<(multi ? "Affected shared LBAs: " : "Affected primary LBAs: ")<<newIssues<<" new, "<<repeat<<" repeated, "<<cleared<<" no longer seen.\n"
       <<"Trend: "<<(newIssues>cleared ? "more affected addresses" : newIssues<cleared ? "fewer affected addresses" :
            newIssues ? "changed locations" : "unchanged affected addresses")
       <<". Changes alone cannot establish the physical cause or distinguish identical pressings.\n";
    if (multi) {
        if (newIssues) out<<"New LBAs (first 10):"<<added.str()<<'\n';
        if (repeat) out<<"Repeated LBAs (first 10):"<<recurring.str()<<'\n';
        if (cleared) out<<"No longer observed (first 10):"<<absent.str()<<'\n';
    }
    return out.str();
}

bool SaveDiagnostic(const std::wstring& root,bool balance,const History& h,
    const SaveReport& save,fs::path& path,std::string& comparison,DiscAdvice::Recommendation* advice) {
    std::error_code ec;
    const auto folder=fs::path(root)/L"DiagnosticHistory";
    fs::create_directories(folder,ec);
    if (ec) return false;
    const auto key=CandidateKey(h);
    const std::string prefix=std::string(balance ? "Balance_" : h.method.starts_with("MultiPass ") ? "MultiPass_" : "DiscRot_")+
        (key.empty() ? "limited" : key)+"_";
    comparison=key.empty() ? "History unavailable: fingerprint, drive identity, speed or coverage unconfirmed.\n" :
        "History: first compatible measurement.\n";
    std::string reportBaseline;
    if (!key.empty()) {
        std::vector<fs::path> candidates;
        for (fs::directory_iterator it(folder,ec),end; !ec && it!=end;it.increment(ec)) {
            auto name=it->path().filename().wstring();
            if (name.starts_with(std::wstring(prefix.begin(),prefix.end())) &&
                it->path().extension()==L".txt" && it->is_regular_file(ec)) candidates.push_back(it->path());
        }
        std::sort(candidates.rbegin(),candidates.rend());
        if (ec) comparison="History unavailable: could not enumerate reports.\n";
        else if (!candidates.empty()) comparison="History unavailable: no intact compatible baseline.\n";
        for (const auto& candidate:candidates) {
            History prior=h;
            prior.sites.clear();
            if (Load(candidate,key,prior,balance) && CompatibleSpeeds(prior,h)) {
                const auto name=candidate.filename().u8string();
                const std::string filename(name.begin(),name.end());
                const auto baseline="Baseline: "+filename+"\n";
                if (balance) {
                    reportBaseline=baseline;
                    comparison="=== Previous scan - "+LocalScanTime(filename.substr(prefix.size()))+" ===\n";
                } else comparison=baseline;
                comparison+=CompareHistory(prior,h,advice);
                break;
            }
        }
    }
    SYSTEMTIME t{}; GetSystemTime(&t);
    char date[40]{};
    std::snprintf(date,sizeof date,"%04d%02d%02d_%02d%02d%02d_%03dZ",t.wYear,t.wMonth,t.wDay,
        t.wHour,t.wMinute,t.wSecond,t.wMilliseconds);
    for (int seq=0;seq<1000;++seq) {
        path=folder/(prefix+date+"_"+std::to_string(1000+seq)+".txt");
        HANDLE slot=CreateFileW(path.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
        if (slot==INVALID_HANDLE_VALUE) {
            if (GetLastError()==ERROR_FILE_EXISTS) continue;
            return false;
        }
        CloseHandle(slot);
        if (!save(path)) return false;
        std::ofstream out(path,std::ios::binary|std::ios::app);
        out<<"\n--- Diagnostic history (UTC) ---\n"<<date<<"\nDrive: "<<(h.drive.empty() ? "unconfirmed" : h.drive)
           <<"\nAudio fingerprint: "<<(h.fingerprint.empty() ? "unconfirmed" : h.fingerprint)
           <<"\nMethod: "<<h.method<<"\nSpeed settings and readbacks: "<<h.speeds
           <<"\nAudio sectors: "<<h.coverage<<'\n'<<reportBaseline<<comparison;
        if (!key.empty()) {
            const auto data=Encode(h);
            out<<"\n# Machine-readable comparison data\n"<<data<<"OSD1 "
               <<std::setw(9)<<data.size()<<" "<<std::setw(16)<<Digest(data)<<'\n';
        }
        out.close();
        return bool(out);
    }
    return false;
}
}
