#pragma once
#include "CueValidation.h"
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

inline constexpr char LegacySubchannelCueBanner[] =
    "REM Subchannel indexes. Disc IDs refer to the original TOC.";
inline constexpr char GeneratedSubchannelCueMarker[] = "REM OptiScan generated P/Q";
inline constexpr char GeneratedSubchannelWorkflow[] = "Playback copy with generated P/Q";

// Resolve the single BINARY FILE named by a UTF-8 image CUE. Never select
// independent first-of-extension files from a directory.
inline bool ResolveCueImage(const std::wstring& cue, std::wstring& image, std::string& error,
    bool* legacySubchannel = nullptr) {
    if (legacySubchannel) *legacySubchannel = false;
    image.clear();
    std::ifstream source(std::filesystem::path(cue), std::ios::binary);
    std::string bytes;
    if (!CueValidation::Read(source, bytes) || bytes.find('\0') != bytes.npos) {
        error = "Empty, oversized (16 MiB limit), changing or invalid CUE sheet.";
        return false;
    }
    std::istringstream input(std::move(bytes));
    std::string line;
    unsigned files = 0;
    while (std::getline(input, line)) {
        if (line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3);
        if (legacySubchannel && !files) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line == LegacySubchannelCueBanner) *legacySubchannel = true;
        }
        std::istringstream row(line);
        std::string command, name, kind;
        row >> command;
        if (_stricmp(command.c_str(), "FILE") != 0) continue;
        // CUE filenames use literal Windows separators, including inside quotes.
        row >> std::ws;
        if (row.peek() == '"') {
            row.get();
            std::getline(row, name, '"');
        } else row >> name;
        std::string extra;
        if (++files != 1 || !(row >> kind) || _stricmp(kind.c_str(), "BINARY") != 0 || (row >> extra) ||
            name.empty() || name.find('\0') != std::string::npos) {
            error = "Select a single-image BINARY CUE; use Write from CUE for audio-file layouts.";
            return false;
        }
        int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(),
            static_cast<int>(name.size()), nullptr, 0);
        if (count <= 0) { error = "Invalid UTF-8 image filename."; return false; }
        std::wstring wide(count, L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(),
            static_cast<int>(name.size()), wide.data(), count);
        image = (std::filesystem::path(cue).parent_path() / wide).lexically_normal().wstring();
    }
    std::error_code ec;
    if (files != 1 || input.bad() || !std::filesystem::is_regular_file(image, ec) || ec) {
        error = "The CUE must name one existing BIN image.";
        return false;
    }
    return true;
}
