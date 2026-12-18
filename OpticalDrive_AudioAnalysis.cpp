#define NOMINMAX
#include "OpticalDrive.h"
#include "InterruptHandler.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>
#include <thread>
#include <vector>

namespace {
constexpr DWORD windowSize = 20; // 267 ms of CD audio, within one READ CD transfer
constexpr int frames = AUDIO_SECTOR_SIZE / 4;
constexpr int channels = 2;
constexpr DWORD dcSpan = 5; // Check a rolling mean, advancing one sector at a time.
constexpr int clipLength = 3;
constexpr int quietReviewPercent = 90;
static_assert(dcSpan <= windowSize);

struct Window {
	DWORD first, count;
	bool continues; // Adjacent to the preceding read within this same range
};

// Keep each window inside one track and one side of INDEX 01. Apportion
// pregaps together so 20 short gaps do not automatically get 20 samples.
bool Plan(const DiscInfo& disc, std::vector<Window>& windows) {
	struct Range { DWORD first, length; bool gap; };
	std::vector<Range> ranges;
	constexpr DWORD limit = 450000;
	if (!disc.leadOutLBA || disc.leadOutLBA > limit) return false;
	DWORD next = 0, total = 0;
	for (const auto& t : disc.tracks) {
		const DWORD first = !t.isAudio ? t.startLBA : t.trackNumber == 1 ? 0 : t.pregapLBA;
		if (first < next || t.startLBA > t.endLBA || t.endLBA >= disc.leadOutLBA ||
			(t.isAudio && t.pregapLBA > t.startLBA) ||
			(t.isAudio && t.session == 1 && disc.audioLeadOutLBA && t.endLBA >= disc.audioLeadOutLBA))
			return false;
		next = t.endLBA + 1;
		if (!t.isAudio || (disc.selectedSession > 0 && t.session != disc.selectedSession)) continue;
		// Recovery preserves the TOC split even when Q confirms later
		// markers. Keep any prefix, INDEX 00 and program in distinct ranges.
		DWORD edge = first;
		DWORD program = std::max(t.startLBA, t.index01LBA);
		if (t.qIndexes) {
			edge = t.qIndexes->index00LBA;
			program = t.qIndexes->index01LBA;
		}
		if (edge < first || edge > program || program >= next) return false;
		if (edge > first) ranges.push_back({first, edge - first, true});
		if (program > edge) ranges.push_back({edge, program - edge, true});
		ranges.push_back({program, next - program, false});
		total += next - first;
	}
	if (!total) return true;

	// Aim for 100 windows on a full disc. A short program always gets
	// at least one window, even if it is smaller than the usual spacing.
	const DWORD budget = std::clamp<DWORD>(total / (10 * windowSize), 5, 100);
	DWORD programs = 0, gaps = 0;
	auto allocation = [&](DWORD length) { return (length * budget + total / 2) / total; };
	std::minstd_rand random(14); // reproducible positions, without a fixed phase
	for (const auto& range : ranges) {
		DWORD& used = range.gap ? gaps : programs;
		DWORD n = allocation(used + range.length) - allocation(used);
		used += range.length;
		if (!range.gap && !n) n = 1;
		n = std::min(n, std::max<DWORD>(1, range.length / windowSize));
		const DWORD count = std::min(windowSize, range.length);
		for (DWORD i = 0; i < n; ++i) {
			const DWORD begin = range.length * i / n;
			const DWORD end = range.length * (i + 1) / n;
			const DWORD offset = random() % (end - begin - count + 1);
			const DWORD at = range.first + begin + offset;
			const bool adjacent = i && windows.back().first + windows.back().count == at;
			windows.push_back({at, count, adjacent});
		}
	}
	return true;
}

using Coverage = std::array<bool, windowSize>;

struct RailRun {
	int last = 0, length = 0;

