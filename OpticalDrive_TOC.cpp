#define NOMINMAX
#include "OpticalDrive.h"
#include "BuildInfo.h"
#include "AccurateRip.h"
#include "FileUtils.h"
#include "InterruptHandler.h"
#include "MenuHelpers.h"
#include "DiscRotReadConsistency.h"
#include "PregapHistory.h"
#include "PregapCrc.h"
#include "PregapBudget.h"
#include "DiscAdvice.h"
#include "PlayerCompatibility.h"
#include <string_view>
#include <iostream>
#include <fstream>
#include <filesystem>
#include <cstdio>
#include <sstream>
#include <iomanip>
#include <iterator>
#include <map>
#include <set>
#include <array>
#include <optional>
#include <cstring>
#include <chrono>
#include <utility>

// ============================================================================
// TOC Reading
// ============================================================================
//
// Pregap detection accuracy notes:
// ─────────────────────────────────
// Coarse samples select a window only. The fine scan votes on blocks of
// absolute Q positions, then rereads the boundary in a fresh block. Missing
// or displaced packets cannot supply a vote. For adjacent audio tracks the
// independent verifier walks backwards from INDEX 01, including long gaps.
// Only recovery may realign a displaced Q stream using calibrated timestamps.
// ============================================================================

// ── Sign-bug correction for TOC LBAs ────────────────────────────────────
static DWORD ParseTocLBA(const BYTE* p) {
	DWORD raw = (static_cast<DWORD>(p[0]) << 24) |
		(static_cast<DWORD>(p[1]) << 16) |
		(static_cast<DWORD>(p[2]) << 8) |
		static_cast<DWORD>(p[3]);

	if (raw >= 0x80000000u) {
		int32_t signedVal = static_cast<int32_t>(raw);
		if (signedVal >= -450 && signedVal < 0) {
			return 0;
		}
	}
	return raw;
}

// Helper: returns true if more than PREGAP_TIMEOUT_SEC seconds have elapsed
static bool PregapTimedOut(const std::chrono::steady_clock::time_point& start) {
	constexpr int PREGAP_TIMEOUT_SEC = 30;          // was 15
	auto elapsed = std::chrono::steady_clock::now() - start;
	return std::chrono::duration_cast<std::chrono::seconds>(elapsed).count() >= PREGAP_TIMEOUT_SEC;
}

// Helper: a per-sector scan loop should stop early if it has run past its time
// budget OR the user/app has requested cancellation (Cancel button, or window
// close). Honouring the interrupt flag here lets a long pregap scan abort
// promptly instead of grinding on for up to 30s/track — which is also what lets
// the shutdown path join the worker quickly rather than force-exiting.
static bool PregapShouldStop(const std::chrono::steady_clock::time_point& start) {
	return InterruptHandler::Instance().IsInterrupted() || PregapTimedOut(start);
}

namespace {
// Successful retries must not erase the failed reads that preceded them.
void LogRejectedQ(std::ostream& out, const ScsiDrive::PregapReadStats& stats) {
	if (stats.failed || stats.shortReads || stats.badCrc || stats.nonPosition || stats.invalid || stats.stale)
		out << "    Rejected Q reads: I/O=" << stats.failed << ", short reads=" << stats.shortReads
			<< ", CRC=" << stats.badCrc << ", non-position=" << stats.nonPosition
			<< ", invalid=" << stats.invalid << ", displaced >4=" << stats.stale << ".\n";
}

// The decoder returns records in request order, including the displacement
// of each usable packet. Keep rejected slots as compact LBA ranges so a
// later successful pass never hides which reads needed another attempt.
void LogRejectedSlots(std::ostream& out, DWORD first, DWORD count, ScsiDrive::PregapRead form,
	const std::vector<ScsiDrive::QPosition>& data, bool exact) {
	if (data.size() == count && !exact) return;
	const char* name = form == ScsiDrive::PregapRead::RawPW ? "raw P-W" :
		form == ScsiDrive::PregapRead::AudioQ ? "audio+Q" : "Q-only";
	auto rejected = [&](DWORD from, DWORD to) {
		if (from >= to) return;
		out << "    Rejected " << name << " at LBA " << from;
		if (to - from > 1) out << '-' << to - 1;
		out << '\n';
	};
	DWORD next = first;
	for (const auto& q : data) {
		const DWORD requested = static_cast<DWORD>(static_cast<int64_t>(q.lba) + q.displacement);
		rejected(next, requested);
		if (exact && q.displacement)
			out << "    Rejected " << name << " at LBA " << requested << ", Q reports " << q.lba << '\n';
		next = requested + 1;
	}
	rejected(next, first + count);
}

class InitialPregapScan {
	using Form = ScsiDrive::PregapRead;
	static constexpr DWORD Width = 16;
	struct Label {
		int track = 0, index = -1;
		bool operator==(const Label&) const = default;
	};
	using Block = std::array<Label, Width>;
	ScsiDrive& drive;
	std::ostream& log;
	Block window{};
	DWORD next = 0, windowSize = 0, cursor = 0;
	ScsiDrive::PregapReadStats stats;
	unsigned displaced = 0;
	bool singlesOnly = false;

	// Read each slot at most once per command. A matching CRC alone does
	// not certify that a packet belongs to the sector in this slot.
	bool Sample(DWORD first, DWORD count, Form form, Block& out) {
		if (g_interrupt.IsInterrupted()) return false;
		const auto failures = stats.failed;
		const auto shorts = stats.shortReads;
		const auto data = drive.ReadInitialPregapQBlock(first, count, form, stats);
		LogRejectedSlots(log, first, count, form, data, true);
		for (const auto& q : data) {
			if (q.displacement) { ++displaced; continue; }
			if (q.lba >= first && q.lba - first < count)
				out[q.lba - first] = {q.track, q.index};
		}
		return stats.failed == failures && stats.shortReads == shorts && !g_interrupt.IsInterrupted();
	}

	// A full transfer may still contain no usable Q. Try the other formats
	// for missing slots, preserving earlier majorities. Each format must
	// supply its own two agreeing, address-checked observations.
	bool Vote(DWORD first, DWORD count, Block& result, DWORD target = MAXDWORD) {
		result = {};
		const DWORD begin = target == MAXDWORD ? 0 : target - first;
		const DWORD end = target == MAXDWORD ? count : begin + 1;
		DWORD missing = end - begin;
		for (Form mode : {Form::RawPW, Form::AudioQ, Form::QOnly}) {
			if (g_interrupt.IsInterrupted()) return false;
			Block a{}, b{}, c{};
			if (!Sample(first, count, mode, a)) continue;
			Sample(first, count, mode, b);
			for (DWORD i = begin; i < end; ++i) {
				if (!result[i].track && (!a[i].track || a[i] != b[i])) {
					Sample(first, count, mode, c);
					break;
				}
			}
			for (DWORD i = begin; i < end; ++i) {
				if (result[i].track) continue;
				if (a[i].track && (a[i] == b[i] || a[i] == c[i])) result[i] = a[i];
				else if (b[i].track && b[i] == c[i]) result[i] = b[i];
				else continue;
				--missing;
			}
			if (!missing) break;
		}
		return missing < end - begin && !g_interrupt.IsInterrupted();
	}

	Label Single(DWORD lba) {
		Block data{};
		return Vote(lba, 1, data) ? data[0] : Label{};
	}

public:
	InitialPregapScan(ScsiDrive& d, std::ostream& out) : drive(d), log(out) {}

	void Report(int track) {
		displaced += stats.stale;
		if (displaced) log << "    Track " << track << " initial scan rejected "
			<< displaced << " Q packets with mismatched absolute addresses.\n";
		LogRejectedQ(log, stats);
		stats = {};
		displaced = 0;
		windowSize = 0;
		singlesOnly = false;
	}

	bool Coarse(DWORD lba, DWORD limit, int& track, int& index) {
		windowSize = 0;
		Block sample{};
		const unsigned before = displaced + stats.stale;
		for (Form mode : {Form::RawPW, Form::AudioQ, Form::QOnly})
			if (Sample(lba, 1, mode, sample) && sample[0].track) break;
		// Some drives lag only on single-sector requests. Give the fine
		// scan an aligned starting point before counting a coarse miss.
		if (!sample[0].track && displaced + stats.stale != before && limit - lba > 1)
			Sample(lba, std::min<DWORD>(4, limit - lba), Form::RawPW, sample);
		track = sample[0].track;
		index = sample[0].index;
		return track && !g_interrupt.IsInterrupted();
	}

	// Only sequential consumption reuses a block. Rechecks always start
	// fresh, even when the same sector was just examined in the fine scan.
	bool Fine(DWORD lba, DWORD limit, int& track, int& index) {
		if (lba >= limit || g_interrupt.IsInterrupted()) return false;
		bool emptyBlock = false;
		if (cursor >= windowSize || next != lba) {
			windowSize = singlesOnly ? 1 : std::min(Width, limit - lba);
			// Keep the last sector in a block when splitting a 17-sector tail.
			if (windowSize == Width && limit - lba == Width + 1) --windowSize;
			emptyBlock = !Vote(lba, windowSize, window);
			if (g_interrupt.IsInterrupted()) return false;
			next = lba;
			cursor = 0;
		}
		auto label = window[cursor++];
		if (!label.track && windowSize > 1) {
			label = Single(lba);
			// Prefer singles for this track only if the entire block failed
			// and the first single succeeded. Keep partially useful blocks.
			if (emptyBlock && label.track) {
				singlesOnly = true;
				windowSize = 0;
			}
		}
		++next;
		track = label.track;
		index = label.index;
		return track != 0;
	}

	bool At(DWORD lba, DWORD floor, DWORD last, int& track, int& index) {
		windowSize = 0;
		if (lba < floor || lba > last) return false;
		const DWORD first = lba - std::min<DWORD>(2, lba - floor);
		const DWORD end = lba + std::min<DWORD>(2, last - lba);
		Block data{};
		const auto label = !singlesOnly && end > first && Vote(first, end - first + 1, data, lba)
			? data[lba - first] : Single(lba);
		track = label.track;
		index = label.index;
		return track != 0;
	}
};
}

// A one/two-frame gap cannot satisfy the normal three-sector rule. Require
// both adjacent boundaries instead, using the existing voted Q reader.
static bool ConfirmShortPregap(InitialPregapScan& scan, DWORD floor, DWORD firstIndex0, int count,
	DWORD index01, int track, int previousTrack,
	const std::chrono::steady_clock::time_point& clock, DWORD& missingPosition) {
	if (count < 1 || count > 2 || firstIndex0 == 0 || firstIndex0 >= index01
		|| index01 - firstIndex0 != static_cast<DWORD>(count) || PregapShouldStop(clock)) return false;
	int qt = 0, qi = -1;
	if (!scan.At(firstIndex0 - 1, floor, index01, qt, qi)) {
		missingPosition = firstIndex0 - 1;
		return false;
	}
	if (qt != previousTrack || qi < 1 || PregapShouldStop(clock)) return false;
	if (!scan.At(index01, floor, index01, qt, qi)) {
		missingPosition = index01;
		return false;
	}
	return qt == track && qi == 1 && !PregapShouldStop(clock);
}

namespace {
enum class Position { Unknown, Previous, Gap, Start, Other };

struct PositionVotes {
	std::array<int, 5> counts{};
	int total = 0;
	void Add(Position p) { ++counts[static_cast<size_t>(p)]; ++total; }
	Position Result() const {
		// Require two clean observations. After disagreement require three
		// matching observations and tolerate only one outlier. Alternating
		// reports must not win simply because we stopped on an odd round.
		for (size_t i = 1; i < counts.size(); ++i) {
			if ((counts[i] >= 2 && counts[i] == total) ||
				(counts[i] >= 3 && counts[i] == total - 1)) return static_cast<Position>(i);
		}
		return Position::Unknown;
	}
};

constexpr DWORD SHORT_GAP = 75;
constexpr DWORD TAIL = 15;
constexpr DWORD TOC_TOLERANCE = 75;
constexpr DWORD PREGAP_WINDOW = 450;
using Form = ScsiDrive::PregapRead;
using Record = ScsiDrive::QPosition;
constexpr Form forms[] = {Form::RawPW, Form::QOnly, Form::AudioQ, Form::RawPW, Form::QOnly, Form::AudioQ};

struct PauseVotes {
	int high = 0, low = 0, timed = 0;
	bool Pause() const { return high >= 2 && !low; }
	bool Program() const { return low >= 2 && !high; }
};

using PregapCrc::DecodeQMetadata;

// Only explain a gap in the normal reader at the exact missing frame. These
// packets never vote on position or enter the recovery history.
struct BoundaryMetadata {
	DWORD target = MAXDWORD;
	std::optional<PregapCrc::Packet> packet;
	unsigned matches = 0, metadataReads = 0;
	bool inconsistent = false;

	// Track actual position errors separately from the metadata. Only repeated
	// damage in the boundary window with no valid reread warrants a warning.
	struct PositionReads { unsigned errors = 0; bool validated = false; };
	std::map<DWORD, PositionReads> positions;
	void Observe(const ScsiDrive::PregapReadStats& stats, Form form, const std::vector<Record>& data) {
		if (target == MAXDWORD) return;
		auto nearby = [&](DWORD at) { return std::max(at, target) - std::min(at, target) <= 4; };
		for (DWORD at : stats.damagedPositions)
			if (nearby(at)) ++positions[at].errors;
		for (const auto& q : data)
			if (nearby(q.lba) && q.displacement == 0 && q.crcChecked) positions[q.lba].validated = true;
		const auto& trace = stats.trace;
		if (trace.requested != target || !trace.present) return;
		const auto& q = trace.bytes;
		const auto adr = q[0] & 15;
		if (adr == 2 || adr == 3) ++metadataReads;
		if (inconsistent) return;
		if ((q[0] & 0x40) || !DecodeQMetadata(q) || BcdToBin(q[9]) != target % 75 ||
			(packet && !std::equal(q.begin(), q.begin() + 10, packet->begin()))) {
			inconsistent = true;
			return;
		}
		// Formatted Q may omit its checksum. It cannot corroborate the packet.
		if (form != Form::RawPW && !trace.stored) return;
		if (!PregapCrc::Matches(q)) {
			inconsistent = true;
			return;
		}
		packet = q;
		++matches;
	}

	// An unsupported read format supplies no packet. Its transport errors
	// remain in the log but cannot contradict checksummed target packets.
	bool Explains() const { return matches >= 2 && !inconsistent; }
	bool UnresolvedDamage() const {
		return std::any_of(positions.begin(), positions.end(), [](const auto& p) {
			return p.second.errors >= 2 && !p.second.validated;
		});
	}
};

// All passes share one track-local budget. Offsets are read-command corrections,
// never adjustments to the TOC, the image, or the audio sample offset.
struct PregapReader {
	ScsiDrive& drive;
	std::ostream& log;
	const DiscInfo& disc;
	const TrackInfo& track;
	const DWORD start, floor;
	PregapBudget budget;
	ScsiDrive::PregapReadStats stats;
	BoundaryMetadata metadata;
	int commands = 0, valid = 0;
	bool exhausted = false;
	const char* reason = "Q transition not established";

	PregapReader(ScsiDrive& d, const DiscInfo& info, const TrackInfo& t, DWORD low, std::ostream& out)
		: drive(d), log(out), disc(info), track(t), start(t.startLBA), floor(low) {}

	bool Stop() {
		if (g_interrupt.IsInterrupted() || exhausted) return true;
		if (!budget.Expired()) return false;
		reason = budget.Extended() ? "30 s time limit" : "15 s time limit";
		exhausted = true;
		return true;
	}

	void ReportBudget(std::ostream& details) const {
		if (budget.Extended())
			details << "    Boundary located. Recovery limit extended from 15 to 30 s for confirmation.\n";
	}

	bool Reserve(int count = 1) {
		if (Stop()) return false;
		if (commands > 384 - count) {
			reason = "384 command limit";
			exhausted = true;
			return false;
		}
		commands += count;
		return true;
	}

	bool Transfer(DWORD from, DWORD count, Form form, std::vector<Record>& data) {
		if (!Reserve()) return false;
		// Reuse existing reads. An explicit focused trace takes precedence.
		const DWORD requested = stats.trace.requested;
		if (requested == MAXDWORD) stats.trace.requested = metadata.target;
		data = drive.ReadPregapQBlock(from, count, form, stats);
		LogRejectedSlots(log, from, count, form, data, false);
		metadata.Observe(stats, form, data);
		stats.trace.requested = requested;
		if (Stop()) return false;
		valid += static_cast<int>(data.size());
		return true;
	}
};

struct PregapProbe : PregapReader {
	const TrackInfo& prev;
	const std::optional<DWORD> original;
	std::map<DWORD, int> contraryReads;
	std::optional<DWORD> contraryLBA;
	std::array<std::optional<int>, 3> calibration{};
	std::array<int, 3> singleCorrection{};
	std::optional<Form> singleForm;
	std::map<DWORD, PauseVotes> pause;
	// Retain voted positions from the first recovery attempt. A later
	// sweep must not silently override them when the first attempt stalls.
	std::map<DWORD, Position> observed;
	int passes = 0, matches = 0, conflicts = 0;
	int targeted = 0, guided = 0, pauseSamples = 0;
	bool focused = false;
	bool splitBoundaries = false;
	bool crcRecovered = false;
	DWORD problem;

	PregapProbe(ScsiDrive& d, const DiscInfo& info, const TrackInfo& p, const TrackInfo& t,
		std::optional<DWORD> measured, std::ostream& out)
		: PregapReader(d, info, t, p.startLBA, out), prev(p), original(measured), problem(start) {}

	Position Classify(const Record& q) const {
		if (q.track == prev.trackNumber && q.index >= 1) return Position::Previous;
		if (q.track == track.trackNumber && q.index == 0) return Position::Gap;
		if (q.track == track.trackNumber && q.index == 1) return Position::Start;
		return Position::Other;
	}

