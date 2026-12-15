#define NOMINMAX
#include "BurnSource.h"
#include "WriteDiscInternal.h"
#include "Preservation.h"
#include "ImageSource.h"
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
bool Declared(const fs::path& cue, const fs::path& expected, bool& declared) {
    std::ifstream in(cue, std::ios::binary);
    std::string line;
    constexpr std::string_view prefix = "REM Subchannel in ";
    while (std::getline(in, line)) {
        if (line.starts_with("\xef\xbb\xbf")) line.erase(0, 3);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        line.erase(0, first);
        if (line.starts_with("FILE ") || line.starts_with("FILE\t")) break;
        if (!line.starts_with(prefix)) continue;
        if (declared) return false;
        declared = true;
        const auto name = winrt::to_hstring(line.substr(prefix.size()));
        if (!SameName(name, expected.filename().wstring())) return false;
    }
    return !in.bad() && !in.fail();
}

bool CheckArtifacts(const fs::path& manifest, const std::array<fs::path, 3>& paths,
    bool& incompletePW) {
    std::ifstream file(manifest, std::ios::binary | std::ios::ate);
    const auto length = file.tellg();
    if (length <= 0 || length > 16 * 1024 * 1024) return false;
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
        !root.GetNamedObject(L"read_settings").GetNamedBoolean(L"subchannel")) return false;
    // Older manifests report missing P-W only under recovery. A clean Q
    // report cannot override a failed full capture in either location.
    const auto missing = [](const JsonObject& object) {
        return object.HasKey(L"subchannel_failures") &&
            object.GetNamedNumber(L"subchannel_failures") != 0;
    };
    incompletePW = missing(root.GetNamedObject(L"read_settings"));
    if (root.HasKey(L"recovery") && root.GetNamedValue(L"recovery").ValueType() != JsonValueType::Null)
        incompletePW = incompletePW || missing(root.GetNamedObject(L"recovery"));

    const auto entries = root.GetNamedArray(L"artifacts");
    for (const auto& path : paths) {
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
    bool& incompletePW) {
    // Use the Windows JSON parser so escaped names and nested records don't
    // get mistaken for another artifact's digest. Balance only our own init.
    const HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) return false;
    struct Apartment {
        bool owned;
        ~Apartment() { if (owned) RoUninitialize(); }
    } apartment{SUCCEEDED(hr)};
    try {
        return CheckArtifacts(manifest, paths, incompletePW);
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

BurnSource::State BurnSource::Check(const std::wstring& bin, const std::wstring& cue,
    const std::wstring& sub, std::string& reason) {
    reason.clear();
    auto lock = [&](size_t i, const fs::path& path) {
        files[i] = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        return files[i] != INVALID_HANDLE_VALUE;
    };
    auto reject = [&](const char* message) {
        reason = message;
        return State::Rejected;
    };
    try {
        const auto expected = fs::path(bin).replace_extension(L".sub");
        if (!lock(0, cue)) return reject("cannot check the CUE");
        bool declared = false;
        if (!Declared(cue, expected, declared)) return reject("invalid SUB declaration");
        // An unreferenced file beside a new CUE is not part of this recording.
        if (!declared) return State::CueOnly;
        std::error_code ec;
        if (sub.empty() || !lock(1, sub) || !fs::equivalent(sub, expected, ec) || ec)
            return reject("declared SUB missing or mismatched");
        std::wstring referenced;
        std::string error;
        if (!lock(2, bin) || !ResolveCueImage(cue, referenced, error) ||
            !fs::equivalent(bin, referenced, ec) || ec)
            return reject("CUE and BIN do not match");
        const auto manifest = fs::path(bin).replace_extension(L".manifest.json");
        const bool present = fs::exists(manifest, ec);
        bool incompletePW = false;
        if (ec || (present && (!lock(3, manifest) ||
            !ManifestMatches(manifest, {sub, cue, bin}, incompletePW))))
            return reject("image files do not match the preservation manifest");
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

BurnFidelity::Image WriteDiscInternal::InspectSource(BurnSource& source, const std::wstring& bin,
    const std::wstring& cue, const std::wstring& sub, BurnMode mode, DWORD sectors,
    const std::vector<OpticalDrive::TrackWriteInfo>& tracks, const std::function<bool()>& stopped) {
    BurnFidelity::Image image;
    image.mode = mode;
    image.sectors = sectors;
    for (const auto& t : tracks) image.tracks.emplace_back(t.trackNumber, t.startLBA, CueEdge(t));
    const auto state = source.Check(bin, cue, sub, image.reason);
    // Incomplete still means a declared, hash-matched source. A missing,
    // mismatched or corrupt file association is never eligible for an override.
    if (state == BurnSource::State::Associated ||
        (state == BurnSource::State::Incomplete && mode == BurnMode::RawAsSaved)) {
        if (image.Load(sub, stopped) && state == BurnSource::State::Incomplete)
            image.reason = std::string(BurnSource::IncompletePW) + " " + image.reason;
    }
    return image;
}