	bool Observe(int value) {
		if (value != 32767 && value != -32768) { length = 0; return false; }
		length = last == value ? length + 1 : 1;
		last = value;
		return length >= clipLength;
	}
};

struct ClipHistory {
	std::array<RailRun, channels> runs{};
	bool lastClipped = false;
};

// Fixed, non-overlapping averages can repeatedly sample the same phase of
// a low tone. Require every shifted mean to exceed the same signed limit.
bool PersistentBias(const std::array<int64_t, windowSize>& sums) {
	constexpr int64_t threshold = int64_t{1000} * frames * dcSpan;
	int64_t sum = 0;
	bool positive = true, negative = true;
	for (DWORD i = 0; i < windowSize; ++i) {
		sum += sums[i];
		if (i >= dcSpan) sum -= sums[i - dcSpan];
		if (i + 1 < dcSpan) continue;
		positive &= sum > threshold;
		negative &= sum < -threshold;
		if (!positive && !negative) return false;
	}
	return true;
}

void AnalyzeWindow(Window window, const BYTE* pcm, const Coverage& readable, ClipHistory& history,
	AudioAnalysisResult& result) {
	if (!window.continues) history = {};
	std::array<std::array<int64_t, windowSize>, channels> sums{};
	Coverage clipped{}, quiet{};
	bool crossesBoundary = false;
	bool eligible = window.count == windowSize;
	for (DWORD i = 0; i < window.count; ++i) {
		if (!readable[i]) {
			eligible = false;
			history.runs = {};
			continue;
		}
		++result.analyzedSectors;
		int peak = 0;
		std::array<int64_t, channels> squares{};
		for (int frame = 0; frame < frames; ++frame) {
			for (int ch = 0; ch < channels; ++ch) {
				int16_t sample;
				std::memcpy(&sample, pcm + i * AUDIO_SECTOR_SIZE + 4 * frame + 2 * ch, sizeof(sample));
				peak = std::max(peak, std::abs(static_cast<int>(sample)));
				squares[ch] += static_cast<int64_t>(sample) * sample;
				sums[ch][i] += sample;
				if (history.runs[ch].Observe(sample)) {
					clipped[i] = true;
					if (frame < clipLength - 1) {
						if (i) clipped[i - 1] = true;
						else crossesBoundary = true;
					}
				}
			}
		}
		// Compare squared RMS directly. No lower cutoff between silence and quiet audio.
		if (peak <= 10) ++result.silentSectors;
		else if (std::max(squares[0], squares[1]) < int64_t{1000} * 1000 * frames) {
			quiet[i] = true;
			++result.lowLevelSectors;
		}
	}

	// A run confirmed by the first two frames may also cover the last
	// sector of the previous read. Count that sector and its LBA only once.
	if (crossesBoundary && !history.lastClipped) {
		++result.clippedSectors;
		const DWORD prior = window.first - 1;
		if (result.suspiciousLBAs.empty() || result.suspiciousLBAs.back() != prior)
			result.suspiciousLBAs.push_back(prior);
	}
	history.lastClipped = clipped[window.count - 1];

	bool biased = false;
	if (eligible) {
		result.dcAnalyzedSectors += windowSize;
		biased = std::any_of(sums.begin(), sums.end(), PersistentBias);
		if (biased) result.dcOffsetSectors += windowSize;
	}
	for (DWORD i = 0; i < window.count; ++i) {
		if (clipped[i]) ++result.clippedSectors;
		if (biased || quiet[i] || clipped[i]) result.suspiciousLBAs.push_back(window.first + i);
	}
}

// ReadCdAudio can preserve a successful all-zero primary buffer when its
// verification command failed. This diagnostic cannot establish silence then.
// An unsupported primary followed by a working alternate is usable.
bool Unverified(const C2ReadTrace& trace) {
	return trace.attempts > 0 && trace.lastSuccess >= 0 && trace.lastSuccess != trace.attempts - 1;
}

// Rejection of an optional opcode or field is drive negotiation. Retain
// real read faults even when another command later supplies the audio.
bool HadReadFault(const C2ReadTrace& trace) {
	for (int i = 0; i < trace.attempts; ++i) {
		const auto& cmd = trace.commands[i];
		if (cmd.ok) continue;
		if (cmd.key == 5 && (cmd.asc == 0x20 || cmd.asc == 0x24) && !cmd.ascq) continue;
		return true;
	}
	return false;
}

std::string SpeedText(WORD kb) {
	if (!kb) return "unavailable";
	std::ostringstream out;
	out << std::fixed << std::setprecision(kb % CD_SPEED_1X ? 1 : 0)
		<< static_cast<double>(kb) / CD_SPEED_1X << "x";
	return out.str();
}

std::string SectorCount(int count) {
	std::string text = std::to_string(count);
	for (int i = static_cast<int>(text.size()) - 3; i > 0; i -= 3) text.insert(i, ",");
	return text;
}

void Report(const AudioAnalysisResult& r, int requested, bool accepted, WORD initial, WORD finalSpeed) {
	const int readable = r.analyzedSectors;
	const int quiet = r.silentSectors + r.lowLevelSectors;
	const bool mostlyQuiet = readable && quiet * 100 >= readable * quietReviewPercent;
	const bool review = r.clippedSectors || r.dcOffsetSectors || mostlyQuiet || r.recoveredWindows;
	const bool limited = r.dcAnalyzedSectors < readable;
	const char* assessment = !r.complete ? "INCOMPLETE" : review ? "REVIEW" : limited ? "LIMITED" : "NORMAL";

	std::ostringstream out;
	const std::string rule(48, '=');
	out << "\n              AUDIO CONTENT ANALYSIS\n" << rule << "\n"
		<< "  Overall assessment: " << assessment << "\n\n";
	auto row = [&](const char* label, const char* status) {
		out << "  " << std::left << std::setw(26) << label << status << "\n";
	};
	auto finding = [](int count, int measured) {
		return !measured ? "NOT MEASURED" : count ? "DETECTED" : "NONE DETECTED";
	};
	auto passage = [&](int count) {
		if (!readable) return "NOT MEASURED";
		if (!count) return "NONE DETECTED";
		return mostlyQuiet || !r.complete ? "PRESENT" : "NORMAL";
	};
	row("Audio readability", !readable ? "UNVERIFIED" : r.readFailures ? "PARTIAL" :
		r.recoveredWindows ? "RECOVERED" : r.complete ? "EXCELLENT" : "ALL READABLE");
	row("Digital clipping", finding(r.clippedSectors, readable));
	row("Abnormal DC offset", finding(r.dcOffsetSectors, r.dcAnalyzedSectors));
	row("Quiet passages", passage(r.lowLevelSectors));
	row("Silent passages", passage(r.silentSectors));

	const auto total = SectorCount(r.sampledSectors);
	out << "\n";
	if (!r.readFailures) {
		if (readable == 1) out << "  The sampled sector was readable.\n";
		else out << "  All " << total << " sampled sectors were readable.\n";
	} else {
		out << "  Readable sectors: " << SectorCount(readable) << " of " << total << ".\n";
		if (r.unverifiedSectors)
			out << "  Unconfirmed silent sectors excluded: " << SectorCount(r.unverifiedSectors) << ".\n";
		if (r.readFailures > r.unverifiedSectors)
			out << "  Unreadable sectors: " << SectorCount(r.readFailures - r.unverifiedSectors) << ".\n";
		if (!readable) out << "  No audio could be verified.\n";
		else out << "  Only readable samples were assessed.\n";
	}

	if (r.recoveredWindows)
		out << "  Windows recovered after read errors: " << SectorCount(r.recoveredWindows) << ".\n";
	if (r.retriedWindows && r.retriedWindows != r.recoveredWindows)
		out << "  Windows reread sector by sector: " << SectorCount(r.retriedWindows) << ".\n";
	if (r.complete && !review && !limited)
		out << "  No concerning audio characteristics detected.\n";
	if (mostlyQuiet) {
		if (r.silentSectors == readable) out << "  All readable samples were silent.\n";
		else if (quiet == readable) out << "  All readable samples were quiet or silent.\n";
		else out << "  At least " << quietReviewPercent << "% of readable samples were quiet or silent.\n";
		out << "  Check playback if you expected louder audio.\n";
	}
	if (limited) {
		if (r.dcAnalyzedSectors)
			out << "  DC offset checked in " << SectorCount(r.dcAnalyzedSectors) << " of "
				<< SectorCount(readable) << " readable sectors.\n";
		else out << "  DC offset needs a longer continuous sample.\n";
	}
	if (r.clippedSectors) out << "  Loud peaks may sound distorted.\n";
	if (r.dcOffsetSectors) out << "  The audio signal stayed off center in places.\n";
	if (r.clippedSectors || r.dcOffsetSectors)
		out << "  These findings alone do not prove disc damage.\n";

	// Keep the usual report short. Quantify findings and incomplete coverage
	// using only sectors eligible for each check.
	auto detail = [&](const char* label, int count, int measured) {
		if (!count || !measured) return;
		out << "  " << label << " " << SectorCount(count) << " (";
		if (count * 1000 < measured) out << "<0.1";
		else if (count < measured && (measured - count) * 1000 < measured) out << ">99.9";
		else out << std::fixed << std::setprecision(1) << count * 100.0 / measured;
		out << "%)\n";
	};
	if (r.clippedSectors || r.dcOffsetSectors || mostlyQuiet || (readable && r.readFailures)) {
		out << "\n";
		detail("Clipped sectors", r.clippedSectors, readable);
		detail("Sectors with DC offset", r.dcOffsetSectors, r.dcAnalyzedSectors);
		if (mostlyQuiet || r.readFailures) {
			detail("Quiet sectors", r.lowLevelSectors, readable);
			detail("Silent sectors", r.silentSectors, readable);
		}
	}

	out << "\n  Speed   " << (requested > 0 ? std::to_string(requested) + "x" : "maximum")
		<< (accepted ? " requested" : " request rejected") << ", ";
	if (initial && initial == finalSpeed)
		out << SpeedText(initial) << " at start and end\n";
	else
		out << "start " << SpeedText(initial) << ", end " << SpeedText(finalSpeed) << "\n";
	if (!accepted || !initial || !finalSpeed) out << "  Read speed unverified.\n";
	out << rule << "\n";
	std::cout << out.str();
}
}