	bool Read(DWORD from, DWORD count, Form form, std::vector<Record>& data) {
		if (!Transfer(from, count, form, data)) return false;
		// Find can stop at a missing INDEX 01 before visiting the rest of this block.
		for (const auto& q : data) CheckOriginal(q);
		const size_t mode = static_cast<size_t>(form);
		// Anchor each mode independently at the known INDEX 01. Require
		// another distinct, equally displaced timestamp on the same read.
		if (count > 1 && from <= start && start - from < count) {
			for (const auto& q : data) {
				if (q.lba != start || Classify(q) != Position::Start) continue;
				if (std::any_of(data.begin(), data.end(), [&](const Record& other) {
					return other.lba != start && other.displacement == q.displacement &&
						(other.lba > start ? Classify(other) == Position::Start :
							(Classify(other) == Position::Gap || Classify(other) == Position::Previous));
				})) {
					calibration[mode] = q.displacement;
					singleCorrection[mode] = q.displacement;
				}
			}
		}
		for (const auto& level : stats.levels)
			if (level.pause) ++pauseSamples;
		if (form == Form::RawPW && calibration[mode]) {
			// Only project P onto disc addresses for consistently aligned
			// raw reads. P may survive when the corresponding Q CRC fails.
			const int shift = *calibration[mode];
			if (std::all_of(data.begin(), data.end(), [shift](const Record& q) { return q.displacement == shift; })) {
				for (const auto& p : stats.levels) {
					const int64_t lba = static_cast<int64_t>(p.requested) - shift;
					if (lba < floor || lba > static_cast<int64_t>(start) + 1) continue;
					auto& votes = pause[static_cast<DWORD>(lba)];
					if (p.pause) ++votes.high; else ++votes.low;
					if (data.size() >= 2) ++votes.timed;
				}
			}
		}
		return true;
	}

	bool Single(DWORD target, Form form, std::vector<Record>& data) {
		int& correction = singleCorrection[static_cast<size_t>(form)];
		for (int i = 0; i < 2; ++i) {
			int64_t from = static_cast<int64_t>(target) + correction;
			if (from < floor || from > track.endLBA) { data.clear(); return true; }
			if (!Read(static_cast<DWORD>(from), 1, form, data)) return false;
			if (data.empty()) return true;
			correction = data.front().displacement;
			if (data.front().lba == target) return true;
			data.clear();
		}
		return true;
	}

	bool PauseEdge(DWORD edge) const {
		if (edge <= floor || edge >= start) return false;
		auto before = pause.find(edge - 1), at = pause.find(edge);
		return before != pause.end() && at != pause.end() && before->second.Program() && at->second.Pause();
	}

	// Only corroborate a boundary already confirmed by Q. Require both
	// delayed transitions, each repeated on timestamped raw transfers.
	bool DelayedPauseEdge(DWORD edge) const {
		if (edge <= floor || edge >= start || start >= track.endLBA) return false;
		auto level = [&](DWORD at, bool high) {
			const auto it = pause.find(at);
			return it != pause.end() && it->second.timed >= 2 &&
				(high ? it->second.Pause() : it->second.Program());
		};
		return level(edge, false) && level(edge + 1, true) && level(start, true) && level(start + 1, false);
	}

	// Re-read the entire candidate transition independently. A pass votes
	// only if it observes both sides, never from pooled partial reads.
	bool Confirm(DWORD edge) {
		problem = edge;
		const DWORD left = edge - std::min<DWORD>(2, edge - floor);
		const bool useSingles = singleForm.has_value();
		for (Form form : forms) {
			std::array<Position, 3> seen{};
			auto observe = [&](const Record& q) {
				if (q.lba < left || q.lba > edge) return;
				auto& slot = seen[q.lba - left];
				auto p = Classify(q);
				slot = slot == Position::Unknown || slot == p ? p : Position::Other;
			};
			std::vector<Record> data;
			if (useSingles) {
				for (DWORD i = 0; i <= edge - left; ++i) {
					const DWORD lba = passes % 2 ? edge - i : left + i;
					if (!Single(lba, *singleForm, data)) return false;
					if (!data.empty()) observe(data.front());
				}
			} else {
				// Reproduce a targeted read when the drive cannot deliver
				// larger transfers. Vary the read span on successive passes.
				const bool narrow = (guided || targeted) && passes % 2 == 0;
				const int shift = calibration[static_cast<size_t>(form)].value_or(0);
				const auto from = static_cast<int64_t>(left) + shift;
				const auto to = static_cast<int64_t>(edge) + shift;
				const bool aligned = narrow && from >= floor && to <= track.endLBA;
				const DWORD first = aligned ? static_cast<DWORD>(from) : left - std::min<DWORD>(4, left - floor);
				const DWORD last = aligned ? static_cast<DWORD>(to) : edge + std::min<DWORD>(4, track.endLBA - edge);
				if (!Read(first, last - first + 1, form, data)) return false;
				for (const auto& q : data) observe(q);
			}
			++passes;
			bool complete = true, agrees = true;
			for (DWORD i = 0; i <= edge - left; ++i) {
				const auto expected = left + i < edge ? Position::Previous :
					(edge == start ? Position::Start : Position::Gap);
				if (seen[i] == Position::Unknown) complete = false;
				else if (seen[i] != expected) agrees = false;
			}
			if (!agrees) ++conflicts;
			else if (complete) {
				++matches;
				if (!conflicts) budget.ObserveBoundary();
			}
			if (conflicts > 1) break;
			if (matches >= (conflicts ? 3 : 2)) return true;
		}
		reason = conflicts ? "conflicting boundary passes" : "incomplete boundary passes";
		return false;
	}

	void Report(std::ostream& details, std::optional<DWORD> edge) const {
		details << "    Q scan: " << commands << " commands, " << valid << " valid positions";
		if (passes) details << ", " << matches << "/" << passes << " boundary passes agree";
		details << ", calibration (frames)";
		const char* names[] = {" raw", " Q-only", " audio+Q"};
		bool calibrated = false;
		for (size_t i = 0; i < calibration.size(); ++i) {
			if (!calibration[i]) continue;
			details << names[i] << "=" << *calibration[i];
			calibrated = true;
		}
		if (!calibrated) details << " unavailable";
		details << "; tail retries=" << targeted << ", P-guided=" << guided;
		if (edge && PauseEdge(*edge)) details << ", P corroborates INDEX 00";
		else if (edge && DelayedPauseEdge(*edge)) details << ", P corroborates INDEX 00 with one-frame delay";
		else if (pause.empty() && pauseSamples) details << ", P pause seen without reliable timing";
		else if (pause.empty()) details << ", P unavailable";
		else details << ", no corroborating P transition";
		details << "\n";
		if (!edge) {
			details << "    Stopped at LBA " << problem << ": " << reason
				<< " (I/O=" << stats.failed << ", short reads=" << stats.shortReads
				<< ", CRC=" << stats.badCrc << ", non-position=" << stats.nonPosition
				<< ", invalid=" << stats.invalid << ", displaced >4=" << stats.stale
				<< ", conflicts=" << conflicts << ")\n";
		}
	}

	// Only repeated contrary labels at the same address can veto a normal
	// measurement. A later confirmed replacement still takes precedence.
	void CheckOriginal(const Record& q, std::optional<Form> mode = {}) {
		if (!original || contraryLBA || q.lba < floor || q.lba >= start) return;
		const auto contrary = q.lba < *original ? Position::Gap : Position::Previous;
		if (Classify(q) != contrary) return;
		// Treat retries in the same independent format as one observation.
		const int source = mode ? -1 - static_cast<int>(*mode) : commands;
		const auto [it, inserted] = contraryReads.emplace(q.lba, source);
		if (!inserted && it->second != source) contraryLBA = q.lba;
	}

	std::optional<DWORD> Find();
};

std::optional<DWORD> PregapProbe::Find() {
	// Process 16 addresses per block. Four extra sectors on each side let
	// the reader re-align delayed subcode without crossing the track limits.
	constexpr DWORD WIDTH = 16;
	std::optional<DWORD> candidate;
	DWORD high = start;
	int missing = 0;
	for (;;) {
		const DWORD low = high - std::min(WIDTH - 1, high - floor);
		const DWORD first = low - std::min<DWORD>(4, low - floor);
		const DWORD last = high + std::min<DWORD>(4, track.endLBA - high);
		std::array<PositionVotes, WIDTH> votes{};
		auto collect = [&](const std::vector<Record>& data) {
			std::array<bool, WIDTH> seen{};
			for (const auto& q : data) {
				if (q.lba < low || q.lba > high || seen[q.lba - low]) continue;
				seen[q.lba - low] = true;
				auto& vote = votes[q.lba - low];
				vote.Add(Classify(q));
				// A missing anchor can stop the backward walk before it
				// visits any of the other voted addresses in this block.
				if (vote.total >= 2) observed[q.lba] = vote.Result();
			}
		};
		std::vector<Record> data;
		auto sampleSingle = [&](DWORD target, Form form) {
			if (!Single(target, form, data)) return false;
			collect(data);
			return true;
		};
		// Prefer two different commands. Repeat a working form when the
		// drive accepts only raw P-W or only formatted Q.
		for (Form form : forms) {
			if (!Read(first, last - first + 1, form, data)) return {};
			collect(data);
			if (std::all_of(votes.begin(), votes.begin() + (high - low + 1),
				[](const PositionVotes& v) { return v.Result() != Position::Unknown; })) break;
		}

		for (DWORD lba = high;; --lba) {
			problem = lba;
			const auto& v = votes[lba - low];
			// Narrow reads can isolate a boundary from a failing sector in
			// a larger transfer. Include the two previous-track frames
			// required to verify a gap exactly 15 frames long.
			const bool hint = PauseEdge(lba) || (lba < start && PauseEdge(lba + 1));
			if (v.Result() == Position::Unknown && (hint || (start - lba <= TAIL + 2 && !singleForm))) {
				for (Form form : {Form::RawPW, Form::QOnly, Form::AudioQ, Form::RawPW}) {
					const int shift = calibration[static_cast<size_t>(form)].value_or(0);
					const int64_t center = static_cast<int64_t>(lba) + shift;
					if (center < floor || center > track.endLBA) continue;
					const DWORD at = static_cast<DWORD>(center);
					const DWORD begin = at - std::min<DWORD>(hint ? 1 : 2, at - floor);
					const DWORD end = at + std::min<DWORD>(hint ? 1 : 2, track.endLBA - at);
					if (!Read(begin, end - begin + 1, form, data)) return {};
					if (hint) ++guided; else ++targeted;
					collect(data);
					if (v.Result() != Position::Unknown) break;
				}
			}
			// Some devices reject multi-sector reads or fail the entire
			// transfer when just one sector is damaged. Retry locally.
			// Reuse a successful single-sector mode on drives that refuse
			// blocks, so a typical two-second gap fits in the command budget.
			if (singleForm && v.Result() == Position::Unknown) {
				for (int n = 0; n < 2 && v.Result() == Position::Unknown; ++n)
					if (!sampleSingle(lba, *singleForm)) return {};
			}
			for (Form form : forms) {
				if (v.Result() != Position::Unknown) break;
				if (!sampleSingle(lba, form)) return {};
				if (v.Result() != Position::Unknown) singleForm = form;
			}
			const Position pos = v.Result();
			// Keep a transition provisional until a second adjacent address
			// confirms the previous track, even across a block boundary.
			if (candidate && pos != Position::Previous) { reason = "previous track not sustained"; return {}; }
			if (lba == start) {
				if (pos != Position::Start) { reason = "cannot confirm TOC INDEX 01"; return {}; }
			}
			else if (pos == Position::Previous) {
				// The very next address must have been confirmed as INDEX 00
				// (or INDEX 01 for zero gap), with no missing frames between.
				if (missing) { problem = lba + 1; reason = "missing Q at INDEX 00 boundary"; return {}; }
				// An isolated previous-track report inside a run of INDEX 00
				// would shorten the gap. Reject a contradictory block.
				for (DWORD earlier = low; earlier < lba; ++earlier) {
					const auto before = votes[earlier - low].Result();
					if (before == Position::Gap || before == Position::Start) {
						reason = "reversed Q transition"; return {};
					}
				}
				if (candidate) return candidate;
				// The previous INDEX 01 is itself anchored by the TOC. Do not
				// read into the track before it if only one sector is available.
				if (lba == floor) return lba + 1;
				candidate = lba + 1;
			}
			else if (pos == Position::Gap) {
				missing = 0;
			}
			else if (pos == Position::Unknown && v.total == 0 && lba < start - 1) {
				// Isolated non-position records (e.g. ISRC) are harmless only
				// when surrounded by confirmed gap frames on both sides.
				if (++missing > 3) { reason = "more than three missing Q frames"; return {}; }
			}
			else {
				reason = v.total ? "conflicting or insufficient Q votes" : "no usable Q at boundary";
				return {};
			}
			if (lba == low) break;
		}
		if (low == floor) { reason = "previous TOC start reached"; return {}; }
		high = low - 1;
	}
}

// Preserve both Q addresses. The TOC remains authoritative for audio reads
// and for the primary image layout, including where INDEX 00 equals the TOC.
struct QBoundary {
	DWORD edge, index01;
	bool operator==(const QBoundary&) const = default;

	Position Expected(DWORD lba) const {
		return lba < edge ? Position::Previous : lba < index01 ? Position::Gap : Position::Start;
	}
};

// Vote on the implied absolute origin, once per distinct timestamp in a
// sweep. The first reconstruction still requires unanimous clocks.
struct ClockVotes {
	std::map<int64_t, int> counts;
	int total = 0, best = 0;
	int64_t origin = 0;

	void Add(int64_t value) {
		++total;
		const int count = ++counts[value];
		if (count > best) { best = count; origin = value; }
	}

	bool Consistent(bool local) const {
		return best == total || (local && total - best <= 2 && best * 5 >= total * 4);
	}
};

// Each direction must locate the transition by itself. Never fill holes in
// one sweep with samples from the other speed or carry calibration across
// speed changes. Transfer() enforces the original time and command budgets.
struct PregapSweep {
	PregapProbe& probe;
	// A fixed mode is used only by the last-resort sweeps. Never fill
	// their missing Q positions with a different command format.
	const std::optional<Form> mode;
	std::map<DWORD, Record> positions;
	std::map<DWORD, std::pair<bool, int>> levels; // pause and raw displacement
	const char* reason = "insufficient Q positions";
	int guided = 0;
	bool inferred = false, delayedPause = false;

	explicit PregapSweep(PregapProbe& p, std::optional<Form> only = {})
		: probe(p), mode(only) {}

	// Calibrate P locally, even when the exact TOC frame carries no Q
	// position. Two different absolute addresses must agree on the shift.
	void Calibrate(const std::vector<Record>& data, DWORD lo, DWORD hi) {
		if (data.size() < 2) return;
		const int shift = data.front().displacement;
		bool distinct = false;
		for (const auto& q : data) {
			if (q.displacement != shift) return;
			if (q.lba != data.front().lba) distinct = true;
		}
		if (!distinct) return;
		for (const auto& level : probe.stats.levels) {
			const int64_t at = static_cast<int64_t>(level.requested) - shift;
			if (at >= lo && at <= hi)
				levels[static_cast<DWORD>(at)] = {level.pause, shift};
		}
	}

	bool Collect(DWORD lo, DWORD hi, const std::vector<Record>& data) {
		for (const auto& q : data) {
			if (q.lba < lo || q.lba > hi) continue;
			const auto [it, inserted] = positions.emplace(q.lba, q);
			// Count an address once per independent mode, even when the mode
			// later fails to locate a complete boundary. Ignore overlapping reads.
			if (inserted && mode) probe.CheckOriginal(q, mode);
			if (!inserted && (it->second.track != q.track || it->second.index != q.index ||
				it->second.relativeFrames != q.relativeFrames)) {
				reason = "conflicting Q at one address";
				return false;
			}
		}
		return true;
	}

	bool Block(DWORD lo, DWORD hi) {
		const DWORD first = lo - std::min<DWORD>(4, lo - probe.floor);
		const DWORD last = hi + std::min<DWORD>(4, probe.track.endLBA - hi);
		std::vector<Record> data;
		for (Form form : {Form::RawPW, Form::QOnly, Form::AudioQ}) {
			if (mode && *mode != form) continue;
			if (!probe.Transfer(first, last - first + 1, form, data)) return false;
			if (data.empty()) continue;
			if (form == Form::RawPW) Calibrate(data, lo, hi);
			return Collect(lo, hi, data);
		}
		return true;
	}

	bool RetryPauseEdges() {
		for (const auto& [at, level] : levels) {
			if (!level.first || at <= probe.floor || at >= probe.start || guided >= 4) continue;
			const auto before = levels.find(at - 1);
			if (before == levels.end() || before->second.first || before->second.second != level.second) continue;
			if (positions.contains(at) && positions.contains(at - 1)) continue;
			// P only chooses where to retry. Even a perfect P transition
			// cannot substitute for the Q frames on either side of the edge.
			const int64_t center = static_cast<int64_t>(at) + level.second;
			if (center <= probe.floor || center >= probe.track.endLBA) continue;
			std::vector<Record> data;
			++guided;
			if (!probe.Transfer(static_cast<DWORD>(center - 1), 3, Form::RawPW, data) ||
				!Collect(at - 1, at + 1, data)) return false;
		}
		return true;
	}

	bool Scan(bool forward) {
		// Cover the ordinary six-second search plus a possible one-second
		// discrepancy, two preceding sectors and room to check elapsed time.
		const DWORD low = probe.start - std::min(PREGAP_WINDOW + TOC_TOLERANCE + 2, probe.start - probe.floor);
		const DWORD high = probe.start + std::min(TOC_TOLERANCE + 8, probe.track.endLBA - probe.start);
		for (DWORD offset = 0; offset <= high - low; offset += 16) {
			const DWORD span = std::min<DWORD>(15, high - low - offset);
			const DWORD lo = forward ? low + offset : high - offset - span;
			if (!Block(lo, lo + span)) return false;
			// Avoid a full sweep on drives that reject all three modes.
			if (!offset && positions.empty()) {
				const DWORD from = probe.start - std::min<DWORD>(7, probe.start - low);
				const DWORD to = probe.start + std::min<DWORD>(8, high - probe.start);
				if (!Block(from, to) || positions.empty()) return false;
			}
		}
		return RetryPauseEdges();
	}

	// Keep the detailed frame dump in the report, bounded to the TOC and
	// observed transitions. P is only available on locally aligned raw reads.
	void TraceFrames(std::ostream& details, std::optional<DWORD> gap,
		std::optional<DWORD> firstStart, std::optional<DWORD> lastBefore) const {
		std::set<DWORD> addresses;
		for (auto center : {std::optional<DWORD>(probe.start), gap, firstStart, lastBefore}) {
			if (!center) continue;
			for (int offset = -3; offset <= 3; ++offset) {
				const int64_t at = static_cast<int64_t>(*center) + offset;
				if (at >= probe.floor && at <= probe.track.endLBA)
					addresses.insert(static_cast<DWORD>(at));
			}
		}
		for (const auto lba : addresses) {
			details << "      LBA " << lba;
			if (const auto it = positions.find(lba); it != positions.end()) {
				const auto& q = it->second;
				details << " track=" << q.track << " index=" << q.index << " relative=";
				if (q.relativeFrames < 0) details << "invalid";
				else details << q.relativeFrames << "f";
				details << " displacement=" << q.displacement;
			} else details << " Q=missing";
			const auto p = levels.find(lba);
			details << " P=" << (p == levels.end() ? "n/a" : p->second.first ? "pause" : "program") << '\n';
		}
	}

