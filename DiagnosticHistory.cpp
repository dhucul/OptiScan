#define NOMINMAX
#include "DiagnosticEvidence.h"
#include <fstream>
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
std::string Encode(const History& h) {
    std::ostringstream out;
    out<<HistoryKey(h)<<' '<<h.score<<' '<<h.clusters<<' '<<std::quoted(h.confirmation)<<' '<<h.sites.size()<<'\n';
    for (auto [lba,flags]:h.sites) out<<lba<<' '<<flags<<'\n';
    return out.str();
}
bool Load(const fs::path& path,const std::string& key,History& h) {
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
    for (unsigned n=0;n<count;++n) {
        DWORD at; unsigned bits;
        if (!(rows>>at>>bits) || at>=450000 || bits>=4096 || !h.sites.emplace(at,bits).second)
            return false;
    }
    return (rows>>std::ws).eof();
}
}

std::string HistoryKey(const History& h) {
    if (!h.comparable || h.fingerprint.empty() || h.drive.empty() || h.layout.empty() ||
        h.method.empty() || h.speeds.empty() || !h.coverage) return {};
    return Digest("v1\n"+h.layout+"\n"+h.fingerprint+"\n"+h.drive+"\n"+h.method+
        "\n"+h.speeds+"\n"+std::to_string(h.coverage));
}

std::string CompareHistory(const History& old,const History& now) {
    const auto key=HistoryKey(now);
    if (key.empty() || key!=HistoryKey(old)) return "History unavailable: incompatible or incomplete scans.\n";
    std::ostringstream out;
    const bool balance=now.score>=0;
    unsigned newIssues=0,repeat=0,cleared=0;
    const unsigned issues=C2|Failure|Recovered|(balance ? Timing|Different : 0u);
    auto flags=[](const History& h,DWORD at) {
        const auto it=h.sites.find(at);
        return it==h.sites.end() ? 0u : it->second;
    };
    for (auto [at,bits]:now.sites) if (bits&issues) {
        if (flags(old,at)&issues) ++repeat;
        else ++newIssues;
    }
    for (auto [at,bits]:old.sites) if ((bits&issues) && !(flags(now,at)&issues)) ++cleared;
    out<<"Previous -> current (matching sampled audio and measurement settings)\n";
    auto metric=[&](const char* label,unsigned bit,unsigned required) {
        unsigned before=0,after=0,shared=0;
        for (auto [at,bits]:now.sites) {
            const auto prior=flags(old,at);
            if (required && !(bits&prior&required)) continue;
            before+=bool(prior&bit);
            after+=bool(bits&bit);
            ++shared;
        }
        if (!required)
            for (auto [at,bits]:old.sites) if (!flags(now,at)) before+=bool(bits&bit);
        out<<label<<": ";
        if (required && !shared) out<<"no shared samples";
        else {
            out<<before<<" -> "<<after;
            if (required) out<<" ("<<shared<<" shared LBAs)";
        }
        out<<'\n';
    };
    if (balance) {
        out<<"Balance score: "<<old.score<<" -> "<<now.score<<'\n';
        metric("Unstable timing",Timing,0);
    } else out<<"Error clusters: "<<old.clusters<<" -> "<<now.clusters<<'\n';
    if (now.method.starts_with("READ-CD-C2") || now.method.starts_with("Plextor D8 C2"))
        metric("C2 sectors",C2,0);
    metric("Failed reads",Failure,0);
    if (balance || (!now.confirmation.empty() && now.confirmation==old.confirmation))
        metric("Repeated faults",Persistent,Confirmed);
    else out<<"Repeated faults: no matching confirmation speeds\n";
    if (!balance) metric("Sample read failures",SampleFailure,Sampled);
    metric("Audio differences",Different,Sampled);
    if (!balance) metric("Raw Q anomalies",QError,QChecked);
    out<<"Affected primary LBAs: "<<newIssues<<" new, "<<repeat<<" repeated, "<<cleared<<" no longer seen.\n"
       <<"Trend: "<<(newIssues>cleared ? "more affected addresses" : newIssues<cleared ? "fewer affected addresses" :
            newIssues ? "changed locations" : "unchanged affected addresses")
       <<". Changes alone cannot establish the physical cause or distinguish identical pressings.\n";
    return out.str();
}

bool SaveDiagnostic(const std::wstring& root,bool balance,const History& h,
    const SaveReport& save,fs::path& path,std::string& comparison) {
    std::error_code ec;
    const auto folder=fs::path(root)/L"DiagnosticHistory";
    fs::create_directories(folder,ec);
    if (ec) return false;
    const auto key=HistoryKey(h);
    const std::string prefix=std::string(balance ? "Balance_" : "DiscRot_")+
        (key.empty() ? "limited" : key)+"_";
    comparison=key.empty() ? "History unavailable: fingerprint, drive identity, speed or coverage unconfirmed.\n" :
        "History: first compatible measurement.\n";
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
            if (Load(candidate,key,prior)) {
                const auto name=candidate.filename().u8string();
                comparison="Baseline: "+std::string(name.begin(),name.end())+"\n"+CompareHistory(prior,h);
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
           <<"\nAudio sectors: "<<h.coverage<<'\n'<<comparison;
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