bool OpticalDrive::AnalyzeAudioContent(DiscInfo& disc, AudioAnalysisResult& result, int scanSpeed) {
	result = {};
	if (g_interrupt.IsInterrupted()) return false;
	std::cout << "\n=== Audio Content Analysis ===\n";
	std::vector<Window> windows;
	if (!Plan(disc, windows)) {
		std::cout << "INCOMPLETE - invalid or overlapping track ranges. Refresh the disc.\n";
		return false;
	}
	if (windows.empty()) {
		std::cout << "No audio tracks to analyze.\n";
		return false;
	}

	BalanceProbeEvidence evidence;
	ScopedBalanceReads monitor(m_drive, &evidence);
	auto running = [&] { return !g_interrupt.IsInterrupted() && !evidence.mediumChanged; };
	std::optional<MediaIdentity> media;
	auto sameDisc = [&] {
		if (!running()) return false;
		const bool present = media ? m_drive.ReadMediaIdentity() == media : m_drive.TestUnitReady();
		if (!present && !g_interrupt.IsInterrupted()) evidence.mediumChanged = true;
		return running();
	};
	auto readSpeed = [&]() -> WORD {
		// A settling drive may initially return zero or the maximum-speed marker.
		for (int i = 0; i < 3 && running(); ++i) {
			if (i) std::this_thread::sleep_for(std::chrono::milliseconds(80));
			WORD read = 0, write = 0;
			if (running() && m_drive.GetActualSpeed(read, write) &&
				read != CD_SPEED_MAX && read >= CD_SPEED_1X / 2) return read;
		}
		return 0;
	};

	AudioAnalysisResult pending;
	bool accepted = false;
	WORD initial = 0, finalSpeed = 0;
	std::cout << "Sampling " << windows.size() << " audio windows of up to " << windowSize
		<< " sectors. To cancel, choose View > Clear output.\n";
	ProgressIndicator progress(32);
	progress.SetLabel("  Audio windows");
	progress.SetStepMode();
	progress.Start();

	auto sample = [&] {
		std::vector<BYTE> buffer(windowSize * AUDIO_SECTOR_SIZE);
		ClipHistory history;
		for (size_t index = 0; index < windows.size(); ++index) {
			const auto w = windows[index];
			if (!running()) return false;
			std::fill(buffer.begin(), buffer.end(), BYTE{});
			Coverage readable{};
			C2ReadTrace trace;
			const bool ok = m_drive.ReadSectorsAudioOnly(w.first, w.count, buffer.data(), &trace);
			if (!running()) return false;
			bool readFault = HadReadFault(trace) || (!ok && !trace.attempts);
			if (ok && !Unverified(trace)) {
				readable.fill(true);
			} else if (ok) {
				pending.unverifiedSectors += w.count;
			} else if (w.count > 1) {
				// A failed block does not identify the unreadable sector. Salvage
				// individual reads without counting any sector more than once.
				if (!sameDisc()) return false;
				++pending.retriedWindows;
				for (DWORD i = 0; i < w.count; ++i) {
					if (!running()) return false;
					BYTE* data = buffer.data() + i * AUDIO_SECTOR_SIZE;
					std::fill_n(data, AUDIO_SECTOR_SIZE, BYTE{});
					C2ReadTrace single;
					const bool success = m_drive.ReadSectorAudioOnly(w.first + i, data, &single);
					if (!running()) return false;
					readFault |= HadReadFault(single);
					if (success && Unverified(single)) ++pending.unverifiedSectors;
					else readable[i] = success;
				}
			}
			if (!index) initial = readSpeed();
			if (!sameDisc()) return false;
			if (readFault && std::all_of(readable.begin(), readable.begin() + w.count, [](bool b) { return b; }))
				++pending.recoveredWindows;
			AnalyzeWindow(w, buffer.data(), readable, history, pending);
			pending.sampledSectors += w.count;
			progress.Update(static_cast<int>(index + 1), static_cast<int>(windows.size()));
		}
		finalSpeed = readSpeed();
		return running();
	};

	bool finished = false;
	if (running()) {
		DriveDoorLockGuard lock(m_drive);
		if (running()) media = m_drive.ReadMediaIdentity();
		if (running() && disc.mediaIdentity && media != disc.mediaIdentity) evidence.mediumChanged = true;
		if (running() && (media || sameDisc())) {
			{
				ScopedDriveSpeed restore(m_drive);
				accepted = m_drive.RequestSpeed(scanSpeed);
				if (running() && (accepted || sameDisc())) finished = sample();
			}
			if (finished) finished = sameDisc();
		}
	}

	// Even restoring speed or releasing the tray can deliver a media-change
	// notification. Do not publish counters from a cancelled or mixed run.
	if (!finished || !running()) {
		progress.Finish(false, -1, g_interrupt.IsInterrupted() ? "Cancelled" : "Incomplete");
		if (evidence.mediumChanged) {
			disc.mediaIdentity.reset();
			std::cout << "INCOMPLETE - disc changed, removed or no longer ready. Refresh the disc.\n";
		}
		return false;
	}
	pending.readFailures = pending.sampledSectors - pending.analyzedSectors;
	pending.complete = !pending.readFailures && accepted && initial && finalSpeed;
	result = std::move(pending);
	progress.Finish(result.complete, -1, result.complete ? "Done" : "Incomplete");
	Report(result, scanSpeed, accepted, initial, finalSpeed);
	return result.complete;
}