	// A missing last program packet leaves two possible starts for INDEX 00.
	// Some discs put BOTH P transitions one sector after Q. Calibrate that
	// delay at the fully visible INDEX 01, then test it at the leading edge.
	// Never take the P bit from the unreadable slot as evidence.
	bool DelayedPauseAt(DWORD edge, DWORD index01) const {
		if (mode || probe.original || probe.conflicts || index01 != probe.start ||
			edge <= probe.floor || edge - probe.floor < 3 || edge >= index01 ||
			index01 - edge < 4 || probe.track.endLBA - index01 < 2 ||
			probe.problem != edge - 1 || positions.contains(edge - 1)) return false;
		// The initial backward Q walk must independently bracket this same
		// one-frame hole. A lost first gap packet is not a usable marker.
		auto voted = [&](DWORD at, Position expected) {
			const auto it = probe.observed.find(at);
			return it != probe.observed.end() && it->second == expected;
		};
		if (!voted(edge - 2, Position::Previous) || !voted(edge, Position::Gap) ||
			!voted(index01, Position::Start)) return false;

		// Require CRC-checked Q clocks on both sides of each transition.
		// Each P sample must be aligned locally to this sweep's Q timestamps.
		auto check = [&](DWORD at, Position expected, bool pause) {
			const auto q = positions.find(at);
			const auto p = levels.find(at);
			return q != positions.end() && q->second.crcChecked && q->second.relativeFrames >= 0 &&
				probe.Classify(q->second) == expected && p != levels.end() &&
				p->second.first == pause && p->second.second == q->second.displacement;
		};
		if (!check(edge - 3, Position::Previous, false) || !check(edge - 2, Position::Previous, false) ||
			positions.at(edge - 3).relativeFrames + 1 != positions.at(edge - 2).relativeFrames ||
			!check(index01 - 1, Position::Gap, true)) return false;
		const int last = positions.at(index01 - 1).relativeFrames;
		if (last > 1) return false;
		for (int i = 0; i < 3; ++i) {
			if (!check(edge + i, Position::Gap, i != 0) ||
				positions.at(edge + i).relativeFrames != static_cast<int>(index01 - edge) - 1 - i + last ||
				!check(index01 + i, Position::Start, i == 0) ||
				positions.at(index01 + i).relativeFrames != i) return false;
		}
		for (auto it = levels.upper_bound(edge); it != levels.end() && it->first <= index01; ++it)
			if (!it->second.first) return false;
		return true;
	}

	std::optional<QBoundary> Locate(std::ostream& details, bool trace = true, bool allowDelayedPause = false) {
		std::optional<DWORD> gap, firstStart, lastBefore;
		int starts = 0;
		for (const auto& [lba, q] : positions) {
			const auto pos = probe.Classify(q);
			if (pos == Position::Start) {
				if (!firstStart) firstStart = lba;
				++starts;
			} else if (pos == Position::Gap) {
				if (!gap) gap = lba;
				lastBefore = lba;
			} else if (pos == Position::Previous) lastBefore = lba;
		}
		const bool local = mode.has_value();
		if (local && trace) TraceFrames(details, gap, firstStart, lastBefore);
		if (!firstStart || starts < 3) { reason = "fewer than three INDEX 01 positions"; return {}; }
		if (!lastBefore) { reason = "no preceding program or INDEX 00 positions"; return {}; }
		if (*lastBefore >= *firstStart) { reason = "reversed INDEX 01 transition"; return {}; }

		// Scope only timing votes to the 16 frames on each side of the
		// transition. Track/index contradictions still veto the entire sweep.
		constexpr DWORD window = 16;
		ClockVotes elapsed, countdown;
		bool allZero = true;
		for (const auto& [lba, q] : positions) {
			if (q.relativeFrames < 0) continue;
			const auto pos = probe.Classify(q);
			if (pos == Position::Start && (!local || lba - *firstStart < window))
				elapsed.Add(static_cast<int64_t>(lba) - q.relativeFrames);
			if (pos == Position::Gap && (!local || *lastBefore - lba < window)) {
				countdown.Add(static_cast<int64_t>(lba) + q.relativeFrames);
				if (q.relativeFrames != 0) allZero = false;
			}
		}
		if (local) {
			details << "      Local timing votes: elapsed " << elapsed.best << "/" << elapsed.total;
			if (elapsed.total) details << " at " << elapsed.origin;
			details << ", countdown " << countdown.best << "/" << countdown.total;
			if (countdown.total) details << " at " << countdown.origin;
			details << ".\n";
		}
		inferred = *lastBefore + 1 != *firstStart;
		const bool direct = local && !inferred;
		if (direct) {
			// A directly observed transition can survive an unusable clock.
			// Require uninterrupted new program data as well as the preceding
			// frames checked below. Never bridge a hole on index labels alone.
			for (DWORD i = 1; i <= 2; ++i) {
				const auto it = positions.find(*firstStart + i);
				if (it == positions.end() || probe.Classify(it->second) != Position::Start) {
					reason = "direct INDEX 01 not sustained for three frames";
					return {};
				}
			}
		}
		if (!direct && !elapsed.Consistent(local)) { reason = "split elapsed time votes"; return {}; }
		if (!direct && !countdown.Consistent(local)) { reason = "split countdown votes"; return {}; }
		if (inferred && elapsed.best < 3) { reason = "insufficient elapsed time votes"; return {}; }
		const int64_t anchor = inferred ? elapsed.origin : *firstStart;
		// Never override a consistent competing origin. The countdown
		// can end at either zero or one on the last INDEX 00 sector.
		if (elapsed.total && elapsed.Consistent(local) && elapsed.origin != anchor) {
			reason = "elapsed time contradicts observed INDEX 01"; return {};
		}
		if (countdown.total && countdown.Consistent(local) &&
			countdown.origin != anchor && countdown.origin != anchor - 1) {
			reason = "countdown disagrees with INDEX 01"; return {};
		}
		reason = "INDEX 01 outside search range";
		const auto delta = anchor - probe.start;
		if (std::abs(delta) > TOC_TOLERANCE || anchor <= *lastBefore || anchor > *firstStart) return {};
		// A larger hole around 01 needs independent timing on both sides.
		if (*firstStart - *lastBefore > 4 && (countdown.best < 2 || *firstStart - *lastBefore > 16)) {
			reason = "unconfirmed hole around INDEX 01"; return {};
		}
		const DWORD index01 = static_cast<DWORD>(anchor);
		const DWORD edge = gap.value_or(index01);
		reason = "no exact INDEX 00 boundary compatible with TOC";
		if (!gap && index01 != probe.start) return {};
		if (gap && edge >= probe.start) {
			// Both markers are diagnostic only. Require direct
			// transitions and a running elapsed clock in each independent mode.
			if (!direct) { reason = "Gap at or after TOC needs direct, independent Q reads"; return {}; }
			reason = "Missing previous program between TOC and INDEX 00";
			for (DWORD at = probe.start; at < edge; ++at) {
				const auto it = positions.find(at);
				if (it == positions.end() || probe.Classify(it->second) != Position::Previous) return {};
			}
			reason = "Gap at or after TOC lacks reliable elapsed timing";
			if (!elapsed.Consistent(true) || elapsed.best < 3) return {};
			for (int i = 0; i < 3; ++i)
				if (positions.at(index01 + i).relativeFrames != i) return {};
			const bool frozen = allZero && countdown.total >= 2;
			if (!countdown.total || (!frozen && !countdown.Consistent(true))) {
				reason = "Gap at or after TOC has contradictory countdowns"; return {};
			}
			if (frozen) details << "      Frozen zero countdown. Direct index change and elapsed clock agree.\n";
		}
		reason = "missing preceding program frames at boundary";
		if (edge <= probe.floor || (edge - probe.floor > 1 && !positions.contains(edge - 2))) return {};
		if (!positions.contains(edge - 1)) {
			if (!allowDelayedPause || !gap || inferred || !DelayedPauseAt(edge, index01)) return {};
			delayedPause = true;
		}
		const QBoundary boundary{edge, index01};
		reason = "contradictory track or index";
		DWORD last = edge - 1;
		for (const auto& [lba, q] : positions) {
			if (probe.Classify(q) != boundary.Expected(lba)) return {};
			if (lba < edge || lba >= index01) continue;
			if (lba - last > 4) { reason = "missing Q within pregap"; return {}; }
			last = lba;
		}
		return boundary;
	}
};

using Labels = std::map<DWORD, Position>;

void AddLabel(Labels& labels, DWORD lba, Position pos) {
	const auto [it, inserted] = labels.emplace(lba, pos);
	if (!inserted && it->second != pos) it->second = Position::Other;
}

// Prefer a hole immediately before the earliest gap label. A normal
// measurement and the stopped backward walk are useful even without a sweep.
DWORD MissingAddress(const PregapProbe& probe, const Labels& labels) {
	for (const auto& [at, pos] : labels) {
		if (pos != Position::Gap) continue;
		if (at > probe.floor && !labels.contains(at - 1)) return at - 1;
		if (at > probe.floor + 1 && !labels.contains(at - 2)) return at - 2;
		break;
	}
	if (probe.problem != probe.start && !labels.contains(probe.problem)) return probe.problem;
	if (probe.original && *probe.original > probe.floor &&
		(labels.empty() || labels.contains(probe.start))) return *probe.original - 1;
	return probe.start;
}

void TraceBoundaryPacket(std::ostream& out, const ScsiDrive::PregapReadStats::Trace& trace,
	DWORD first, DWORD count, Form mode) {
	std::ostringstream line;
	line << "      Requested LBA " << trace.requested << " in " << first << '+' << count
		<< ": " << trace.result;
	const auto& q = trace.bytes;
	if (trace.present) {
		line << " ADR=" << (q[0] & 15) << " Q=" << std::hex << std::setfill('0');
		for (auto b : q) line << std::setw(2) << unsigned(b);
		line << " CRC stored=" << std::setw(4) << trace.stored
			<< " computed=" << std::setw(4) << trace.calculated;
		const int adr = q[0] & 15;
		if (adr == 1) {
			for (int i : {3, 7}) {
				line << (i == 3 ? " relative" : " absolute") << "(raw BCD)="
					<< std::setw(2) << unsigned(q[i]) << ':' << std::setw(2) << unsigned(q[i + 1])
					<< ':' << std::setw(2) << unsigned(q[i + 2]);
			}
		} else if (adr == 2 || adr == 3) {
			line << (adr == 2 ? " MCN" : " ISRC");
			if (mode != Form::RawPW && !trace.stored) line << " (CRC omitted)";
			else if (!PregapCrc::Matches(q)) line << " (CRC mismatch)";
			else if (const auto code = DecodeQMetadata(q))
				line << '=' << *code << " frame=" << std::setw(2) << unsigned(q[9]) << " (CRC valid)";
			else line << " (invalid encoding)";
		}
	}
	out << line.str() << '\n';
}

// Use the same cache-size rule as the other hardware scans. Leave room
// for the actual Q requests and never count a seek as proof of eviction.
bool EvictBoundary(PregapProbe& probe, DWORD first, DWORD last, std::ostream& details) {
	std::vector<BYTE> page;
	if (!probe.Reserve(2)) return false;
	int kb = 0;
	if (probe.drive.GetModePage2A(page) && page.size() >= 14)
		kb = (page[12] << 8) | page[13];
	const int budget = (384 - probe.commands - 32) * (24 * AUDIO_SECTOR_SIZE / 1024);
	if (budget <= 0 || probe.Stop()) return false;
	const bool known = kb > 0 && kb <= budget;
	const int size = known ? kb : std::min(budget, 64);
	const bool read = DiscRot::EvictAudioCacheRange(first, last,
		{{probe.floor, probe.track.endLBA}}, size,
		[&](DWORD at, DWORD count, BYTE* audio) {
			return probe.Reserve() && probe.drive.ReadSectorsAudioOnly(at, count, audio);
		}, [&]() { return probe.Stop(); });
	details << "    Cache eviction: reported " << kb << " KiB, "
		<< (known && read ? "read past reported capacity" : "unconfirmed") << ".\n";
	return known && read && !probe.Stop();
}

void ApproachBoundary(PregapProbe& probe, DWORD first, DWORD last, bool reverse, std::ostream& details) {
	const bool before = first - probe.floor > 100;
	const bool after = probe.track.endLBA - last > 100;
	if (!before && !after) { details << "      No safe distant audio range.\n"; return; }
	const bool above = (reverse && after) || !before;
	const DWORD distantLBA = above ? last + std::min<DWORD>(1500, probe.track.endLBA - last - 7)
		: first - std::min<DWORD>(1500, first - probe.floor);
	if (!probe.Reserve()) return;
	const bool moved = probe.drive.SeekToLBA(distantLBA);
	std::array<BYTE, 8 * AUDIO_SECTOR_SIZE> buf{};
	if (!probe.Reserve()) return;
	const bool read = probe.drive.ReadSectorsAudioOnly(distantLBA, 8, buf.data());
	if (!probe.Reserve()) return;
	const bool back = probe.drive.SeekToLBA(above ? last : first);
	details << "      Reseek from LBA " << distantLBA << " (" << (above ? "above" : "below")
		<< "), seek=" << moved << " distant read=" << read << " return=" << back << ".\n";
}

std::optional<std::string> AudioKey(PregapReader& probe, DWORD first, DWORD second) {
	if (probe.disc.tocRepaired) return {};
	std::vector<BYTE> window(8 * AUDIO_SECTOR_SIZE);
	auto sample = [&](DWORD lba) -> std::optional<uint64_t> {
		if (!probe.Reserve() || !probe.drive.ReadSectorsAudioOnly(lba, 8, window.data()) ||
			probe.Stop()) return {};
		return PregapHistory::Sample(window);
	};
	const auto left = sample(first);
	if (!left) return {};
	const auto right = sample(second);
	if (!right || *left == *right) return {};
	return PregapHistory::Key(probe.disc, probe.track.trackNumber, *left, *right);
}

std::optional<std::string> HistoryKey(PregapProbe& probe) {
	// Bind observations to the whole TOC and to the content of the two
	// adjacent tracks. Never store audio bytes or match on silence alone.
	if (probe.start - probe.floor < 32 || probe.track.endLBA - probe.start < 32) return {};
	return AudioKey(probe, probe.floor + (probe.start - probe.floor) / 2,
		probe.start + (probe.track.endLBA - probe.start) / 2);
}

// A repair never goes into the normal Q reader, its vote map or the
// direct-observation history. Inspect a new raw window with one marked
// exception, only after the unmodified formats have had their full chance.
struct BoundaryRepair {
	PregapCrc::Consensus raw;
	std::vector<std::pair<Form, Record>> direct;

