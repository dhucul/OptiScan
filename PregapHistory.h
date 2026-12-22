#pragma once
#include "CDStructures.h"
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

// Only direct observations from a completed scan are reusable. Textual
// estimates, rejected Q packets and conclusions based on history never vote.
namespace PregapHistory {
inline constexpr char Header[] = "# OptiScan pregap diagnostics";
inline constexpr char Footer[] = "# End OptiScan pregap diagnostics";
inline constexpr char Prefix[] = "# Q-boundary-v1 ";

inline constexpr char Section[] = "# Direct Q observations v1";

// Keep the diagnostic text and the direct records in one completed file.
// Move each observation exactly once so a long run of rejected reads never
// pushes a vote outside the bounded tail read. Never promote display labels.
inline std::string GroupObservations(std::string_view text) {
	std::string diagnostics, rows;
	diagnostics.reserve(text.size());
	while (!text.empty()) {
		const auto at = text.find(Prefix);
		if (at == std::string_view::npos) break;
		const auto end = text.find('\n', at);
		if (end == std::string_view::npos) break;
		if (at && text[at - 1] != '\n') {
			diagnostics.append(text.substr(0, end + 1));
		} else {
			diagnostics.append(text.substr(0, at));
			rows.append(text.substr(at, end + 1 - at));
		}
		text.remove_prefix(end + 1);
	}
	diagnostics.append(text);
	if (!rows.empty()) {
		if (!diagnostics.empty() && diagnostics.back() != '\n') diagnostics += '\n';
		diagnostics.append(Section).append("\n").append(rows);
	}
	return diagnostics;
}

inline uint64_t Hash(std::string_view bytes) {
	uint64_t h = 14695981039346656037ull;
	for (unsigned char b : bytes) h = (h ^ b) * 1099511628211ull;
	return h;
}

// The smallest non-flat segment hash is insensitive to a small drive
// sample offset when the selected segment is present in both windows.
inline std::optional<uint64_t> Sample(const std::vector<BYTE>& audio) {
	constexpr size_t width = 512;
	std::optional<uint64_t> best;
	for (size_t i = 0; i + width <= audio.size(); i += 4) {
		const auto* p = audio.data() + i;
		int changes = 0;
		for (size_t j = 4; j < width && changes < 32; j += 4)
			if (p[j] != p[j - 4] || p[j + 1] != p[j - 3] ||
				p[j + 2] != p[j - 2] || p[j + 3] != p[j - 1]) ++changes;
		if (changes < 32) continue;
		const auto h = Hash({reinterpret_cast<const char*>(p), width});
		if (!best || h < *best) best = h;
	}
	return best;
}

inline std::string Key(const DiscInfo& disc, int track, uint64_t left, uint64_t right) {
	std::ostringstream key;
	key << disc.leadOutLBA << ':' << disc.selectedSession;
	for (const auto& t : disc.tracks)
		key << '/' << t.session << ',' << t.trackNumber << ',' << t.startLBA << ',' << t.isAudio
			<< ',' << t.hasPreemphasis;
	key << ':' << track << ':' << std::hex << left << ':' << right;
	return key.str();
}

inline std::string Observation(const std::string& key, DWORD edge, DWORD start,
	unsigned modes, wchar_t drive) {
	std::ostringstream row;
	row << Prefix << key << ' ' << edge << ' ' << start << ' ' << modes << ' '
		<< static_cast<unsigned>(drive);
	return row.str() + " " + std::to_string(Hash(row.str()));
}

struct Prior {
	bool agrees = false, conflict = false;
	unsigned modes = 0;
	std::string source;
};

// Search a bounded set of previous completed diagnostics, newest first.
// One or many matching files supply at most one corroboration. An opposing
// direct observation vetoes a history-assisted decision.
template<class Stop>
Prior Lookup(const std::filesystem::path& directory, const std::string& key,
	DWORD edge, DWORD start, Stop stop) {
	namespace fs = std::filesystem;
	Prior result;
	std::error_code ec;
	std::vector<fs::path> paths;
	for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
		if (stop()) return {};
		const auto& path = it->path();
		if (path.extension() == L".log" && path.filename().native().starts_with(L"Pregap_"))
			paths.push_back(path);
	}
	std::sort(paths.rbegin(), paths.rend());
	if (paths.size() > 48) paths.resize(48);
	const std::string prefix = std::string(Prefix) + key + ' ';
	for (const auto& path : paths) {
		if (stop()) return {};
		if (!fs::is_regular_file(fs::symlink_status(path, ec)) || ec) continue;
		const auto size = fs::file_size(path, ec);
		if (ec) continue;
		// Older logs have interleaved rows. Retain their original size limit.
		// New files have at most 99 rows with a 99-track TOC in each key.
		const bool large = size > 4 * 1024 * 1024;
		std::ifstream file(path, std::ios::binary);
		char header[sizeof(Header) + 1]{};
		if (!file.getline(header, sizeof(header))) continue;
		std::string_view title(header, static_cast<size_t>(file.gcount() - 1));
		if (title.ends_with('\r')) title.remove_suffix(1);
		if (title != Header) continue;
		std::string line, row;
		auto readLine = [&]() {
			if (!std::getline(file, line)) return false;
			if (line.ends_with('\r')) line.pop_back();
			return true;
		};
		if (large) {
			constexpr std::streamoff tail = 512 * 1024;
			file.seekg(-tail, std::ios::end);
			file.ignore(tail, '\n'); // discard the partial line at the seek point
			while (readLine() && line != Section) {}
			if (!file || line != Section) continue;
		}
		bool complete = false;
		while (readLine()) {
			if (line == Footer) {
				complete = (!large || !file.eof()) && file.peek() == EOF;
				break;
			}
			if (large && !line.starts_with(Prefix)) break;
			if (line.starts_with(prefix)) {
				if (!row.empty()) break;
				row = line;
			}
		}
		if (!complete || row.empty() || file.bad()) continue;
		std::istringstream fields(row.substr(prefix.size()));
		DWORD oldEdge = 0, oldStart = 0;
		unsigned modes = 0, drive = 0;
		if (!(fields >> oldEdge >> oldStart >> modes >> drive) ||
			!modes || modes > 7 || drive > 127 || oldEdge > oldStart ||
			row != Observation(key, oldEdge, oldStart, modes, static_cast<wchar_t>(drive))) continue;
		if (oldEdge != edge || oldStart != start) { result.conflict = true; continue; }
		result.agrees = true;
		result.modes |= modes;
		if (result.source.empty())
			result.source = drive ? std::string(1, static_cast<char>(drive)) + ":" : "unidentified drive";
	}
	return result;
}
} // namespace PregapHistory
