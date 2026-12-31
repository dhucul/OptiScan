#define NOMINMAX
#include "BurnSource.h"
#include "WriteDiscInternal.h"
#include "SubchannelTimeline.h"
#include <sstream>
#include "Preservation.h"
#include "ImageSource.h"
#include <algorithm>
#include <filesystem>
#include <roapi.h>
#include <fstream>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

#pragma comment(lib, "windowsapp.lib")

namespace {
namespace fs = std::filesystem;

bool SameName(std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() && CompareStringOrdinal(a.data(), int(a.size()),
        b.data(), int(b.size()), TRUE) == CSTR_EQUAL;
}

// OptiScan writes the SUB declaration in the CUE header, before FILE.
// Ignore plain filename coincidences (e.g. a previous capture without a replacement SUB).
bool Declared(const fs::path& cue, const fs::path& expected, bool& declared, bool* generated = nullptr) {
    std::ifstream in(cue, std::ios::binary);
    std::string line;
    constexpr std::string_view prefix = "REM Subchannel in ";
    while (std::getline(in, line)) {
        if (line.starts_with("\xef\xbb\xbf")) line.erase(0, 3);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        line.erase(0, first);
        if (line.size() > 4 && _strnicmp(line.c_str(), "FILE", 4) == 0 &&
            (line[4] == ' ' || line[4] == '\t')) break;
        if (generated && line == GeneratedSubchannelCueMarker) *generated = true;
        if (!line.starts_with(prefix)) continue;
        if (declared) return false;
        declared = true;
        const auto name = winrt::to_hstring(line.substr(prefix.size()));
        if (!SameName(name, expected.filename().wstring())) return false;
    }
    return !in.bad() && !in.fail();
}

struct RepairHistory {
    bool generatedPW = false, missingAudio = false;
    std::vector<bool> repaired, inferred, vetoed;
    std::vector<QTrackIndexes> confirmedGaps;
    std::vector<CopyQRecovery::ProgramEdge> programEdges;
};

// The manifest records physical LBAs. The main SUB packs only the selected
// tracks, and excludes pregaps that were skipped or written separately.
bool ReadRepairHistory(const winrt::Windows::Data::Json::JsonObject& root, RepairHistory& slots) {
    // A scan can supply INDEX 01 even if the copy repaired no packets.
    const auto history = root.HasKey(L"q_crc") ? root.GetNamedObject(L"q_crc") :
        winrt::Windows::Data::Json::JsonObject{};
    enum class Mark { Repaired, Inferred, Vetoed };
    std::vector<std::pair<DWORD, Mark>> repaired;
    const auto collect = [&](const wchar_t* name, Mark mark) {
        if (!history.HasKey(name)) return true;
        for (const auto& value : history.GetNamedArray(name)) {
            const auto lba = value.GetNumber();
            if (!(lba >= 0 && lba <= MAXDWORD) || lba != DWORD(lba)) return false;
            repaired.emplace_back(DWORD(lba), mark);
        }
        return true;
    };
    for (auto name : {L"recovered_lbas", L"checkpoint_recovered_lbas",
                      L"crc_only_repaired_lbas", L"checkpoint_crc_only_lbas"})
        if (!collect(name, Mark::Repaired)) return false;
    for (auto name : {L"inferred_multi_bit_crc_lbas", L"checkpoint_inferred_multi_bit_crc_lbas",
                      L"pregap_crc_reconstructed_lbas", L"checkpoint_pregap_crc_reconstructed_lbas",
                      L"subindex_crc_reconstructed_lbas"})
        if (!collect(name, Mark::Inferred)) return false;
    if (!collect(L"reconstruction_veto_lbas", Mark::Vetoed)) return false;
    std::vector<CopyQRecovery::ProgramEdge> edges;
    if (history.HasKey(L"program_edges")) {
        for (const auto& value : history.GetNamedArray(L"program_edges")) {
            const auto record = value.GetObject();
            const auto at = record.GetNamedNumber(L"lba");
            const auto start = record.GetNamedNumber(L"index01_lba");
            const auto number = record.GetNamedNumber(L"track");
            const auto lead = record.GetNamedNumber(L"lead_out_lba");
            if (edges.size() >= 198 || !(start >= 0 && start <= at && at < MAXDWORD &&
                number >= 1 && number <= 99 && (lead == 0 || lead == at + 1)) ||
                DWORD(at) != at || DWORD(start) != start || int(number) != number ||
                (!edges.empty() && edges.back().lba >= at)) return false;
            edges.push_back({DWORD(at), DWORD(start), int(number), DWORD(lead)});
            repaired.emplace_back(DWORD(at), Mark::Inferred);
        }
    }
    if (!root.HasKey(L"tracks")) return repaired.empty();
    std::sort(repaired.begin(), repaired.end());
    const auto settings = root.GetNamedObject(L"read_settings");
    const auto session = settings.GetNamedNumber(L"selected_session");
    const bool include = settings.GetNamedNumber(L"pregap_mode") == int(PregapMode::Include);
    for (const auto& value : root.GetNamedArray(L"tracks")) {
        const auto track = value.GetObject();
        if (session > 0 && track.GetNamedNumber(L"session") != session) continue;
        const auto first = track.GetNamedNumber(include ? L"pregap_lba" : L"start_lba");
        const auto last = track.GetNamedNumber(L"end_lba");
        if (!(first >= 0 && last >= first && last <= MAXDWORD) ||
            first != DWORD(first) || last != DWORD(last)) return false;
        const auto offset = slots.repaired.size();
        const auto count = size_t(last - first) + 1;
        if (count > 443100 - offset) return false;
        // Keep a known start even for a gapless track or an omitted
        // pregap. Only a fully captured gap can prove a countdown edge.
        QTrackIndexes gap{MAXDWORD, MAXDWORD};
        if (track.HasKey(L"q_index01_lba")) {
            const auto start = track.GetNamedNumber(L"q_index01_lba");
            if (!(start >= 0 && start <= MAXDWORD) || start != DWORD(start)) return false;
            if (first <= start && start <= last)
                gap.index01LBA = DWORD(offset + start - first);
            else
                gap.index01LBA = MAXDWORD - 1; // known start outside the captured extent
            if (track.HasKey(L"q_index00_lba")) {
                const auto edge = track.GetNamedNumber(L"q_index00_lba");
                if (first <= edge && edge < start && start <= last && edge == DWORD(edge))
                    gap.index00LBA = DWORD(offset + edge - first);
            }
        }
        slots.confirmedGaps.push_back(gap);
        for (const auto& edge : edges) {
            if (edge.lba < first || edge.lba > last) continue;
            const DWORD at = DWORD(offset + edge.lba - first);
            const DWORD elapsed = edge.lba - edge.start;
            if (elapsed > at) return false;
            slots.programEdges.push_back({at, at - elapsed, edge.track, edge.leadOut ? at + 1 : 0});
        }
        slots.repaired.resize(offset + count);
        slots.inferred.resize(offset + count);
        slots.vetoed.resize(offset + count);
        auto pos = std::lower_bound(repaired.begin(), repaired.end(), std::pair{DWORD(first), Mark::Repaired});
        for (; pos != repaired.end() && pos->first <= DWORD(last); ++pos) {
            const auto index = offset + pos->first - DWORD(first);
            if (pos->second == Mark::Vetoed) slots.vetoed[index] = true;
            else slots.repaired[index] = true;
            if (pos->second == Mark::Inferred) slots.inferred[index] = true;
        }
    }
    return repaired.empty() || !slots.repaired.empty();
}

bool CheckArtifacts(const fs::path& manifest, const std::array<fs::path, 3>& paths,
    bool& incompletePW, RepairHistory& repairedSlots) {
    std::ifstream file(manifest, std::ios::binary | std::ios::ate);
    const auto length = file.tellg();
    // A full-length capture can carry a 24-digit original Q and several
    // LBA lists for each of up to 443,100 sectors, including resume history.
    if (length <= 0 || length > 32 * 1024 * 1024) return false;
    std::string data(size_t(length), '\0');
    if (!file.seekg(0).read(data.data(), length)) return false;
    using namespace winrt::Windows::Data::Json;
    // Worker threads can end their apartment between checks. Do not cache a
    // JSON factory across RoUninitialize / RoInitialize cycles.
    IJsonObjectStatics parser{nullptr};
    const winrt::hstring nameOfClass(L"Windows.Data.Json.JsonObject");
    winrt::check_hresult(RoGetActivationFactory(
        static_cast<HSTRING>(winrt::get_abi(nameOfClass)),
        winrt::guid_of<IJsonObjectStatics>(), winrt::put_abi(parser)));
    const auto root = parser.Parse(winrt::to_hstring(data));
    if (root.GetNamedString(L"format") != L"OptiScan preservation manifest" ||
        root.GetNamedNumber(L"version") != 1 ||
        (!paths[0].empty() && !root.GetNamedObject(L"read_settings").GetNamedBoolean(L"subchannel"))) return false;
    // The first option 4 images only identified generated P/Q in the workflow.
    const auto settings = root.GetNamedObject(L"read_settings");
    repairedSlots.generatedPW =
        (settings.HasKey(L"generated_subchannel") && settings.GetNamedBoolean(L"generated_subchannel")) ||
        (root.HasKey(L"workflow") && root.GetNamedString(L"workflow", L"") == winrt::to_hstring(GeneratedSubchannelWorkflow));
    // Older manifests report missing P-W only under recovery. A clean Q
    // report cannot override a failed full capture in either location.
    const auto missing = [](const JsonObject& object) {
        return object.HasKey(L"subchannel_failures") &&
            object.GetNamedNumber(L"subchannel_failures") != 0;
    };
    incompletePW = missing(root.GetNamedObject(L"read_settings"));
    if (root.HasKey(L"recovery") && root.GetNamedValue(L"recovery").ValueType() != JsonValueType::Null)
        incompletePW = incompletePW || missing(root.GetNamedObject(L"recovery"));

    // Placeholder PCM can coexist with complete P-W. Partial consensus alone
    // does not mean the sector was unrecovered.
    auto hasLoss = [&](const wchar_t* section, const wchar_t* count) {
        return root.HasKey(section) && root.GetNamedValue(section).ValueType() != JsonValueType::Null &&
            root.GetNamedObject(section).GetNamedNumber(count, 0) > 0;
    };
    repairedSlots.missingAudio = hasLoss(L"recovery", L"unrecovered") ||
        hasLoss(L"copy_read", L"unreadable_sectors");
    if (!paths[0].empty() && !ReadRepairHistory(root, repairedSlots)) return false;
    const auto entries = root.GetNamedArray(L"artifacts");
    for (const auto& path : paths) {
        if (path.empty()) continue;
        const auto name = path.filename().wstring();
        JsonObject match{nullptr};
        for (const auto& entry : entries) {
            const auto object = entry.GetObject();
            if (!SameName(object.GetNamedString(L"file"), name)) continue;
            if (match) return false;
            match = object;
        }
        FileHashSet hash;
        if (!match || !HashFileForPreservation(path.wstring(), hash) ||
            match.GetNamedNumber(L"bytes") != double(hash.size) ||
            !SameName(match.GetNamedString(L"sha256"), winrt::to_hstring(hash.sha256))) return false;
    }
    return true;
}

bool ManifestMatches(const fs::path& manifest, const std::array<fs::path, 3>& paths,
    bool& incompletePW, RepairHistory& repairedSlots) {
    // Use the Windows JSON parser so escaped names and nested records don't
    // get mistaken for another artifact's digest. Balance only our own init.
    const HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) return false;
    struct Apartment {
        bool owned;
        ~Apartment() { if (owned) RoUninitialize(); }
    } apartment{SUCCEEDED(hr)};
    try {
        return CheckArtifacts(manifest, paths, incompletePW, repairedSlots);
    } catch (const winrt::hresult_error&) {
        return false;
    }
}
}