	std::optional<QBoundary> Try(PregapProbe& probe, std::ostream& details, DWORD target,
		DWORD lo, DWORD hi, const Labels& evidence, std::optional<QBoundary> agreed) const {
		if (probe.Stop() || probe.conflicts || probe.contraryLBA || !raw.original) return {};
		auto reject = [&](const char* reason) -> std::optional<QBoundary> {
			details << "    CRC recovery rejected: " << reason << ".\n";
			return {};
		};
		if (!raw.Ready()) return reject(raw.split ? "different damaged packets" : "fewer than three raw layouts");
		const auto fix = PregapCrc::UniqueRepair(*raw.original, target);
		if (!fix) return reject("no unique one-bit position repair at the exact target LBA");
		std::ostringstream packet;
		packet << std::hex << std::setfill('0');
		for (auto b : *raw.original) packet << std::setw(2) << unsigned(b);
		packet << " corrected=";
		for (auto b : fix->packet) packet << std::setw(2) << unsigned(b);
		packet << " byte[" << std::dec << fix->byte << "] xor=0x" << std::hex << std::setw(2) << unsigned(fix->mask);
		details << "    CRC candidate at LBA " << target << " from " << raw.layouts.size()
			<< " raw layouts: original=" << packet.str() << " track=" << fix->track
			<< " index=" << fix->index << " relative=" << fix->relative << "f.\n";

		const Record repaired{target, fix->track, fix->index, 0, fix->relative, false};
		if (probe.Classify(repaired) == Position::Other) return reject("unexpected track or index");
		auto samePosition = [&](const Record& q) {
			return q.track == repaired.track && q.index == repaired.index &&
				q.relativeFrames == repaired.relativeFrames;
		};
		// A clean raw retry can veto a repair, but cannot independently
		// corroborate a checksum-only change to another raw packet.
		bool formattedMatch = false;
		for (const auto& [form, q] : direct) {
			if (!samePosition(q)) return reject("direct target reading disagrees");
			if (form == Form::QOnly || form == Form::AudioQ) formattedMatch = true;
		}
		if (fix->byte >= 10 && !formattedMatch)
			return reject("checksum-only change without matching CRC-checked Q-only or audio+Q");

		probe.drive.SetSpeed(8);
		ApproachBoundary(probe, lo, hi, true, details);
		PregapSweep check(probe, Form::RawPW);
		for (DWORD end = hi;;) {
			const DWORD first = end - std::min<DWORD>(15, end - lo);
			if (!check.Block(first, end) || probe.Stop()) return {};
			if (first == lo) break;
			end = first - 1;
		}
		const auto [it, inserted] = check.positions.emplace(target, repaired);
		if (!inserted && !samePosition(it->second)) return reject("fresh raw target disagrees");
		const auto result = check.Locate(details, false);
		if (!result || check.inferred) return reject("no complete track and index transition");
		if (agreed && *agreed != *result) return reject("another boundary was observed");
		const auto [edge, start] = *result;
		if (edge - probe.floor < 2 || target <= lo || target >= hi ||
			target < edge - 2 || target > start) return reject("target outside the supported transition");
		// A repaired packet must not invent a displaced TOC start on its own.
		if (start != probe.start && !agreed) return reject("shifted INDEX 01 lacks independent support");

		for (const auto& [lba, pos] : evidence)
			if (lba >= lo && lba <= hi && pos != result->Expected(lba))
				return reject("another read mode contradicts the repair");
		for (const auto& [lba, pos] : probe.observed)
			if (pos != Position::Unknown && pos != result->Expected(lba))
				return reject("earlier Q votes contradict the repair");

		// Require intact immediate neighbors, two preceding program frames
		// and the actual start with its elapsed clock running from zero.
		for (DWORD lba : {target - 1, target + 1, edge - 2, edge - 1, edge,
			start - 1, start, start + 1, start + 2}) {
			const auto pos = check.positions.find(lba);
			if (pos == check.positions.end() || (lba != target && !pos->second.crcChecked) ||
				pos->second.relativeFrames < 0) return reject("missing or invalid neighboring position");
		}
		if (check.positions.at(edge - 2).relativeFrames + 1 != check.positions.at(edge - 1).relativeFrames)
			return reject("previous program clock disagrees");
		for (DWORD i = 0; i < 3; ++i)
			if (check.positions.at(start + i).relativeFrames != static_cast<int>(i))
				return reject("elapsed clock disagrees");

		// Each usable countdown must resolve to the same end convention.
		// An isolated repaired INDEX 00 with no clean countdown cannot vote.
		std::optional<int> convention;
		bool cleanCountdown = false;
		for (const auto& [lba, q] : check.positions) {
			if (lba < edge || lba >= start) continue;
			const int difference = static_cast<int>(start - lba) - q.relativeFrames;
			if ((difference != 0 && difference != 1) || (convention && difference != *convention))
				return reject("inconsistent pregap countdown");
			convention = difference;
			if (lba != target && q.crcChecked) cleanCountdown = true;
		}
		if (start > edge && !cleanCountdown) return reject("no clean countdown to corroborate the gap");
		if (auto key = HistoryKey(probe)) {
			const auto prior = PregapHistory::Lookup(std::filesystem::path(GetWorkingDirectory()) / L"PregapLogs",
				*key, edge, start, [&]() { return probe.Stop(); });
			if (prior.conflict) return reject("conflicting prior direct boundary");
		}
		if (probe.Stop() || probe.contraryLBA) return {};
		details << "    CRC-recovered LBA " << target << ": Q boundary " << edge << " to " << start
			<< " (" << start - edge << " frames). Neighboring clocks and indexes agree.\n";
		probe.crcRecovered = true;
		return result;
	}
};

// A fresh pass per format. Only that format's own aligned target reads
// may fill its hole. No frame is borrowed from another pass or log.
std::optional<QBoundary> FocusBoundary(PregapProbe& probe, std::ostream& details,
	Labels& evidence, std::optional<QBoundary> agreed, int required) {
	if (probe.Stop() || probe.contraryLBA || probe.conflicts >= 2) return {};
	const DWORD target = MissingAddress(probe, evidence);
	// An unreadable INDEX 01 can be many sectors beyond the start of a
	// known countdown. Keep both transitions in this mode's fresh read.
	DWORD left = std::min(target, probe.original.value_or(probe.start));
	DWORD anchor = probe.start;
	for (const auto& [lba, pos] : evidence) {
		if (pos == Position::Gap) left = std::min(left, lba);
		if (pos == Position::Start) { anchor = lba; break; }
	}
	const DWORD right = std::max({target, anchor, probe.start});
	const DWORD lo = left - std::min<DWORD>(4, left - probe.floor);
	const DWORD hi = right + std::min<DWORD>(5, probe.track.endLBA - right);
	details << "    Focused boundary at LBA " << target << " (range " << lo << '-' << hi << ").\n";
	probe.drive.SetSpeed(8);
	const bool evicted = EvictBoundary(probe, lo, hi, details);
	BoundaryRepair repair;
	int matches = 0;
	unsigned modes = 0;
	bool split = false, firstReverse = false;
	for (Form mode : {Form::RawPW, Form::QOnly, Form::AudioQ}) {
		if (probe.Stop()) return {};
		const bool reverse = matches ? !firstReverse : mode == Form::QOnly;
		probe.drive.SetSpeed(reverse ? 8 : 4);
		details << "    Focused " << (mode == Form::RawPW ? "raw P-W" :
			mode == Form::QOnly ? "Q-only" : "audio+Q") << " (requested " << (reverse ? 8 : 4) << "x):\n";
		ApproachBoundary(probe, lo, hi, reverse, details);
		if (probe.Stop()) return {};
		PregapSweep sweep(probe, mode);
		bool usable = true, checkedTarget = false;
		const int shift = probe.calibration[static_cast<size_t>(mode)].value_or(0);
		const auto slot = static_cast<int64_t>(target) + shift;
		if (slot < probe.floor || slot > probe.track.endLBA) continue;
		// Vary the target slot independently of the device's subcode lag.
		for (auto [before, after] : {std::pair{0u, 4u}, {3u, 3u}, {8u, 0u}, {0u, 0u}}) {
			const DWORD at = static_cast<DWORD>(slot);
			const DWORD first = at - std::min<DWORD>(before, at - probe.floor);
			const DWORD last = at + std::min<DWORD>(after, probe.track.endLBA - at);
			std::vector<Record> data;
			probe.stats.trace.requested = at;
			if (!probe.Transfer(first, last - first + 1, mode, data)) return {};
			TraceBoundaryPacket(details, probe.stats.trace, first, last - first + 1, mode);
			const auto& trace = probe.stats.trace;
			// The trace uses the calibrated command slot. UniqueRepair still
			// requires the corrected Q clock to address the logical target.
			if (mode == Form::RawPW && trace.present && trace.requested == at)
				repair.raw.Observe(trace.bytes, first, last - first + 1);
			probe.stats.trace.requested = MAXDWORD;
			for (const auto& q : data) {
				if (q.lba == target && q.crcChecked) {
					checkedTarget = true;
					repair.direct.emplace_back(mode, q);
				}
				if (q.lba >= lo && q.lba <= hi) AddLabel(evidence, q.lba, probe.Classify(q));
			}
			if (!sweep.Collect(lo, hi, data)) usable = false;
		}
		if (!usable) { split = true; continue; }
		if (!checkedTarget) {
			details << "      No CRC-validated position at target.\n";
			continue;
		}
		// Read the entire intervening countdown in the same mode, so an
		// isolated label cannot create a new edge disconnected from INDEX 01.
		for (DWORD at = lo; at <= hi; at += 16) {
			if (!sweep.Block(at, std::min(hi, at + 15))) { usable = false; break; }
		}
		if (probe.Stop()) return {};
		for (const auto& [lba, q] : sweep.positions) AddLabel(evidence, lba, probe.Classify(q));
		if (!usable) { split = true; continue; }
		const auto result = sweep.Locate(details, false);
		if (!result || sweep.inferred) {
			details << "      Rejected: " << (result ? "inferred INDEX 01" : sweep.reason) << ".\n";
			continue;
		}
		const auto& q = *result;
		// The target must address this transition. Require intact CRCs on
		// both sides of the gap and a running elapsed clock at INDEX 01.
		if (target < q.edge - std::min<DWORD>(2, q.edge) || target > q.index01) continue;
		const auto& packet = sweep.positions.at(target);
		if (target >= q.edge && target < q.index01) {
			const int countdown = static_cast<int>(q.index01 - target);
			if (packet.relativeFrames != countdown && packet.relativeFrames != countdown - 1 &&
				!(q.edge >= probe.start && packet.relativeFrames == 0)) usable = false;
		}
		if (target < q.edge && target > lo) {
			const auto before = sweep.positions.find(target - 1);
			if (before == sweep.positions.end() || before->second.relativeFrames < 0 ||
				packet.relativeFrames != before->second.relativeFrames + 1) usable = false;
		}
		for (DWORD lba : {q.edge - 1, q.edge, q.index01 - 1, q.index01, q.index01 + 1, q.index01 + 2}) {
			const auto it = sweep.positions.find(lba);
			if (it == sweep.positions.end() || !it->second.crcChecked ||
				(lba >= q.index01 && it->second.relativeFrames != static_cast<int>(lba - q.index01)))
				usable = false;
		}
		if (!usable) { details << "      Missing CRC or elapsed clock at transition.\n"; continue; }
		details << "      Direct boundary " << q.edge << " to " << q.index01 << ".\n";
		if (!matches) firstReverse = reverse;
		if (agreed && *agreed != q) split = true;
		else {
			agreed = q;
			++matches;
			modes |= 1u << static_cast<unsigned>(mode);
			if (!split) probe.budget.ObserveBoundary();
		}
	}
	if (probe.Stop() || split) {
		if (split) {
			probe.splitBoundaries = true;
			details << "    Focused reads disagree.\n";
		}
		return {};
	}
	if (!agreed || !matches) {
		details << "    Focused reads inconclusive.\n";
		return repair.Try(probe, details, target, lo, hi, evidence, agreed);
	}
	for (const auto& [lba, pos] : evidence) {
		if (lba >= lo && lba <= hi && pos != agreed->Expected(lba)) {
			details << "    Focused reads vetoed by contrary Q at LBA " << lba << ".\n";
			return {};
		}
	}
	for (const auto& [lba, pos] : probe.observed)
		if (pos != Position::Unknown && pos != agreed->Expected(lba)) return {};

	bool corroborated = false;
	if (auto key = HistoryKey(probe)) {
		const auto prior = PregapHistory::Lookup(std::filesystem::path(GetWorkingDirectory()) / L"PregapLogs",
			*key, agreed->edge, agreed->index01, [&]() { return probe.Stop(); });
		if (probe.Stop()) return {};
		// Persist only what this scan actually read, never imported votes.
		details << PregapHistory::Observation(*key, agreed->edge, agreed->index01, modes,
			probe.drive.GetDriveLetter()) << '\n';
		if (prior.conflict) {
			details << "    Conflicting earlier boundary for matching TOC and audio.\n";
			return {};
		}
		if (prior.agrees) {
			corroborated = evicted || (prior.modes & ~modes) != 0;
			details << "    Matching prior scan from " << prior.source << (corroborated ?
				" corroborates current Q.\n" : " lacks an independent read.\n");
		}
	} else details << "    No reliable audio match key for cross-scan verification.\n";
	if (probe.Stop()) return {};
	if (matches + int(corroborated) < required) {
		details << "    Insufficient focused evidence: " << matches
			<< " current format(s), " << int(corroborated) << " prior vote.\n";
		return repair.Try(probe, details, target, lo, hi, evidence, agreed);
	}
	details << "    Confirmed by " << matches << " current format(s)"
		<< (matches < required ? " and a prior scan" : "") << ".\n";
	probe.focused = true;
	return agreed;
}

// Retry an inconclusive reconstruction with a separate frame map per
// command format. Two modes must each establish the entire transition.
// Always check the third mode for contradictions, even after two matches.
std::optional<QBoundary> CompareReadModes(PregapProbe& probe, std::ostream& details,
	std::optional<QBoundary> agreed, int required) {
	int matches = 0;
	bool forward = true, disagreement = false;
	Labels evidence;
	for (Form mode : {Form::RawPW, Form::QOnly, Form::AudioQ}) {
		if (probe.Stop()) return {};
		// If one mode is unsupported, the next one must still scan from
		// the opposite end at a different speed from the successful one.
		const int speed = forward ? 4 : 8;
		probe.drive.SetSpeed(speed);
		PregapSweep sweep(probe, mode);
		const int before = probe.commands;
		const bool complete = sweep.Scan(forward);
		if (g_interrupt.IsInterrupted()) return {};
		const char* name = mode == Form::RawPW ? "raw P-W" : mode == Form::QOnly ? "Q-only" : "audio+Q";
		details << "    Independent " << name << (forward ? " forward" : " backward")
			<< " (requested " << speed << "x): " << probe.commands - before << " commands, "
			<< sweep.positions.size() << " positions, P-guided=" << sweep.guided << ".\n";
		if (probe.exhausted) { details << "      Stopped: " << probe.reason << ".\n"; return {}; }
		// Failed modes cannot contribute missing frames to another mode,
		// but keep any contrary observations for the final boundary check.
		for (const auto& [lba, q] : sweep.positions)
			AddLabel(evidence, lba, probe.Classify(q));
		const auto result = complete ? sweep.Locate(details) : std::nullopt;
		if (!result) {
			details << "      Rejected: " << sweep.reason << ".\n";
			if (!matches) forward = !forward;
			continue;
		}
		details << "      Edge LBA " << result->edge << ", Q INDEX 01 " << result->index01
			<< (sweep.inferred ? " (local timing consensus)" : " (direct track/index transition)") << ".\n";
		if (agreed && *agreed != *result) disagreement = true;
		else {
			agreed = result;
			++matches;
			if (!disagreement) probe.budget.ObserveBoundary();
		}
		forward = !forward;
	}
	if (disagreement) {
		probe.splitBoundaries = true;
		details << "    Rejected: independent boundaries disagree.\n";
		return {};
	}
	if (!agreed || matches < required) {
		details << "    Insufficient independent modes (" << matches << "/" << required << ").\n";
		return FocusBoundary(probe, details, evidence, agreed, required);
	}
	for (const auto& [lba, pos] : evidence) {
		if (lba >= std::min(probe.start, agreed->edge - 1) && lba <= agreed->index01 + 2 &&
			pos != agreed->Expected(lba)) {
			details << "    Rejected: contrary mode evidence at LBA " << lba << ".\n";
			return {};
		}
	}
	details << "    " << matches << " independent read modes agree.\n";
	return agreed;
}

std::optional<QBoundary> ReconstructPregap(PregapProbe& probe, std::ostream& details) {
	std::optional<QBoundary> agreed;
	// Keep the three-match rule after a contrary confirmation pass.
	const int required = probe.conflicts && !probe.matches ? 3 : 2;
	int matches = 0;
	bool forward = true;
	for (int speed : {4, 8, 2}) {
		// For a measured but unverified gap, go straight to independent
		// formats. A single-format sweep must not replace that measurement.
		if (probe.original) break;
		if (probe.Stop() || (speed == 2 && !agreed)) break;
		probe.drive.SetSpeed(speed);
		PregapSweep sweep(probe);
		const int before = probe.commands;
		// Only the two independent directional sweeps can bridge the missing
		// program frame. A repeat at the original speed cannot vote for it.
		const auto result = sweep.Scan(forward) ? sweep.Locate(details, true, speed != 2) : std::nullopt;
		if (g_interrupt.IsInterrupted()) return {};
		details << "    Reconstruction " << (forward ? "forward" : "backward")
			<< " (requested " << speed << "x): " << probe.commands - before << " commands, "
			<< sweep.positions.size() << " positions, P-guided=" << sweep.guided << ", ";
		if (!result) {
			details << (probe.exhausted ? probe.reason : sweep.reason) << ".\n";
			if (!agreed) forward = !forward;
			continue;
		}
		details << "edge LBA " << result->edge << ", Q INDEX 01 " << result->index01
			<< (sweep.delayedPause ? " (Q clocks and one-frame P delay)" :
				sweep.inferred ? " (relative time)" : " (direct)") << ".\n";
		if (sweep.delayedPause)
			details << "      Missing Q at LBA " << result->edge - 1 << ". P pause begins at "
				<< result->edge + 1 << " and ends at " << result->index01 + 1 << ".\n";
		if (agreed && *agreed != *result) {
			probe.splitBoundaries = true;
			details << "    Different speed requests produced different boundaries.\n";
			return {};
		}
		agreed = result;
		probe.budget.ObserveBoundary();
		if (++matches >= required) break;
		forward = !forward;
	}
	if (matches < required) {
		if (probe.original) details << "    Checking the unverified measurement across independent modes.\n";
		else details << "    Insufficient agreement (" << matches << "/" << required << " sweeps).\n";
		if (probe.Stop()) return {};
		if (!probe.valid && !probe.original) {
			Labels empty;
			agreed = FocusBoundary(probe, details, empty, agreed, required);
		} else agreed = CompareReadModes(probe, details, agreed, required);
		if (!agreed) return {};
	}
	for (const auto& [lba, pos] : probe.observed) {
		if (pos != Position::Unknown && pos != agreed->Expected(lba)) {
			details << "    Earlier Q votes disagree at LBA " << lba << ".\n";
			return {};
		}
	}
	details << (probe.crcRecovered ? "    Corrected raw Q." :
		probe.focused ? "    Focused Q confirmed." : "    Both directions agree.")
		<< " Keeping TOC INDEX 01 at LBA " << probe.start << ".\n";
	return agreed;
}

struct PregapResult {
	std::optional<QBoundary> boundary;
	bool conflicting = false;
	bool reconstructed = false;
	bool crcRecovered = false;
	bool pCorroborated = false;
	bool metadataExplained = false;
};

PregapResult RecoverPregap(ScsiDrive& drive, const DiscInfo& disc, const TrackInfo& prev,
	const TrackInfo& track, std::optional<DWORD> original, std::ostream& details,
	SubchannelWarnings& warnings, DWORD missingPosition) {
	if (g_interrupt.IsInterrupted()) return {};
	if (track.startLBA <= prev.startLBA || track.endLBA < track.startLBA ||
		prev.session != track.session || !prev.isAudio || prev.endLBA != track.startLBA - 1) {
		details << "  Track " << track.trackNumber << ": Q scan skipped: no adjacent audio track in this session.\n";
		return {};
	}
	details << "  Track " << std::setw(2) << track.trackNumber
		<< (original ? ": verifying pregap" : ": starting advanced pregap recovery")
		<< " (requesting 2x)...\n";
	PregapProbe probe(drive, disc, prev, track, original, details);
	if (!original) probe.metadata.target = missingPosition;
	drive.SetSpeed(2);
	struct RestoreSpeed {
		ScsiDrive& drive;
		~RestoreSpeed() { drive.SetSpeed(4); }
	} restore{drive};
	auto edge = probe.Find();
	if (edge && !probe.Confirm(*edge)) edge.reset();
	if (g_interrupt.IsInterrupted()) return {};
	probe.Report(details, edge);
	std::optional<QBoundary> rebuilt;
	if (!edge && !probe.contraryLBA && !probe.Stop() && probe.conflicts < 2)
		rebuilt = ReconstructPregap(probe, details);
	probe.ReportBudget(details);
	if (g_interrupt.IsInterrupted()) return {};

	bool explained = false;
	// Report cumulative failures even when a later pass found the boundary.
	LogRejectedQ(details, probe.stats);
	if (!original) {
		// Metadata can explain a missing position, never a conflicting observation.
		if (probe.metadata.Explains() && !probe.exhausted && !probe.conflicts &&
			!probe.splitBoundaries && !probe.crcRecovered && (!rebuilt || rebuilt->index01 == track.startLBA)) {
			explained = !probe.metadata.UnresolvedDamage();
			details << "    Validated " << (((*probe.metadata.packet)[0] & 15) == 2 ? "MCN" : "ISRC")
				<< " at LBA " << missingPosition << " explains the missing position.\n";
			if (!edge && probe.metadata.UnresolvedDamage()) {
				details << "    Repeated position errors near LBA " << missingPosition
					<< " remain unresolved despite valid metadata.\n";
				warnings.advancedRecovery.push_back(track.trackNumber);
			}
		} else if (!edge && !probe.splitBoundaries && probe.conflicts < 2) {
			// Even a sound reconstruction cannot validate malformed metadata.
			// A normal retry or a single stray packet is not a quality warning.
			const bool suspectMetadata = probe.metadata.metadataReads >= 2 &&
				!probe.metadata.Explains();
			if (suspectMetadata)
				details << "    Repeated metadata at LBA " << missingPosition
					<< " could not explain the missing Q position.\n";
			if (!rebuilt || suspectMetadata) warnings.advancedRecovery.push_back(track.trackNumber);
		}
	}
	// Find and Confirm have already enforced the Q voting and outlier rules.
	// P corroboration can change the display, never the accepted boundary.
	if (edge) return {.boundary = QBoundary{*edge, track.startLBA},
		.pCorroborated = probe.PauseEdge(*edge) || probe.DelayedPauseEdge(*edge), .metadataExplained = explained};
	if (rebuilt) return {rebuilt, false, !probe.crcRecovered, probe.crcRecovered, false, explained};
	// A split between complete boundary measurements deserves a warning,
	// but only repeated contrary evidence can discard a normal estimate.
	const bool contradicted = probe.contraryLBA || probe.conflicts >= 2;
	if (contradicted || probe.splitBoundaries)
		warnings.conflictingPregaps.push_back(track.trackNumber);
	const bool conflicting = original && contradicted;
	if (conflicting) {
		details << "    Rejected normal estimate of " << track.startLBA - *original << " frames";
		if (probe.contraryLBA) details << " due to repeated contrary Q at LBA " << *probe.contraryLBA;
		details << ".\n";
	}
	return {std::nullopt, conflicting};
}

// The first audio track has no preceding program clock. Verify the TOC
// transition in place, without moving INDEX 01 or discarding any leading audio.
struct FirstTrackScan : PregapReader {
	enum class Result { Inconclusive, Direct, Timing, Repaired, TocMismatch };
	using Positions = std::map<DWORD, Record>;
	const DWORD last;
	Positions seen; // contradictions only, never stitched into a passing sweep
	std::set<DWORD> formatted;
	struct Damage {
		PregapCrc::Consensus packets;
		std::set<int> speeds;
	};
	std::map<DWORD, Damage> damage;
	bool conflict = false, split = false;
	unsigned direct = 0, timed = 0;

	FirstTrackScan(ScsiDrive& d, const DiscInfo& info, std::ostream& out)
		: PregapReader(d, info, info.tracks.front(), 0, out),
		  last(std::min<DWORD>(106, track.endLBA)) {}

	// Independently verify the raw CRC, relative clock and exact positions.
	static bool CheckAnchor(ScsiDrive& drive, const TrackInfo& t, std::ostream& details) {
		const DWORD first = t.startLBA ? t.startLBA - 1 : 0;
		const DWORD count = t.startLBA - first + 1;
		ScsiDrive::PregapReadStats stats;
		const auto positions = drive.ReadPregapQBlock(first, count, Form::RawPW, stats);
		LogRejectedSlots(details, first, count, Form::RawPW, positions, true);
		LogRejectedQ(details, stats);
		if (g_interrupt.IsInterrupted()) return false;
		if (positions.size() != count) {
			details << "    Track 1 anchor lacks CRC-checked Q at the requested sectors.\n";
			return false;
		}
		for (const auto& q : positions) {
			const bool gap = q.lba < t.startLBA;
			if (!q.crcChecked || q.displacement != 0 || q.track != t.trackNumber ||
				q.index != (gap ? 0 : 1) || q.relativeFrames < 0 || q.relativeFrames > (gap ? 1 : 0)) {
				details << "    Track 1 anchor mismatch at Q LBA " << q.lba
					<< " displacement=" << q.displacement << " relative=" << q.relativeFrames << "f.\n";
				return false;
			}
		}
		return true;
	}

	bool Expected(const Record& q, DWORD origin) const {
		if (q.track != track.trackNumber || q.index != (q.lba < origin ? 0 : 1)) return false;
		if (q.lba >= origin) return q.relativeFrames == static_cast<int>(q.lba - origin);
		const int remaining = static_cast<int>(origin - q.lba);
		return q.relativeFrames == remaining || q.relativeFrames == remaining - 1;
	}

	// One countdown convention per sweep. A flat zero countdown is usable
	// only with a direct transition and a running elapsed clock.
	bool Consistent(const Positions& positions, DWORD origin, bool allowFrozen) const {
		std::optional<int> countdown;
		bool frozen = true;
		for (const auto& [lba, q] : positions) {
			if (lba >= origin) {
				if (q.track != track.trackNumber || q.index != 1) return false;
				if (lba <= origin + 8 && !Expected(q, origin)) return false;
				continue;
			}
			if (q.track != track.trackNumber || q.index != 0) return false;
			if (q.relativeFrames != 0) frozen = false;
			const int end = static_cast<int>(origin - lba) - q.relativeFrames;
			if (!countdown) countdown = end;
			else if (*countdown != end) countdown = -1;
		}
		return !countdown || *countdown == 0 || *countdown == 1 || (allowFrozen && frozen);
	}

	Result Evaluate(const Positions& positions, DWORD origin) const {
		const bool missingLeft = origin && !positions.contains(origin - 1);
		const bool missingRight = !positions.contains(origin);
		const bool infer = missingLeft || missingRight;
		if (!Consistent(positions, origin, !infer)) return Result::Inconclusive;
		// Bridge only the two boundary slots. Never infer a positive gap
		// from a lone frame, a pause bit or an elapsed clock by itself.
		const DWORD before = origin - DWORD(missingLeft);
		if (infer && before < 3) return Result::Inconclusive;
		for (DWORD i = 0; i < std::min<DWORD>(3, before); ++i)
			if (!positions.contains(before - 1 - i)) return Result::Inconclusive;
		for (DWORD i = 0; i < 3; ++i)
			if (!positions.contains(origin + DWORD(missingRight) + i)) return Result::Inconclusive;
		return infer ? Result::Timing : Result::Direct;
	}

	void Collect(Positions& pass, Form mode, const std::vector<Record>& data) {
		for (const auto& q : data) {
			if (q.lba > last || !q.crcChecked) continue;
			// Inspect all of the prefix for a displaced transition. Later
			// program subindexes are unrelated to the first boundary.
			if (q.lba > start + 8 && (q.track != track.trackNumber || q.index > 1)) continue;
			if (q.track != track.trackNumber || q.index != (q.lba < start ? 0 : 1)) {
				log << "      Contrary Q at LBA " << q.lba << " track=" << q.track
					<< " index=" << q.index << ".\n";
				conflict = true;
			}
			if (q.relativeFrames < 0) continue;
			const auto [it, added] = seen.emplace(q.lba, q);
			if (!added && (it->second.relativeFrames != q.relativeFrames ||
				it->second.track != q.track || it->second.index != q.index)) {
				log << "      Contrary positions at LBA " << q.lba << ".\n";
				conflict = split = true;
			}
			if (mode != Form::RawPW) formatted.insert(q.lba);
			pass.emplace(q.lba, q);
		}
	}

	// Each speed and format starts from scratch. Read in opposite block
	// orders, mapping Q by its own timestamp even for displaced drives.
	bool Sweep(Form mode, int speed, Positions& pass, bool fresh = false) {
		const char* name = mode == Form::RawPW ? "raw P-W" : mode == Form::QOnly ? "Q-only" : "audio+Q";
		const DWORD width = speed == 2 ? 18 : speed == 4 ? 20 : 24;
		const DWORD length = last + 1;
		std::vector<Record> data;
		for (DWORD n = 0; n < length; n += width) {
			const DWORD count = std::min(width, length - n);
			const DWORD first = speed == 4 ? length - n - count : n;
			if (!Transfer(first, count, mode, data)) return false;
			Collect(pass, mode, data);
		}
		// Only distinct checked timestamps near the boundary calibrate its
		// request slot. A distant stale packet cannot invalidate the offset.
		std::optional<int> shift;
		const auto low = pass.lower_bound(start - std::min<DWORD>(start, 8));
		const auto high = pass.upper_bound(start + 8);
		if (low != high && std::next(low) != high) {
			const int delta = low->second.displacement;
			if (std::all_of(low, high, [delta](const auto& row) {
				return row.second.displacement == delta;
			})) shift = delta;
		}
		log << "    " << (fresh ? "Fresh " : "") << name << " requested " << speed << "x calibration="
			<< (shift ? std::to_string(*shift) : "unavailable") << " frames, " << pass.size()
			<< " checked positions.\n";
		std::optional<DWORD> lastGap, firstProgram;
		for (const auto& [lba, q] : pass) {
			if (q.index == 0) lastGap = lba;
			if (q.index == 1 && !firstProgram) firstProgram = lba;
		}
		log << "      Last INDEX 00 LBA " << (lastGap ? std::to_string(*lastGap) : "missing")
			<< ", first INDEX 01 LBA " << (firstProgram ? std::to_string(*firstProgram) : "missing") << ".\n";
		if (fresh) return true;

		// Request both sides independently, even when the first one failed.
		// Rotate the packet slot across the three speeds and a single read.
		for (DWORD target = start ? start - 1 : 0; target <= start; ++target) {
			const int slot = static_cast<int>(target) + shift.value_or(0);
			if (slot < 0 || slot > static_cast<int>(last)) {
				log << "      LBA " << target << " outside calibrated read range.\n";
				continue;
			}
			const DWORD at = static_cast<DWORD>(slot);
			constexpr std::array<std::pair<DWORD, DWORD>, 4> layouts{{{0,4}, {3,3}, {8,0}, {0,0}}};
			const size_t primary = speed == 2 ? 0 : speed == 4 ? 1 : 2;
			// A failed first layout must not prevent the other three
			// from supplying an independent, CRC-repairable packet.
			bool retry = mode == Form::RawPW && shift && !pass.contains(target);
			std::set<std::pair<DWORD, DWORD>> attempted;
			for (size_t n = 0; n < layouts.size(); ++n) {
				const size_t layout = (primary + n) % layouts.size();
				if (n && !retry && !(speed == 8 && layout == 3)) break;
				const auto [before, after] = layouts[layout];
				const DWORD first = at - std::min(at, before);
				const DWORD count = std::min(last, at + after) - first + 1;
				if (!attempted.emplace(first, count).second) continue;
				stats.trace.requested = at;
				if (!Transfer(first, count, mode, data)) return false;
				TraceBoundaryPacket(log, stats.trace, first, count, mode);
				if (mode == Form::RawPW && shift && stats.trace.present && stats.trace.requested == at &&
					!PregapCrc::Matches(stats.trace.bytes) && (stats.trace.bytes[0] & 15) == 1) {
					// One working speed can supply all four layouts. Only
					// distinct layouts count, even across different speeds.
					retry = true;
					auto& candidate = damage[target];
					candidate.packets.Observe(stats.trace.bytes, first, count);
					candidate.speeds.insert(speed);
				}
				stats.trace.requested = MAXDWORD;
				Collect(pass, mode, data);
			}
		}
		for (DWORD lba = start - std::min<DWORD>(4, start); lba <= std::min(last, start + 4); ++lba) {
			const auto it = pass.find(lba);
			log << "      LBA " << lba;
			if (it == pass.end()) log << " no CRC-checked position\n";
			else log << " track=" << it->second.track << " index=" << it->second.index
				<< " relative=" << it->second.relativeFrames << "f displacement=" << it->second.displacement << '\n';
		}
		return true;
	}

	// A repair must independently fit an otherwise intact, fresh raw sweep.
	// Do not fill two holes or promote a repaired packet to a history vote.
	bool Repair() {
		for (const auto& [target, candidate] : damage) {
			const auto& raw = candidate.packets;
			if (!raw.original || Stop()) continue;
			log << "    Track 1 CRC at LBA " << target << " from " << raw.layouts.size() << " raw layouts";
			if (!raw.Ready()) {
				log << (raw.split ? ": conflicting damaged packets.\n" : ": insufficient layouts.\n");
				continue;
			}
			const auto fix = PregapCrc::UniqueRepair(*raw.original, target);
			if (!fix) { log << ": no unique single-bit repair at this LBA.\n"; continue; }
			std::ostringstream bits;
			bits << " byte[" << fix->byte << "] xor=0x" << std::hex << std::setfill('0')
				<< std::setw(2) << unsigned(fix->mask) << " corrected=";
			for (BYTE b : fix->packet) bits << std::setw(2) << unsigned(b);
			log << bits.str() << '\n';
			const Record q{target, fix->track, fix->index, 0, fix->relative, false};
			if (!Expected(q, start) || (seen.contains(target) && seen.at(target).relativeFrames != q.relativeFrames)) {
				log << "      Rejected: repaired position contradicts the TOC or direct Q.\n";
				conflict = true;
				return false;
			}
			if (fix->byte >= 10 && !formatted.contains(target)) {
				log << "      Rejected: checksum-only change lacks matching CRC-checked formatted Q.\n";
				continue;
			}
			if (target == 0) {
				log << "      Rejected: no preceding sector for a repair at LBA 0.\n";
				continue;
			}
			// Recheck neighbors at a speed that actually returned this packet.
			for (int speed : candidate.speeds) {
				if (Stop()) return false;
				Positions check;
				drive.SetSpeed(speed);
				if (!Sweep(Form::RawPW, speed, check, true) || Stop() || conflict) return false;
				if (!Consistent(seen, start, true)) {
					log << "      Rejected: fresh raw clocks contradict earlier readings.\n";
					conflict = true;
					return false;
				}
				if (check.contains(target) && check.at(target).relativeFrames != q.relativeFrames) {
					conflict = true;
					return false;
				}
				check.emplace(target, q);
				if (!check.contains(target - 1) || !check.contains(target + 1) ||
					!Consistent(check, start, false) || Evaluate(check, start) != Result::Direct) {
					log << "      Rejected: missing neighbors or inconsistent clocks.\n";
					continue;
				}
				log << "    CRC-recovered LBA " << target << ". Neighboring clocks and indexes agree.\n";
				return true;
			}
		}
		return false;
	}

	Result Run() {
		if (last < start + 2 || Stop()) return Result::Inconclusive;
		log << "  Track 1 recovery at TOC LBA " << start << ", scanning LBA 0-" << last << ".\n";
		std::map<DWORD, unsigned> alternatives;
		for (int speed : {2, 4, 8}) {
			if (Stop()) return Result::Inconclusive;
			drive.SetSpeed(speed);
			for (Form mode : {Form::RawPW, Form::QOnly, Form::AudioQ}) {
				Positions pass;
				if (!Sweep(mode, speed, pass)) return Result::Inconclusive;
				const auto result = Evaluate(pass, start);
				if (!conflict && (result == Result::Direct || result == Result::Timing))
					budget.ObserveBoundary();
				const unsigned bit = 1u << static_cast<unsigned>(mode);
				if (result == Result::Direct) direct |= bit;
				if (result == Result::Timing) timed |= bit;
				// Independently test the observed INDEX 01 clock origin. Only
				// a complete direct transition can oppose another scan.
				for (const auto& [lba, q] : pass) {
					if (lba == start || q.index != 1 || q.relativeFrames != 0) continue;
					if (Evaluate(pass, lba) == Result::Direct) alternatives[lba] |= bit;
				}
				log << "      " << (result == Result::Direct ? "Direct transition" :
					result == Result::Timing ? "Countdown and elapsed clocks agree" : "Inconclusive")
					<< " at LBA " << start << ".\n";
			}
		}
		if (Stop()) return Result::Inconclusive;
		const bool contradictory = conflict || !Consistent(seen, start, true);
		const bool reliableAlternative = contradictory && !split && alternatives.size() == 1 &&
			Consistent(seen, alternatives.begin()->first, true);
		// No previous track exists. Fingerprint two disjoint windows inside
		// track 1, away from both transitions. Never match on the TOC alone.
		std::optional<std::string> key;
		if ((reliableAlternative || direct || timed || !damage.empty()) && track.endLBA - start >= 450) {
			const DWORD step = (track.endLBA - start) / 3;
			key = AudioKey(*this, start + step, start + 2 * step);
			if (!key) log << "    No reliable Track 1 audio fingerprints for history.\n";
		}
		if (Stop()) return Result::Inconclusive;
		if (contradictory) {
			if (reliableAlternative) {
				const auto [actual, modes] = *alternatives.begin();
				log << "    Direct Track 1 observation at LBA " << actual << " contradicts the TOC.\n";
				// Fingerprints are needed only to save a vote for another scan.
				if (key) log << PregapHistory::Observation(*key, 0, actual, modes, drive.GetDriveLetter()) << '\n';
				return Result::TocMismatch;
			}
			log << "    Conflicting Track 1 Q positions or clocks. Retaining TOC.\n";
			return Result::Inconclusive;
		}
		bool corroborated = false;
		if (key) {
			const auto prior = PregapHistory::Lookup(std::filesystem::path(GetWorkingDirectory()) / L"PregapLogs",
				*key, 0, start, [&]() { return Stop(); });
			if (Stop()) return Result::Inconclusive;
			if (prior.conflict) {
				log << "    Conflicting prior Track 1 boundary. Retaining TOC.\n";
				return Result::Inconclusive;
			}
			if (direct) {
				corroborated = prior.agrees && (prior.modes & ~direct) != 0;
				if (prior.agrees) log << "    Prior Track 1 observation from " << prior.source
					<< (corroborated ? " confirms a different format.\n" : " repeats the current format.\n");
			}
		}
		if (Stop()) return Result::Inconclusive;
		auto multiple = [](unsigned modes) { return (modes & (modes - 1)) != 0; };
		Result result = Result::Inconclusive;
		if (multiple(direct) || corroborated) result = Result::Direct;
		else if (Repair()) result = Result::Repaired;
		else if (multiple(direct | timed)) result = Result::Timing;
		// A fresh CRC check may have uncovered a conflicting observation.
		if (Stop() || conflict) return Result::Inconclusive;
		if (direct && key)
			log << PregapHistory::Observation(*key, 0, start, direct, drive.GetDriveLetter()) << '\n';
		return result;
	}
};
}