bool BurnSource::DeclaresSub(const std::wstring& cue, const std::wstring& sub) {
    if (sub.empty()) return false;
    bool declared = false;
    try {
        return Declared(cue, sub, declared) && declared;
    } catch (const winrt::hresult_error&) {
        return false;
    } catch (const fs::filesystem_error&) {
        return false;
    }
}

BurnSource::~BurnSource() {
    for (auto handle : files) if (handle && handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
}

bool BurnSource::Lock(size_t i, const std::wstring& path) {
    if (files[i] && files[i] != INVALID_HANDLE_VALUE) CloseHandle(files[i]);
    files[i] = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    return files[i] != INVALID_HANDLE_VALUE;
}

bool BurnSource::Pin(const std::wstring& bin, const std::wstring& cue) {
    if (!pinnedBin.empty()) return bin == pinnedBin && cue == pinnedCue;
    if (!Lock(0, cue) || !Lock(2, bin)) return false;
    std::wstring referenced;
    std::string error;
    std::error_code ec;
    if (!ResolveCueImage(cue, referenced, error) || !fs::equivalent(bin, referenced, ec) || ec)
        return false;
    pinnedBin = bin;
    pinnedCue = cue;
    return true;
}

BurnSource::State BurnSource::Check(const std::wstring& bin, const std::wstring& cue,
    const std::wstring& sub, std::string& reason, std::vector<bool>* repairedSlots,
    std::vector<bool>* inferredSlots, std::vector<QTrackIndexes>* confirmedGaps,
    std::vector<CopyQRecovery::ProgramEdge>* programEdges, std::vector<bool>* vetoedSlots) {
    reason.clear();
    generatedPW = false;
    if (repairedSlots) repairedSlots->clear();
    if (inferredSlots) inferredSlots->clear();
    if (confirmedGaps) confirmedGaps->clear();
    if (programEdges) programEdges->clear();
    if (vetoedSlots) vetoedSlots->clear();
    missingAudio = false;
    auto reject = [&](const char* message) {
        reason = message;
        return State::Rejected;
    };
    try {
        const auto expected = fs::path(bin).replace_extension(L".sub");
        if (!Pin(bin, cue)) return reject("cannot lock the matching CUE and BIN");
        bool declared = false;
        if (!Declared(cue, expected, declared, &generatedPW)) return reject("invalid SUB declaration");
        std::error_code ec;
        const auto manifest = fs::path(bin).replace_extension(L".manifest.json");
        const bool present = fs::exists(manifest, ec);
        bool incompletePW = false;
        RepairHistory history;
        if (!declared) {
            // Ignore stale sidecars unless both image artifacts match.
            if (present && Lock(3, manifest.wstring()) &&
                ManifestMatches(manifest, {fs::path{}, cue, bin}, incompletePW, history))
                missingAudio = history.missingAudio;
            return State::CueOnly;
        }
        if (ec) return reject("cannot check the preservation manifest");
        if (sub.empty() || !Lock(1, sub) || !fs::equivalent(sub, expected, ec) || ec)
            return reject("declared SUB missing or mismatched");
        if (present && (!Lock(3, manifest.wstring()) ||
            !ManifestMatches(manifest, {sub, cue, bin}, incompletePW, history)))
            return reject("image files do not match the preservation manifest");
        missingAudio = history.missingAudio;
        generatedPW = generatedPW || history.generatedPW;
        if (repairedSlots) *repairedSlots = std::move(history.repaired);
        if (inferredSlots) *inferredSlots = std::move(history.inferred);
        if (confirmedGaps) *confirmedGaps = std::move(history.confirmedGaps);
        if (programEdges) *programEdges = std::move(history.programEdges);
        if (vetoedSlots) *vetoedSlots = std::move(history.vetoed);
        if (incompletePW) {
            reason = IncompletePW;
            return State::Incomplete;
        }
        return State::Associated;
    } catch (const winrt::hresult_error&) {
        return reject("unreadable SUB association or manifest");
    } catch (const fs::filesystem_error&) {
        return reject("cannot validate SUB files");
    }
}

// Run the same independent Q analysis as Menu 18 on the pinned SUB. The
// resulting observations never authorize a write or override a manifest veto.
static std::string ReviewSubchannels(const BurnFidelity::Image& image,
    std::vector<BurnFidelity::PW> captured,bool generated,size_t prior,size_t inferred) {
    std::ostringstream out;
    out<<"\n=== Source subchannels before writing ===\n";
    if (captured.empty() || image.tracks.empty())
        return out.str()+"No usable full-length SUB. "+image.reason+"\n";
    DiscInfo layout;
    std::array<bool,100> inCue{};
    for (const auto& t:image.tracks) {
        if (t.number<1 || t.number>99 || t.cueEdge>t.toc || t.toc>=image.sectors ||
            (!layout.tracks.empty() && t.cueEdge<=layout.tracks.back().startLBA))
            return out.str()+"Cannot establish the CUE track layout.\n";
        if (!layout.tracks.empty()) layout.tracks.back().endLBA=t.cueEdge-1;
        auto& track=layout.tracks.emplace_back();
        inCue[t.number]=true;
        track.trackNumber=t.number;
        track.startLBA=t.toc;
        track.pregapLBA=t.cueEdge;
        track.endLBA=image.sectors-1;
    }
    SubchannelBurnResult result;
    SubchannelBurnCheck::Check check(result,out);
    check.reference=std::move(captured);
    const auto clocks=SubchannelTimeline::InspectSourceQ(layout,check);
    // A track can have a perfectly good independent Q clock and still be
    // absent from the lead-in TOC that the recorder will build from the CUE.
    unsigned unexpected=0;
    for (size_t n=1;n<clocks.size();++n) {
        const auto& clock=clocks[n];
        if (inCue[n] || clock.firstObserved==MAXDWORD) continue;
        ++unexpected;
        out<<"[WARN] "<<(clock.timed ? "Unexpected SUB track " : "Unconfirmed SUB track number ")
           <<n<<" absent from CUE | First Q position LBA "<<clock.firstObserved;
        if (clock.timed) out<<" | INDEX 01 LBA "<<clock.start;
        out<<'\n';
    }
    out<<(generated ? "Generated playback P/Q" : "Saved SUB")<<" | "<<image.sectors<<" sectors\n"
       <<"Source Q CRC errors: "<<result.sourceCrcErrors<<" | Timing/layout errors: "<<result.sourceLayoutErrors
       <<" | Tracks lacking timing: "<<result.sourceTracksMissingPositions
       <<" | Track numbers absent from CUE: "<<unexpected<<"\n"
       <<"Prior repairs in manifest: "<<prior<<" | Marked inferred: "<<inferred<<"\n"
       <<"Validated Q repairs in memory: "<<image.repaired<<" | CRC errors left unrepaired: "
       <<result.sourceCrcErrors-int(image.repaired)<<"\n";
    for (const auto& t:image.tracks) {
        const auto& clock=clocks[t.number];
        if (!clock.timed) continue;
        if (clock.start!=t.toc)
            out<<"Track "<<t.number<<" INDEX 01 | SUB LBA "<<clock.start<<" | CUE LBA "<<t.toc<<"\n";
        if (clock.firstPosition<t.cueEdge || (clock.firstPosition>t.cueEdge && clock.firstPosition &&
            check.sourceQuality[clock.firstPosition-1]==SubchannelBurnCheck::Check::SourceQ::Valid &&
            (BurnFidelity::Extract(check.reference[clock.firstPosition-1])[0]&15)==1))
            out<<"Track "<<t.number<<" first Q position LBA "<<clock.firstPosition
               <<" | CUE track edge LBA "<<t.cueEdge<<"\n";
    }
    if (image.mode==BurnMode::RawAsSaved) out<<"Raw as saved preserves errors and placeholders unchanged.\n";
    else if (image.ready) {
        size_t changed=0;
        for (size_t i=0;i<image.sub.size();++i) changed+=check.reference[i]!=image.sub[i];
        out<<(image.mode==BurnMode::Playback ? "Playback P/Q prepared at CUE starts" : "Archival P-W prepared")
           <<" | Sectors changed in memory: "<<changed<<" (includes repairs)\n";
    } else out<<"Automatic raw writing unavailable. "<<image.reason<<"\n";
    out<<"Source files unchanged. SAO regenerates subchannels and cannot preserve raw R-W.\n";
    return out.str();
}

BurnFidelity::Image WriteDiscInternal::InspectSource(BurnSource& source, const std::wstring& bin,
    const std::wstring& cue, const std::wstring& sub, BurnMode mode, DWORD sectors,
    const std::vector<OpticalDrive::TrackWriteInfo>& tracks, const std::function<bool()>& stopped,
    bool reviewSubchannels) {
    BurnFidelity::Image image;
    image.mode = mode;
    image.sectors = sectors;
    for (const auto& t : tracks) image.tracks.emplace_back(t.trackNumber, t.startLBA, CueEdge(t));
    RepairHistory history;
    const auto state = source.Check(bin, cue, sub, image.reason, &history.repaired, &history.inferred,
        &history.confirmedGaps, &history.programEdges, &history.vetoed);
    image.missingAudio = source.HasMissingAudio();
    // Playback and as-saved still use the usual file checks and raw validation.
    // Never supply generated bytes as a captured archival reference.
    if (mode == BurnMode::Archival && source.HasGeneratedPW()) {
        if (state != BurnSource::State::Rejected) image.reason = BurnSource::GeneratedPWWarning;
        return image;
    }
    // Incomplete still means a declared, hash-matched source. A missing,
    // mismatched or corrupt file association is never eligible for an override.
    std::vector<BurnFidelity::PW> captured;
    const auto prior=std::count(history.repaired.begin(),history.repaired.end(),true);
    const auto inferred=std::count(history.inferred.begin(),history.inferred.end(),true);
    if (state == BurnSource::State::Associated ||
        (state == BurnSource::State::Incomplete && mode == BurnMode::RawAsSaved)) {
        if (image.Load(sub, stopped, std::move(history.repaired), std::move(history.inferred),
            std::move(history.confirmedGaps), std::move(history.programEdges), std::move(history.vetoed),
            reviewSubchannels ? &captured : nullptr) &&
            state == BurnSource::State::Incomplete)
            image.reason = std::string(BurnSource::IncompletePW) + " " + image.reason;
    }
    if (reviewSubchannels && !sub.empty() && !stopped())
        image.subchannelReview=ReviewSubchannels(image,std::move(captured),source.HasGeneratedPW(),prior,inferred);
    return image;
}