// The normal long-gap scan examines the leading edge only. Sample the TOC
// anchor separately without changing the audio split or inferring a new start.
static std::optional<Track1PregapAnchor> CheckLongGapAnchor(ScsiDrive& drive, const TrackInfo& track,
    SubchannelWarnings& warnings, std::ostream& details) {
    const DWORD start = track.startLBA;
    if (g_interrupt.IsInterrupted() || start < 5 || track.endLBA < start) return {};
    ScsiDrive::PregapReadStats stats;
    const DWORD count = 6 + std::min<DWORD>(4, track.endLBA - start);
    const auto data = drive.ReadPregapQBlock(start - 5, count, Form::RawPW, stats);
    LogRejectedSlots(details, start - 5, count, Form::RawPW, data, false);
    LogRejectedQ(details, stats);
    if (g_interrupt.IsInterrupted()) return {};
    const Record* before = nullptr;
    const Record* at = nullptr;
    bool split = false;
    for (const auto& q : data) {
        if (!q.crcChecked || (q.lba != start && q.lba != start - 1)) continue;
        auto& slot = q.lba == start ? at : before;
        if (slot) split = true;
        slot = &q;
    }
    details << "    Long gap Track " << track.trackNumber << " TOC anchor " << start;
    if (split || !before || !at || before->track != track.trackNumber ||
        at->track != track.trackNumber || before->displacement != at->displacement) {
        details << " unchecked (missing or conflicting Q).\n";
        return {};
    }
    details << " Q indexes " << before->index << " -> " << at->index;
    if ((before->index >= 1 && at->index >= 1) || (!before->index && !at->index)) {
        warnings.tocQMismatch.push_back(track.trackNumber);
        details << " (TOC/Q mismatch, keeping TOC)";
    } else if (before->index != 0 || at->index != 1) {
        details << " (unchecked transition)";
    }
    details << ".\n";
    // A label-only match is not enough to authorize reads before track 1.
    // Require the exact two requested audio positions and their clocks.
    if (track.trackNumber != 1 || before->displacement || at->displacement ||
        ((before->control | at->control) & 4) || before->index != 0 || at->index != 1 ||
        before->relativeFrames < 0 || before->relativeFrames > 1 || at->relativeFrames != 0)
        return {};
    return Track1PregapAnchor{start, before->relativeFrames};
}

// Diagnose unresolved regions without treating readable audio as proof of
// either a zero gap or a healthy disc.
static double ProbePregapAudioReadable(ScsiDrive& drive, DWORD windowStart, DWORD windowEnd) {
	if (windowEnd <= windowStart) return 1.0;       // nothing to sample
	if (InterruptHandler::Instance().IsInterrupted()) return 1.0;  // cancelling — don't probe
	constexpr int SAMPLES = 8;
	DWORD span = windowEnd - windowStart;           // 1..450 in practice (no overflow below)
	BYTE buf[AUDIO_SECTOR_SIZE];
	int attempted = 0, ok = 0;
	for (int k = 0; k < SAMPLES && !g_interrupt.IsInterrupted(); k++) {
		// Spread evenly across the whole window, inclusive of the boundary-
		// adjacent sector (windowEnd-1). A pregap — and the failing subchannel
		// reads — sit right before the track boundary, so that end must be
		// represented; sampling only from windowStart would miss boundary damage.
        DWORD lba = windowStart;
        if constexpr (SAMPLES > 1)
            lba = windowStart + (span - 1) * static_cast<DWORD>(k) / (SAMPLES - 1);
		attempted++;
		if (drive.ReadSectorAudioOnly(lba, buf)) ok++;
	}
	return attempted ? static_cast<double>(ok) / attempted : 1.0;
}

// Write each result as one complete row. Keep troubleshooting detail out
// of the live display without losing it from the standard and secure logs.
static std::string_view PregapLabel(PregapStatus status) {
	switch (status) {
	case PregapStatus::Verified: return "verified";
	case PregapStatus::NoGap: return "confirmed no pregap";
	case PregapStatus::TocOnly: return "TOC only";
	case PregapStatus::QConfirmed: return "Q-confirmed";
	case PregapStatus::Recovered: return "recovered";
	case PregapStatus::Reconstructed: return "reconstructed";
	case PregapStatus::CrcRecovered: return "CRC-recovered";
	case PregapStatus::Unverified: return "unverified";
	case PregapStatus::Conflicting: return "conflicting";
	case PregapStatus::Unknown: return "unknown";
	case PregapStatus::Overlap: return "overlaps previous start";
	default: return {};
	}
}

static void PrintPregapRow(std::ostream& details, TrackInfo& track, std::optional<DWORD> frames,
	PregapStatus status, std::string_view note = {}) {
	track.pregapStatus = status;
	const auto label = PregapLabel(status);
	std::ostringstream row;
	row << "  Track " << std::setw(2) << track.trackNumber << ": ";
	if (frames) {
		row << *frames / 75 << ":" << std::setfill('0') << std::setw(2) << *frames % 75
			<< std::setfill(' ') << " (" << std::setw(3) << *frames << " frames)";
	} else {
		row << std::left << std::setw(17) << "--:--";
	}
	if (!label.empty() || !note.empty()) row << " [" << label << note << "]";
	row << '\n';
	std::cout << row.str();
	details << row.str();
}

static std::string SubchannelWarningText(const SubchannelWarnings& warnings) {
	std::ostringstream text;
	auto group = [&](const char* label, const std::vector<int>& tracks) {
		if (tracks.empty()) return;
		text << " | " << label << ": ";
		if (tracks.size() > 8) {
			text << tracks.size() << " tracks";
			return;
		}
		for (size_t i = 0; i < tracks.size(); ++i) {
			if (i) text << ',';
			text << tracks[i];
		}
	};
	group("Unresolved Q readings", warnings.advancedRecovery);
	group("CRC repair", warnings.crcRepair);
	group("TOC/Q mismatch", warnings.tocQMismatch);
	group("Conflicting pregaps", warnings.conflictingPregaps);
	if (text.str().empty()) return {};
	return "Subchannel anomalies" + text.str() + "\n";
}

// A prescan runs before a copy has a destination or any sector read log.
// Keep each completed scan so results from different runs can be compared.
static std::filesystem::path SavePregapLog(const DiscInfo& disc, wchar_t driveLetter,
	const std::string& summary) {
	namespace fs = std::filesystem;
	const fs::path directory = fs::path(GetWorkingDirectory()) / L"PregapLogs";
	std::error_code ec;
	fs::create_directories(directory, ec);
	if (ec) return {};

	SYSTEMTIME now{};
	GetLocalTime(&now);
	char stamp[32]{};
	std::snprintf(stamp, sizeof(stamp), "%04d-%02d-%02d_%02d-%02d-%02d-%03d",
		now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
	std::ostringstream log;
	log << PregapHistory::Header << "\n# Completed (local): " << stamp << '\n';
	log << BuildInfo::Current().log;
	if (driveLetter) log << "# Drive: " << static_cast<char>(driveLetter) << ":\n";
	log << "# " << summary << "\n# TOC starts (track=LBA):";
	for (const auto& track : disc.tracks) log << ' ' << track.trackNumber << '=' << track.startLBA;
	log << " lead-out=" << disc.leadOutLBA << "\n\n# === Pregap scan ===\n"
		<< disc.pregapDiagnostics << PregapHistory::Footer << '\n';
	const auto text = log.str();
	if (text.size() > MAXDWORD) return {};

	// Exclusive creation protects earlier logs even on a clock collision.
	const std::string stem = std::string("Pregap_") + stamp;
	for (int n = 0; n < 100; ++n) {
		const auto path = directory / (stem + (n ? "_" + std::to_string(n) : "") + ".log");
		HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
			FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE) {
			if (GetLastError() == ERROR_FILE_EXISTS) continue;
			return {};
		}
		DWORD written = 0;
		const bool complete = WriteFile(file, text.data(), static_cast<DWORD>(text.size()),
			&written, nullptr) && written == text.size();
		if (!CloseHandle(file) || !complete) {
			DeleteFileW(path.c_str());
			return {};
		}
		return path;
	}
	return {};
}

bool OpticalDrive::ReadTOC(DiscInfo& disc, bool skipPregapScan) {
	disc.pregapDiagnostics.clear();
	disc.subchannelWarnings.reset();
	if (!ReadFullTOC(disc) || g_interrupt.IsInterrupted()) return false;

	if (skipPregapScan) {
		// Assign default boundaries — pregap data not needed by caller
		for (auto& t : disc.tracks) {
			t.pregapUnresolved = t.isAudio && t.trackNumber > 1;
			t.pregapLBA = t.startLBA;
			t.index01LBA = t.startLBA;
		}
		std::cout << "\nPregap scan skipped (not required for this operation).\n";
		std::cout << "\nTOC: " << disc.tracks.size() << " tracks\n";

		// Skip hidden track detection — caller only needs TOC structure,
		// not pregap/HTOA boundaries (saves ~75 sector reads at 4x)
		return true;
	}

	std::cout << "\nScanning pregaps...\n";
	std::ostringstream details;
	int recoveredCount = 0, unknownCount = 0, audioWarnings = 0;
	int unverifiedCount = 0, conflictingCount = 0, reconstructedCount = 0, qConfirmedCount = 0;
	SubchannelWarnings warnings;
	PregapStatus firstStatus = PregapStatus::NotScanned;
	bool votedFirstPregap = false;
	std::optional<Track1PregapAnchor> firstAnchor;
	ScopedDriveSpeed restoreOnFailure(m_drive, 4);
	InitialPregapScan initial(m_drive, details);

	constexpr bool USE_COARSE_PREGAP_SCAN = true;
	constexpr int MAX_CONSECUTIVE_READ_FAILS = 10;  // was 5
	constexpr int MAX_TOTAL_READ_FAILS = 25;        // was 10

	// ── Track 1 ─────────────────────────────────────────────────────────
	if (!disc.tracks.empty() && disc.tracks[0].isAudio
		&& (disc.selectedSession == 0 || disc.tracks[0].session == disc.selectedSession)) {
		DWORD track1Start = disc.tracks[0].startLBA;

		if (track1Start == 0) {
			if (disc.tocRepaired && !disc.tocLBAsRecovered) {
				disc.tracks[0].pregapLBA = 0;
				disc.tracks[0].index01LBA = track1Start;
			}
			else {
				constexpr DWORD MAX_PREGAP_SEARCH = 225;
				DWORD scanLimit = std::min(MAX_PREGAP_SEARCH, disc.tracks[0].endLBA + 1);
				DWORD index01 = track1Start;
				bool foundIndex1 = false;
				int consecutiveIndex1 = 0;
				int consecutiveFails = 0;
				int totalFails = 0;
				auto t1Clock = std::chrono::steady_clock::now();

				for (DWORD lba = 0; lba < scanLimit; lba++) {
					if (PregapShouldStop(t1Clock)) break;
					int qTrack = 0, qIndex = -1;
					bool readOk = initial.Fine(lba, scanLimit, qTrack, qIndex);
					if (!readOk) {
						foundIndex1 = false; consecutiveIndex1 = 0;
						totalFails++;
						if (++consecutiveFails >= MAX_CONSECUTIVE_READ_FAILS
							|| totalFails >= MAX_TOTAL_READ_FAILS) break;
						continue;
					}
					consecutiveFails = 0;
					if (qTrack == 1 && qIndex == 1) {
						// Missing early Q sectors must not shift the trusted TOC origin.
						if (!foundIndex1) { index01 = track1Start; foundIndex1 = true; consecutiveIndex1 = 1; }
						else { consecutiveIndex1++; }
						if (consecutiveIndex1 >= 3) break;
					}
					else {
						if (foundIndex1 && consecutiveIndex1 < 3) {
							foundIndex1 = false; consecutiveIndex1 = 0; index01 = track1Start;
						}
					}
				}

				// An incomplete Q scan must not replace a trusted TOC origin with 150.
				if (consecutiveIndex1 < 3) index01 = track1Start;

				disc.tracks[0].pregapLBA = 0;
				disc.tracks[0].index01LBA = index01;

			}
		}
		else {
			disc.tracks[0].index01LBA = track1Start;

			if (disc.tocRepaired && !disc.tocLBAsRecovered) {
				disc.tracks[0].pregapLBA = 0;
				disc.tracks[0].index01LBA = track1Start;
			}
			else {
				DWORD firstIndex0 = track1Start;
				bool foundIndex0 = false;
				int consecutiveIndex0 = 0;
				bool trackSkipped = false;
				int totalFails = 0;

				constexpr DWORD COARSE_STEP = 15;
				DWORD coarseHit = track1Start;
				bool coarseFound = false;
				DWORD scanStart = track1Start > 450 ? track1Start - 450 : 0;
				auto t1Clock = std::chrono::steady_clock::now();

				if (USE_COARSE_PREGAP_SCAN) {
					int coarseFails = 0;
					for (DWORD lba = scanStart; lba < track1Start; lba += COARSE_STEP) {
						if (PregapShouldStop(t1Clock)) { trackSkipped = true; break; }
						int qTrack = 0, qIndex = -1;
						if (initial.Coarse(lba, track1Start, qTrack, qIndex)) {
							coarseFails = 0;
							if (qTrack == 1 && qIndex == 0) {
								coarseHit = lba;
								coarseFound = true;
								break;
							}
						}
						else {
							totalFails++;
							if (++coarseFails >= MAX_CONSECUTIVE_READ_FAILS
								|| totalFails >= MAX_TOTAL_READ_FAILS) {
								trackSkipped = true;
								// Drop any stray coarse hit — fine pass is
								// gated by !trackSkipped today, but defending
								// the invariant here prevents future refactors
								// from anchoring the fine window on a stale LBA.
								coarseFound = false;
								coarseHit = track1Start;
								break;
							}
						}
					}
				}

				for (int pass = 0; pass < 2 && !trackSkipped; ++pass) {
					DWORD fineStart = coarseFound && coarseHit > COARSE_STEP ? coarseHit - COARSE_STEP : scanStart;
					DWORD fineEnd = coarseFound ? (coarseHit + COARSE_STEP < track1Start ? coarseHit + COARSE_STEP : track1Start) : track1Start;

					// Reset failure tally — coarse uses single (unvoted) reads;
					// fine requires matching block reads. A flaky single-read budget
					// shouldn't pre-disable the more reliable voted pass.
					totalFails = 0;
					int consecutiveFails = 0;
					for (DWORD lba = fineStart; lba < fineEnd; lba++) {
						if (PregapShouldStop(t1Clock)) { trackSkipped = true; break; }
						int qTrack = 0, qIndex = -1;
						bool readOk = initial.Fine(lba, fineEnd, qTrack, qIndex);
						if (!readOk) {
							if (consecutiveIndex0 < 3) { foundIndex0 = false; consecutiveIndex0 = 0; }
							totalFails++;
							if (++consecutiveFails >= MAX_CONSECUTIVE_READ_FAILS
								|| totalFails >= MAX_TOTAL_READ_FAILS) {
								trackSkipped = true;
								break;
							}
							continue;
						}
						consecutiveFails = 0;
						if (qTrack == 1 && qIndex == 0) {
							if (!foundIndex0) { firstIndex0 = lba; foundIndex0 = true; consecutiveIndex0 = 1; }
							else { consecutiveIndex0++; }
						}
						else {
							if (foundIndex0 && consecutiveIndex0 < 3) {
								foundIndex0 = false; consecutiveIndex0 = 0; firstIndex0 = track1Start;
							}
							if (foundIndex0 && consecutiveIndex0 >= 3 && qTrack == 1 && qIndex == 1) {
								break;
							}
						}
					}
					if (trackSkipped || (foundIndex0 && consecutiveIndex0 >= 3) || !coarseFound) break;
					// A rejected coarse hit must not hide a later real pregap.
					coarseFound = false;
					foundIndex0 = false;
					consecutiveIndex0 = 0;
					firstIndex0 = track1Start;
				}

				if (!trackSkipped && foundIndex0 && consecutiveIndex0 >= 3 && firstIndex0 > scanStart) {
					DWORD backLimit = (firstIndex0 > scanStart + 8) ? firstIndex0 - 8 : scanStart;
					for (DWORD lba = firstIndex0 - 1; lba >= backLimit; lba--) {
						if (PregapShouldStop(t1Clock)) { trackSkipped = true; break; }
						int qt = 0, qi = -1;
						if (!initial.At(lba, scanStart, track1Start, qt, qi) || qt != 1 || qi != 0) break;
						firstIndex0 = lba;
						if (lba == 0) break;
					}
				}

				// Track 1 has no preceding program track. The trusted TOC
				// already defines its full program-area prefix, including HTOA.
				disc.tracks[0].pregapLBA = 0;
				votedFirstPregap = !trackSkipped && foundIndex0 && consecutiveIndex0 >= 3 &&
					track1Start >= 150 && firstIndex0 <= track1Start - 150;
				if (trackSkipped && !g_interrupt.IsInterrupted())
					details << "Track 1: Q scan incomplete, preserving " << track1Start
						<< " frames before INDEX 01 from the TOC\n";
			}
		}
	}
	else if (!disc.tracks.empty() && !disc.tracks[0].isAudio
		&& (disc.selectedSession == 0 || disc.tracks[0].session == disc.selectedSession)) {
		std::cout << "  Track " << std::setw(2) << disc.tracks[0].trackNumber << ": DATA track, skipping\n";
	}

	// Track 1 has no previous program track. Check its TOC anchor and
	// last prefix frame separately, retaining all prefix audio on failure.
	if (!disc.tracks.empty() && disc.tracks.front().isAudio &&
		(!disc.tocRepaired || disc.tocLBAsRecovered) && !g_interrupt.IsInterrupted()) {
		auto& t = disc.tracks.front();
		t.probeHistory = {};
		if (!disc.selectedSession || t.session == disc.selectedSession) {
			std::optional<Track1PregapAnchor> longAnchor;
			if (t.startLBA > SHORT_GAP) {
				longAnchor = CheckLongGapAnchor(m_drive, t, warnings, details);
			}
			int matches = 0;
			for (int pass = 0; pass < 3 && matches < 2 && !g_interrupt.IsInterrupted(); ++pass) {
				auto matchesIndex = [&](DWORD lba, int expected) {
					int number = 0, index = -1;
					const bool ok = initial.At(lba, 0, t.endLBA, number, index);
					details << "    First track pass " << pass + 1 << " LBA " << lba;
					if (ok) details << " track=" << number << " index=" << index;
					else details << " Q unavailable";
					details << '\n';
					return ok && number == t.trackNumber && index == expected;
				};
				if (t.startLBA && !matchesIndex(t.startLBA - 1, 0)) continue;
				if (!g_interrupt.IsInterrupted() && matchesIndex(t.startLBA, 1)) ++matches;
			}
			const bool verified = matches == 2 && !g_interrupt.IsInterrupted() &&
				(t.startLBA > SHORT_GAP ? longAnchor.has_value() : FirstTrackScan::CheckAnchor(m_drive, t, details));
			// The protection scan may sample the prefix only after both
			// the earlier INDEX 00 run and the final transition are confirmed.
			if (verified && votedFirstPregap) firstAnchor = longAnchor;
			firstStatus = verified ? PregapStatus::Verified : PregapStatus::TocOnly;
			details << "First track Q verification: " << matches << " matching passes.\n";
			if (!verified && t.startLBA <= SHORT_GAP && t.trackNumber == 1 && !g_interrupt.IsInterrupted()) {
				t.probeHistory.advanced = true;
				FirstTrackScan scan(m_drive, disc, details);
				const auto result = scan.Run();
				scan.ReportBudget(details);
				m_drive.SetSpeed(4);
				const auto& stats = scan.stats;
				details << "    Track 1 recovery: " << scan.commands << " commands, " << scan.valid
					<< " positions, I/O=" << stats.failed << ", short reads=" << stats.shortReads
					<< ", CRC=" << stats.badCrc << ", non-position=" << stats.nonPosition
					<< ", invalid=" << stats.invalid << ", displaced >4=" << stats.stale << ".\n";
				switch (result) {
				case FirstTrackScan::Result::Direct: firstStatus = PregapStatus::QConfirmed; ++qConfirmedCount; break;
				case FirstTrackScan::Result::Timing: firstStatus = PregapStatus::Reconstructed; ++reconstructedCount; break;
				case FirstTrackScan::Result::TocMismatch:
					warnings.tocQMismatch.push_back(t.trackNumber);
					details << "    Retaining TOC start at LBA " << t.startLBA << ".\n";
					break;
				case FirstTrackScan::Result::Repaired:
					firstStatus = PregapStatus::CrcRecovered;
					warnings.crcRepair.push_back(t.trackNumber);
					break;
				default:
					details << "    Retaining TOC start at LBA " << t.startLBA << " ("
						<< (scan.exhausted ? scan.reason : "insufficient independent evidence") << ").\n";
					break;
				}
			}
		}
	}
	if (!disc.tracks.empty() && !g_interrupt.IsInterrupted()) {
		auto& t = disc.tracks.front();
		if (t.isAudio && (!disc.selectedSession || t.session == disc.selectedSession)) {
			initial.Report(t.trackNumber);
			PrintPregapRow(details, t, t.index01LBA - t.pregapLBA, firstStatus,
				firstStatus == PregapStatus::NotScanned ? "default" : "");
		}
	}

	// ── Tracks 2+ ───────────────────────────────────────────────────────
	for (size_t i = 1; i < disc.tracks.size(); i++) {
		// Stop scanning the remaining tracks if cancellation was requested
		// (Cancel button or window close). The previous CheckInterrupt() call
		// discarded its result, so the flag was effectively ignored here.
		if (g_interrupt.IsInterrupted()) break;
		if (disc.selectedSession > 0 && disc.tracks[i].session != disc.selectedSession) continue;
		if (!disc.tracks[i].isAudio) {
			std::cout << "  Track " << std::setw(2) << disc.tracks[i].trackNumber << ": DATA track, skipping\n";
			continue;
		}
		if (disc.tocRepaired && !disc.tocLBAsRecovered) {
			disc.tracks[i].pregapUnresolved = true;
			disc.tracks[i].pregapLBA = disc.tracks[i].startLBA;
			std::cout << "  Track " << std::setw(2) << disc.tracks[i].trackNumber << ": pregap scan skipped (corrupt TOC)\n";
			continue;
		}

		DWORD trackStart = disc.tracks[i].startLBA;
		int targetTrack = disc.tracks[i].trackNumber;
		DWORD pregapStart = trackStart;
		const DWORD scanFloor = std::min(trackStart, disc.tracks[i - 1].startLBA);
		DWORD scanStart = std::max(scanFloor, trackStart > PREGAP_WINDOW ? trackStart - PREGAP_WINDOW : 0);
		DWORD firstIndex0 = trackStart;
		bool foundAny = false;
		bool shortGapConfirmed = false;
		DWORD missingPosition = MAXDWORD;
		bool previousAtLastFrame = false;
		bool fineBoundaryConfirmed = false;
		int consecutiveIndex0 = 0;
		bool trackSkipped = false;
		int totalFails = 0;
		auto trackClock = std::chrono::steady_clock::now();

		constexpr DWORD COARSE_STEP = 15;
		DWORD coarseHit = trackStart;
		bool coarseFound = false;

		// ── Phase 1: coarse scan ────────────────────────────────────────
		while (USE_COARSE_PREGAP_SCAN && !trackSkipped) {
			int coarseFails = 0;
			bool sawEarlierProgram = false;
			for (DWORD lba = scanStart; lba < trackStart; lba += COARSE_STEP) {
				if (PregapShouldStop(trackClock)) { trackSkipped = true; break; }
				int qTrack = 0, qIndex = -1;
				if (initial.Coarse(lba, trackStart, qTrack, qIndex)) {
					coarseFails = 0;
					if (qTrack == disc.tracks[i - 1].trackNumber && qIndex >= 1) sawEarlierProgram = true;
					if (qTrack == targetTrack && qIndex == 0) {
						coarseHit = lba;
						coarseFound = true;
						break;
					}
				}
				else {
					totalFails++;
					if (++coarseFails >= MAX_CONSECUTIVE_READ_FAILS
						|| totalFails >= MAX_TOTAL_READ_FAILS) {
						trackSkipped = true;
						// Drop any stray coarse hit (see note in Track 1 block).
						coarseFound = false;
						coarseHit = trackStart;
						break;
					}
				}
			}
			if (!trackSkipped && coarseFound && !sawEarlierProgram && scanStart > scanFloor) {
				// The gap may begin before this window; keep the same coarse step.
				scanStart -= std::min<DWORD>(450, scanStart - scanFloor);
				coarseFound = false;
				continue;
			}
			break;
		}

		// ── Phase 2: fine scan (skipped if coarse already failed) ───────
		for (int pass = 0; pass < 2 && !trackSkipped; ++pass) {
			DWORD fineStart, fineEnd;
			if (coarseFound) {
				fineStart = std::max(scanFloor, coarseHit > COARSE_STEP ? coarseHit - COARSE_STEP : scanStart);
				fineEnd = coarseHit + COARSE_STEP < trackStart ? coarseHit + COARSE_STEP : trackStart;
			}
			else {
				fineStart = scanStart;
				fineEnd = trackStart;
			}

			// Reset failure tally — see Track 1 note above.
			previousAtLastFrame = false;
			missingPosition = MAXDWORD;
			fineBoundaryConfirmed = false;
			bool previousProgram = false;
			totalFails = 0;
			int consecutiveFails = 0;
			for (DWORD lba = fineStart; lba < fineEnd; lba++) {
				if (PregapShouldStop(trackClock)) { trackSkipped = true; break; }
				int qTrack = 0, qIndex = -1;
				bool readOk = initial.Fine(lba, fineEnd, qTrack, qIndex);
				if (!readOk) {
					if (lba == trackStart - 1) missingPosition = lba;
					previousProgram = false;
					if (consecutiveIndex0 < 3) { foundAny = false; consecutiveIndex0 = 0; }
					totalFails++;
					if (++consecutiveFails >= MAX_CONSECUTIVE_READ_FAILS
						|| totalFails >= MAX_TOTAL_READ_FAILS) {
						trackSkipped = true;
						break;
					}
					continue;
				}
				consecutiveFails = 0;
				const bool isIndex0 = qTrack == targetTrack && qIndex == 0;
				if (isIndex0 && !foundAny) fineBoundaryConfirmed = previousProgram;
				previousProgram = qTrack == disc.tracks[i - 1].trackNumber && qIndex >= 1;
				if (lba == trackStart - 1) previousAtLastFrame = previousProgram;

				if (isIndex0) {
					if (!foundAny) { firstIndex0 = lba; foundAny = true; consecutiveIndex0 = 1; }
					else { consecutiveIndex0++; }
				}
				else {
					if (previousProgram && consecutiveIndex0 >= 3) { trackSkipped = true; break; }
					if (foundAny && consecutiveIndex0 < 3) {
						foundAny = false; consecutiveIndex0 = 0; firstIndex0 = trackStart;
					}
					if (foundAny && consecutiveIndex0 >= 3 && qTrack == targetTrack && qIndex == 1) {
						break;
					}
				}
			}
			shortGapConfirmed = !trackSkipped && ConfirmShortPregap(initial, scanFloor, firstIndex0,
				consecutiveIndex0, trackStart, targetTrack, disc.tracks[i - 1].trackNumber, trackClock, missingPosition);
			if (trackSkipped || (foundAny && consecutiveIndex0 >= 3) || shortGapConfirmed || !coarseFound) break;
			// A rejected coarse hit must not hide a later real pregap.
			coarseFound = false;
			foundAny = false;
			consecutiveIndex0 = 0;
			firstIndex0 = trackStart;
		}

		// ── Backward refinement ─────────────────────────────────────────
		if (!trackSkipped && foundAny && consecutiveIndex0 >= 3 && firstIndex0 > scanStart) {
			DWORD backLimit = (firstIndex0 > scanStart + 8) ? firstIndex0 - 8 : scanStart;
			for (DWORD lba = firstIndex0 - 1; lba >= backLimit; lba--) {
				// A failed repeat cannot erase a voted previous-track frame
				// directly followed by three or more INDEX 00 frames. A
				// conflicting repeat, however, needs independent recovery.
				if (PregapShouldStop(trackClock)) { trackSkipped = !fineBoundaryConfirmed; break; }
				int qt = 0, qi = -1;
				if (!initial.At(lba, scanFloor, trackStart, qt, qi)) { trackSkipped = !fineBoundaryConfirmed; break; }
				if (fineBoundaryConfirmed && (qt != disc.tracks[i - 1].trackNumber || qi < 1)) {
					trackSkipped = true;
					break;
				}
				if (qt == targetTrack && qi == 0) {
					firstIndex0 = lba;
				}
				else {
					break;
				}
				if (lba == 0) break;
			}
		}

		if (g_interrupt.IsInterrupted()) break;
		initial.Report(targetTrack);
		const bool normalGap = (foundAny && consecutiveIndex0 >= 3) || shortGapConfirmed;
		// A clean previous-track reading right up to INDEX 01 establishes
		// zero. A failed final read or unconfirmed short gap does not.
		const bool needsRecovery = trackSkipped || (!normalGap && !previousAtLastFrame);
		const DWORD original = normalGap ? firstIndex0 : trackStart;
		const auto& prior = disc.tracks[i - 1];
		const bool verify = !needsRecovery &&
			prior.isAudio && prior.session == disc.tracks[i].session && trackStart > prior.startLBA &&
			prior.endLBA == trackStart - 1;
		bool pCorroborated = false;
		bool normalOnly = false;
		bool reconstructed = false;
		bool qConfirmed = false;
		bool crcRecovered = false;
		auto& history = disc.tracks[i].probeHistory;
		history = {};
		if (needsRecovery || verify) {
			details << "  Track " << std::setw(2) << targetTrack << " normal scan at LBA " << trackStart;
			if (verify) details << " measured " << trackStart - original << " frames";
			else if (trackSkipped) details << " incomplete";
			else details << " could not establish a boundary or a zero gap";
			details << ".\n";
			const auto result = RecoverPregap(m_drive, disc, prior, disc.tracks[i],
				verify ? std::optional<DWORD>(original) : std::nullopt, details, warnings,
				trackSkipped ? MAXDWORD : missingPosition);
			if (g_interrupt.IsInterrupted()) break;
			history.advanced = needsRecovery;
			history.metadataExplained = result.metadataExplained;
			history.pSupported = result.pCorroborated;
			if (verify) history.initialEdge = original;
			// Keep the TOC mismatch diagnostic when long-gap verification
			// cannot establish both boundaries.
			if (verify && trackStart - original > SHORT_GAP && !result.boundary) {
				CheckLongGapAnchor(m_drive, disc.tracks[i], warnings, details);
				if (g_interrupt.IsInterrupted()) break;
			}
			if (result.boundary) {
				const auto& q = *result.boundary;
				// Q may place both indexes after the TOC. Keep those sectors
				// in this track's continuous image and preserve the TOC split.
				pregapStart = std::min(q.edge, trackStart);
				disc.tracks[i].qIndexes = QTrackIndexes{q.edge, q.index01};
				pCorroborated = result.pCorroborated;
				reconstructed = result.reconstructed;
				crcRecovered = result.crcRecovered;
				qConfirmed = reconstructed && (verify || (q.edge >= trackStart && q.index01 > q.edge));
				if (q.index01 != trackStart) {
					warnings.tocQMismatch.push_back(targetTrack);
					details << "    Q INDEX 00 LBA " << q.edge << ", Q INDEX 01 LBA " << q.index01
						<< " (" << q.index01 - q.edge << " frames). TOC start remains " << trackStart << ".\n";
				}
				if (verify && original != pregapStart)
					details << "    Corrected initial estimate from " << trackStart - original
						<< " to " << trackStart - pregapStart << " frames.\n";
			}
			else if (verify && !result.conflicting) {
				// Only a completed normal scan can supply a fallback. This
				// includes a voted previous-track frame at INDEX 01 minus one.
				normalOnly = true;
				pregapStart = original;
				++unverifiedCount;
				details << "    Verification inconclusive. Retaining normal measurement of "
					<< trackStart - original << " frames.\n";
			}
			else {
				const double audioOk = ProbePregapAudioReadable(m_drive, scanStart, trackStart);
				if (g_interrupt.IsInterrupted()) break;
				if (result.conflicting) ++conflictingCount;
				else ++unknownCount;
				disc.tracks[i].pregapUnresolved = true;
				const auto status = result.conflicting ? PregapStatus::Conflicting : PregapStatus::Unknown;
				std::string_view note;
				if (audioOk < 0.999) {
					++audioWarnings;
					note = audioOk > 0.0 ? ", audio read errors" : ", sampled audio unreadable";
				}
				PrintPregapRow(details, disc.tracks[i], std::nullopt, status, note);
				details << "    Sampled audio readable: " << audioOk * 100
					<< "%. Keeping TOC start without INDEX 00.\n";
				continue; // ReadFullTOC left the preceding track intact.
			}
		}
		else if (normalGap) {
			pregapStart = firstIndex0;
		}
		if (pregapStart <= disc.tracks[i-1].startLBA) {
			disc.tracks[i].qIndexes.reset();
			disc.tracks[i].pregapUnresolved = true;
			++conflictingCount;
			PrintPregapRow(details, disc.tracks[i], std::nullopt, PregapStatus::Overlap);
			continue;
		}
		disc.tracks[i].pregapLBA = pregapStart;

		auto& prev = disc.tracks[i - 1];
		if (pregapStart > 0 && pregapStart - 1 < prev.endLBA) prev.endLBA = pregapStart - 1;

		const auto& indexes = disc.tracks[i].qIndexes;
		const DWORD frames = (qConfirmed || crcRecovered) ?
			indexes->index01LBA - indexes->index00LBA : trackStart - pregapStart;
		if (crcRecovered) warnings.crcRepair.push_back(targetTrack);
		else if (qConfirmed) ++qConfirmedCount;
		else if (reconstructed) ++reconstructedCount;
		auto status = PregapStatus::NotScanned;
		if (normalOnly) status = PregapStatus::Unverified;
		else if (crcRecovered) status = PregapStatus::CrcRecovered;
		else if (qConfirmed) status = PregapStatus::QConfirmed;
		else if (reconstructed) status = PregapStatus::Reconstructed;
		else if ((verify && (frames || original != pregapStart)) || pCorroborated) status = PregapStatus::Verified;
		else if ((verify || needsRecovery) && !frames) status = PregapStatus::NoGap;
		else if (needsRecovery) {
			status = PregapStatus::Recovered;
			++recoveredCount;
		}
		PrintPregapRow(details, disc.tracks[i], frames, status);
	}

	m_drive.SetSpeed(0);
	restoreOnFailure.Dismiss();
	if (!g_interrupt.IsInterrupted()) {
		std::ostringstream summary;
		summary << "TOC: " << disc.tracks.size() << " tracks";
		if (recoveredCount) summary << " | " << recoveredCount << " recovered";
		if (reconstructedCount) summary << " | " << reconstructedCount << " reconstructed";
		if (qConfirmedCount) summary << " | " << qConfirmedCount << " Q-confirmed";
		if (!warnings.crcRepair.empty()) summary << " | " << warnings.crcRepair.size() << " CRC-recovered";
		if (unverifiedCount) summary << " | " << unverifiedCount << " unverified";
		if (conflictingCount) summary << " | " << conflictingCount << " conflicting";
		if (unknownCount) summary << " | " << unknownCount << " unknown";
		if ((unknownCount || conflictingCount) && !audioWarnings) summary << " (sampled audio OK)";
		std::cout << '\n' << summary.str() << std::endl;
		const bool saveLog = !details.view().empty() && (!disc.tocRepaired || disc.tocLBAsRecovered);
		if (saveLog) {
			disc.subchannelWarnings = std::move(warnings);
			const auto notice = SubchannelWarningText(*disc.subchannelWarnings);
			if (!notice.empty()) {
				Console::Warning(notice.c_str());
				details << "[WARN] " << notice;
			}

			const auto advice = DiscAdvice::Pregap({
				.audioErrors = audioWarnings > 0,
				.unresolved = unknownCount || conflictingCount,
				.unverified = unverifiedCount > 0,
				.subchannelWarning = !notice.empty(),
				.tocOnly = firstStatus == PregapStatus::TocOnly
			});
			disc.pregapAdvice = advice;
			if (!DiscAdvice::ConsoleSummary::Active()) advice.Print(std::cout, "  ");
			advice.Print(details, "  ");
			const auto layout = PlayerCompatibility::Inspect(disc);
			if (!layout.checkTracks.empty()) {
				details << "Test these starts on a regular CD player, including recovered starts.\n";
				layout.starts.Print(details, "  ");
			}
		}
		disc.pregapDiagnostics = PregapHistory::GroupObservations(details.view());
		if (saveLog) {
			const auto path = SavePregapLog(disc, m_drive.GetDriveLetter(), summary.str());
			if (path.empty()) std::cout << "Warning: Could not save the pregap log.\n";
			else std::wcout << L"Pregap log: " << path.native() << std::endl;
		}
	}

	// Skip hidden-track detection (another ~150 audio reads) if cancellation was
	// requested during the pregap scan, so the worker can exit promptly.
	if (!g_interrupt.IsInterrupted() && (!disc.tocRepaired || disc.tocLBAsRecovered)) {
		DetectHiddenTrack(disc);
	}

	if (g_interrupt.IsInterrupted()) return false;
	disc.track1PregapAnchor = firstAnchor;
	return true;
}

bool OpticalDrive::ReadFullTOC(DiscInfo& disc) {
	disc.pregapAdvice.reset();
	disc.confirmedReadRisk = disc.confirmedBurnLayoutMismatch = false;
	disc.earlierStarts = {};
	// Preserve caller options but invalidate every old layout before I/O.
	disc.tracks.clear();
	disc.rawTocEntries.clear();
	disc.sessionCount = 1;
	disc.tocRepaired = disc.tocLBAsRecovered = disc.tocSignCorrected = false;
	disc.leadOutLBA = disc.audioLeadOutLBA = disc.rawLeadOutLBA = 0;
	disc.track1PregapAnchor.reset();
	disc.hasHiddenTrack = false;
	disc.mediaIdentity.reset();
	disc.pregapDiagnostics.clear();
	disc.subchannelWarnings.reset();
	auto readToc = [&](BYTE* cdb, std::vector<BYTE>& buf) {
		DWORD got = 0;
		if (g_interrupt.IsInterrupted() ||
			!m_drive.SendSCSIWithSense(cdb, 10, buf.data(), static_cast<DWORD>(buf.size()),
				nullptr, nullptr, nullptr, true, 60, &got) ||
			got < 4 || got > buf.size() || g_interrupt.IsInterrupted()) return false;
		const DWORD bytes = 2u + ((buf[0] << 8) | buf[1]);
		return bytes >= 4 && bytes <= got;
	};
	BYTE sessionCdb[10] = { 0x43, 0x00, 1, 0, 0, 0, 0, 0, 12, 0 };
	std::vector<BYTE> sessionBuf(12);
	if (readToc(sessionCdb, sessionBuf) && sessionBuf[0] == 0 && sessionBuf[1] == 10) {
		if (sessionBuf[2] && sessionBuf[3] >= sessionBuf[2] && sessionBuf[3] <= 99) {
			disc.sessionCount = sessionBuf[3] - sessionBuf[2] + 1;
		}
	}

	BYTE tocCdb[10] = { 0x43, 0x00, 0, 0, 0, 0, 0, 0x03, 0x24, 0 };
	std::vector<BYTE> tocBuf(804);
	if (!readToc(tocCdb, tocBuf)) {
		if (!g_interrupt.IsInterrupted()) Console::Error("Could not read a complete disc TOC.\n");
		return false;
	}

	int tocLen = (tocBuf[0] << 8) | tocBuf[1];

	int firstTrack = tocBuf[2];
	int lastTrack = tocBuf[3];
	int n = lastTrack - firstTrack + 1;
	if (firstTrack < 1 || lastTrack > 99 || n <= 0 || tocLen != 2 + 8 * (n + 1)) {
		Console::Error("Invalid TOC length or track count.\n");
		return false;
	}
	for (int i = 0; i <= n; ++i) {
		const auto* entry = tocBuf.data() + 4 + 8*i;
		if ((entry[1] >> 4) != 1 || entry[2] != (i == n ? 0xAA : firstTrack + i)) {
			Console::Error("Invalid TOC track descriptor or missing lead-out.\n");
			return false;
		}
	}

	BYTE fullTocCdb[10] = { 0x43, 0x00, 2, 0, 0, 0, 0, 0x08, 0x00, 0 };
	std::vector<BYTE> fullToc(2048);
	bool hasFullToc = readToc(fullTocCdb, fullToc) &&
		(((fullToc[0] << 8) | fullToc[1]) - 2) % 11 == 0;
	if (g_interrupt.IsInterrupted()) return false;

	// ── Dump raw TOC for offline testing ──
#ifdef _DEBUG
	{
		std::ofstream dump("toc_dump.bin", std::ios::binary);
		if (dump) {
			auto writeBlock = [&](const char* tag, const BYTE* data, uint32_t len) {
				dump.write(tag, 4);                                      // 4-byte tag
				dump.write(reinterpret_cast<const char*>(&len), 4);      // 4-byte length
				dump.write(reinterpret_cast<const char*>(data), len);    // payload
				};
			writeBlock("SESN", sessionBuf.data(), static_cast<uint32_t>(sessionBuf.size()));
			uint32_t toc0Size = std::min(static_cast<uint32_t>(tocLen + 2), 804u);
			writeBlock("TOC0", tocBuf.data(), toc0Size);
			if (hasFullToc) {
				int fullTocLen = (fullToc[0] << 8) | fullToc[1];
			 uint32_t fullTocSize = std::min(static_cast<uint32_t>(fullTocLen + 2), 2048u);
				writeBlock("TOC2", fullToc.data(), fullTocSize);
			}
			std::cout << "  (TOC dumped to toc_dump.bin)\n";
		}
	}
#endif

	std::vector<int> trackSession(100, 1);
	auto sessionOf = [&](int trackNumber) -> int {
		return trackNumber >= 1 && trackNumber <= 99 ? trackSession[trackNumber] : 1;
	};
	std::map<int, DWORD> sessionLeadOut;    // session number → lead-out LBA
	std::map<int, DWORD> fullTocTrackStart; // track number → LBA from Full TOC MSF
	if (hasFullToc) {
		int fullTocLen = (fullToc[0] << 8) | fullToc[1];
		int endOffset = (fullTocLen + 2 < 2048) ? fullTocLen + 2 : 2048;
		BYTE* p = fullToc.data() + 4;
		BYTE* end = fullToc.data() + endOffset;
		while (end - p >= 11) {
			// ADR 5 skip intervals reuse track point values. Only ADR 1 is position data.
			if ((p[1] >> 4) != 1 || !p[0] || p[0] > 99 || p[2]) { p += 11; continue; }
			disc.sessionCount = std::max(disc.sessionCount, int(p[0]));
			int session = p[0];
			int point = p[3];
			if (point >= 1 && point <= 99) {
				trackSession[point] = session;

				// Extract track start MSF (PMIN/PSEC/PFRAME) for TOC recovery.
				// Copy-protection schemes corrupt Format 0 LBAs but the raw
				// Q-subchannel data in the lead-in (Format 2) often retains
				// the real track positions.
				int pmin = p[8];
				int psec = p[9];
				int pframe = p[10];
				if (pmin < 100 && psec < 60 && pframe < 75) {
					DWORD lba = static_cast<DWORD>((pmin * 60 + psec) * 75 + pframe);
					if (lba >= 150) fullTocTrackStart[point] = lba - 150;
				}
			}

			// Point 0xA2 = lead-out start address for this session (MSF in PMIN/PSEC/PFRAME)
			if (point == 0xA2) {
				int pmin = p[8];
				int psec = p[9];
				int pframe = p[10];
				if (pmin < 100 && psec < 60 && pframe < 75) {
					const DWORD rawMsf = static_cast<DWORD>((pmin * 60 + psec) * 75 + pframe);
					if (rawMsf > 150) sessionLeadOut[session] = rawMsf - 150;
				}
			}

			p += 11;
		}
	}

	bool anySignCorrected = false;

	// Parse lead-out LBA once — reused for last track's endLBA and disc.leadOutLBA.
	BYTE* leadOut = tocBuf.data() + 4 + n * 8;
	DWORD rawLeadOut = (static_cast<DWORD>(leadOut[4]) << 24) |
		(static_cast<DWORD>(leadOut[5]) << 16) |
		(static_cast<DWORD>(leadOut[6]) << 8) |
		static_cast<DWORD>(leadOut[7]);
	disc.leadOutLBA = ParseTocLBA(leadOut + 4);
	if (disc.leadOutLBA != rawLeadOut) {
		std::cout << "  Note: Lead-out LBA " << rawLeadOut << " (signed: "
			<< static_cast<int32_t>(rawLeadOut)
			<< ") - firmware sign bug corrected to "
			<< disc.leadOutLBA << ".\n";
		anySignCorrected = true;
	}

	for (int i = 0; i < n; i++) {
		BYTE* td = tocBuf.data() + 4 + i * 8;
		TrackInfo t = {};
		t.trackNumber = td[2];
		t.isAudio = (td[1] & 0x04) == 0;
		t.mode = t.isAudio ? 0 : 1;
		t.hasPreemphasis = (td[1] & 0x01) != 0;
		t.session = sessionOf(t.trackNumber);

		DWORD rawStart = (static_cast<DWORD>(td[4]) << 24) |
			(static_cast<DWORD>(td[5]) << 16) |
			(static_cast<DWORD>(td[6]) << 8) |
			static_cast<DWORD>(td[7]);
		t.startLBA = ParseTocLBA(td + 4);
		if (t.startLBA != rawStart) {
			std::cout << "  Note: Track " << t.trackNumber
				<< " LBA " << rawStart << " (signed: "
				<< static_cast<int32_t>(rawStart)
				<< ") - firmware sign bug corrected to "
				<< t.startLBA << ".\n";
			anySignCorrected = true;
		}

		if (i < n - 1) {
			BYTE* nextTd = tocBuf.data() + 4 + (i + 1) * 8;
			DWORD nextLBA = ParseTocLBA(nextTd + 4);
			t.endLBA = nextLBA > 0 ? nextLBA - 1 : 0;

			// If next track is in a different session, cap endLBA at this
			// session's lead-out to avoid scanning the inter-session gap.
			int nextSession = sessionOf(tocBuf[4 + (i + 1) * 8 + 2]);
			if (nextSession != t.session) {
				auto it = sessionLeadOut.find(t.session);
				if (it != sessionLeadOut.end() && it->second - 1 < t.endLBA) {
					t.endLBA = it->second - 1;
				}
			}
		}
		else {
			t.endLBA = disc.leadOutLBA > 0 ? disc.leadOutLBA - 1 : 0;
		}
		disc.tracks.push_back(t);
	}

	// For enhanced/multisession CDs, store the session-1 lead-out separately.
	// AccurateRip checksum slicing stops here; its disc IDs still use the
	// overall TOC lead-out (which points past the data session).
	auto it = sessionLeadOut.find(1);
	if (it != sessionLeadOut.end() && disc.sessionCount > 1) {
		disc.audioLeadOutLBA = it->second;
	}
	else {
		disc.audioLeadOutLBA = disc.leadOutLBA;
	}

	// ── TOC sanity check ──
	// A CD holds at most ~360,000 sectors (80 min).  Even extreme overburn
	// never exceeds ~450,000.  Any LBA beyond that is corrupt data from the
	// drive — clamp it so the disc remains usable rather than rejecting it.
	constexpr DWORD MAX_VALID_CD_LBA = 450000;
	bool tocRepaired = false;

	// Snapshot raw LBAs before clamping so the protection checker can
	// evaluate the original TOC, not the sanitised version.
	disc.rawTocEntries.clear();
	for (const auto& t : disc.tracks) {
		RawTocEntry raw;
		raw.trackNumber = t.trackNumber;
		raw.originalStartLBA = t.startLBA;
		raw.originalEndLBA = t.endLBA;
		disc.rawTocEntries.push_back(raw);
	}
	disc.rawLeadOutLBA = disc.leadOutLBA;

	for (auto& t : disc.tracks) {
		if (t.startLBA > MAX_VALID_CD_LBA) {
			std::cerr << "  WARNING: Track " << t.trackNumber
				<< " startLBA " << t.startLBA
				<< " beyond CD capacity - clamping to " << MAX_VALID_CD_LBA << ".\n";
			t.startLBA = MAX_VALID_CD_LBA;
			tocRepaired = true;
		}
		if (t.endLBA > MAX_VALID_CD_LBA) {
			std::cerr << "  WARNING: Track " << t.trackNumber
				<< " endLBA " << t.endLBA
				<< " beyond CD capacity - clamping to " << MAX_VALID_CD_LBA << ".\n";
			t.endLBA = MAX_VALID_CD_LBA;
			tocRepaired = true;
		}
	}
	if (disc.leadOutLBA > MAX_VALID_CD_LBA) {
		std::cerr << "  WARNING: Lead-out LBA " << disc.leadOutLBA
			<< " beyond CD capacity - clamping to " << MAX_VALID_CD_LBA << ".\n";
		disc.leadOutLBA = MAX_VALID_CD_LBA;
		tocRepaired = true;
	}
	if (disc.audioLeadOutLBA > MAX_VALID_CD_LBA) {
		disc.audioLeadOutLBA = MAX_VALID_CD_LBA;
	}
	if (tocRepaired) {
		// Keep the original snapshot for diagnostics. Validate extents after recovery.
		disc.tocRepaired = true;
		Console::SetColor(Console::Color::Yellow);
		std::cerr << "  TOC contained out-of-range LBAs (corrupt drive response). "
			<< "Values clamped - verify results.\n";
		Console::Reset();
	}

	// ── TOC recovery from Full TOC (Format 2) ──────────────────────────
	// Copy-protection schemes (Cactus Data Shield, Key2Audio, etc.) inject
	// bogus LBA values into the Format 0 TOC response.  The disc still
	// plays because CD players use the raw Q-subchannel TOC in the lead-in,
	// which is physically pressed and harder to forge.  Format 2 (READ TOC
	// with format=2) returns that raw lead-in data with MSF addresses.
	// If Format 0 was corrupt but Format 2 has valid entries, recover.
	if (tocRepaired && hasFullToc && !fullTocTrackStart.empty()) {
		// Save state — revert if recovery produces an invalid layout
		auto savedTracks = disc.tracks;
		DWORD savedLeadOut = disc.leadOutLBA;
		DWORD savedAudioLeadOut = disc.audioLeadOutLBA;
		bool anyRecovered = false;

		// Replace clamped startLBAs with Full TOC MSF-derived values
		for (auto& t : disc.tracks) {
			if (t.startLBA != MAX_VALID_CD_LBA) continue; // not clamped
			auto fit = fullTocTrackStart.find(t.trackNumber);
			if (fit != fullTocTrackStart.end() && fit->second < MAX_VALID_CD_LBA) {
				Console::SetColor(Console::Color::Cyan);
				std::cout << "  TOC recovery: Track " << t.trackNumber
					<< " startLBA " << MAX_VALID_CD_LBA
					<< " -> " << fit->second << " (from Full TOC)\n";
				Console::Reset();
				t.startLBA = fit->second;
				anyRecovered = true;
			}
		}

		// Recover lead-out from Full TOC session data
		if (disc.leadOutLBA == MAX_VALID_CD_LBA && !sessionLeadOut.empty()) {
			DWORD bestLeadOut = sessionLeadOut.rbegin()->second;
			if (bestLeadOut < MAX_VALID_CD_LBA) {
				disc.leadOutLBA = bestLeadOut;
				anyRecovered = true;
			}
		}

		if (anyRecovered) {
			// Recalculate endLBAs from recovered starts
			for (size_t i = 0; i < disc.tracks.size(); i++) {
				if (i + 1 < disc.tracks.size()) {
					disc.tracks[i].endLBA = disc.tracks[i + 1].startLBA > 0
						? disc.tracks[i + 1].startLBA - 1 : 0;
					int nextSess = disc.tracks[i + 1].session;
					if (nextSess != disc.tracks[i].session) {
						auto sit = sessionLeadOut.find(disc.tracks[i].session);
						if (sit != sessionLeadOut.end() && sit->second > 0 &&
							sit->second - 1 < disc.tracks[i].endLBA)
							disc.tracks[i].endLBA = sit->second - 1;
					}
				}
				else {
					disc.tracks[i].endLBA = disc.leadOutLBA > 0 ? disc.leadOutLBA - 1 : 0;
				}
			}

			// Recalculate audioLeadOutLBA
			auto s1it = sessionLeadOut.find(1);
			if (s1it != sessionLeadOut.end() && disc.sessionCount > 1)
				disc.audioLeadOutLBA = s1it->second;
			else
				disc.audioLeadOutLBA = disc.leadOutLBA;

			// Validate: all LBAs in range, start <= end, monotonically increasing
			bool valid = true;
			for (size_t i = 0; i < disc.tracks.size(); i++) {
				if (disc.tracks[i].startLBA >= MAX_VALID_CD_LBA
					|| disc.tracks[i].endLBA >= MAX_VALID_CD_LBA
					|| disc.tracks[i].startLBA > disc.tracks[i].endLBA) {
					valid = false; break;
				}
				if (i > 0 && disc.tracks[i].startLBA <= disc.tracks[i - 1].startLBA) {
					valid = false; break;
				}
			}

			if (valid) {
				// Track positions are now trustworthy — allow pregap scanning
				// and hidden-track detection.  tocRepaired stays true for the
				// protection checker (which uses rawTocEntries to evaluate the
				// original corruption).
				disc.tocLBAsRecovered = true;
				Console::Success("  TOC LBAs recovered from Full TOC data.\n");
			}
			else {
				// Recovery produced invalid layout — revert to clamped values
				disc.tracks = savedTracks;
				disc.leadOutLBA = savedLeadOut;
				disc.audioLeadOutLBA = savedAudioLeadOut;
				Console::SetColor(Console::Color::Yellow);
				std::cerr << "  TOC recovery failed - Full TOC data also appears corrupt.\n";
				Console::Reset();
			}
		}
	}

	for (size_t i = 0; i < disc.tracks.size(); ++i) {
		const auto& t = disc.tracks[i];
		const DWORD limit = i + 1 == disc.tracks.size() ? disc.leadOutLBA : disc.tracks[i+1].startLBA;
		if ((disc.tocRepaired && !disc.tocLBAsRecovered) || t.startLBA > t.endLBA ||
			t.endLBA >= limit || (i && t.session < disc.tracks[i-1].session) ||
			(t.session == 1 && t.isAudio && t.endLBA >= disc.audioLeadOutLBA) ||
			disc.audioLeadOutLBA > disc.leadOutLBA) {
			Console::Error("Invalid or unrecovered TOC boundaries. Try a TOC-less scan.\n");
			disc.tracks.clear();
			disc.leadOutLBA = disc.audioLeadOutLBA = 0;
			return false;
		}
	}
	for (auto& t : disc.tracks) {
		t.pregapLBA = t.startLBA;  // safe default until pregap scan runs
		t.index01LBA = t.startLBA; // default: INDEX 01 matches TOC start
	}
	disc.tocSignCorrected = anySignCorrected;
	return true;
}
