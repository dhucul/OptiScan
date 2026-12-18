#define NOMINMAX
#include "OpticalDrive.h"
#include "InterruptHandler.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
constexpr int repeats = 5;
constexpr double spikeMarginMs = 50;

// Use offsets in audio content for both sampling and preparation. An LBA
// offset alone could put the pickup inside a data track or session gap.
struct AudioLayout {
	std::vector<std::pair<DWORD, DWORD>> ranges;
	DWORD count = 0;

	bool Build(const DiscInfo& disc) {
		constexpr DWORD maxSectors = 450000;
		if (disc.leadOutLBA > maxSectors) return false;
		DWORD next = 0;
		for (const auto& t : disc.tracks) {
			const DWORD start = !t.isAudio ? t.startLBA : t.trackNumber == 1 ? 0 : t.pregapLBA;
			if (start < next || (t.isAudio && t.pregapLBA > t.startLBA) || t.startLBA > t.endLBA ||
				t.endLBA >= maxSectors || (disc.leadOutLBA && t.endLBA >= disc.leadOutLBA))
				return false;
			next = t.endLBA + 1;
			if (!t.isAudio) continue;
			ranges.emplace_back(start, next - start);
			count += next - start;
		}
		return true;
	}

	DWORD At(DWORD offset) const {
		for (const auto& [start, size] : ranges) {
			if (offset < size) return start + offset;
			offset -= size;
		}
		throw std::out_of_range("Seek position outside audio layout");
	}

	DWORD Away(DWORD from, DWORD to) const {
		const DWORD last = count - 1;
		DWORD offset = from < last - from ? std::min(last, from + 750) : from - std::min<DWORD>(from, 750);
		// Avoid priming the destination if a third audio sector exists.
		if (offset == to && count > 2) {
			if (offset > from + 1) --offset;
			else if (from > offset + 1) ++offset;
			else offset = from < to ? 0 : last;
		}
		return At(offset);
	}
};

void Report(const std::vector<SeekTimeResult>& results, int failed, int unmeasured,
	int abnormal, int spikes, double mean, double deviation, const SeekTimeResult& peak,
	bool speedVerified) {
	std::ostringstream out;
	out << "\n" << std::string(60, '=') << "\n"
		<< "                  SEEK TIME ANALYSIS\n"
		<< std::string(60, '=') << "\n"
		<< "  Measured pairs:   " << results.size() - unmeasured << " / " << results.size() << "\n"
		<< "  Failed attempts:  " << failed << "\n"
		<< "  Unmeasured pairs: " << unmeasured << "\n";
	if (failed) out << "  INCOMPLETE - only successful commands contribute timings.\n";
	if (!speedVerified) out << "  INCOMPLETE - test speed unverified.\n";
	out << std::fixed << std::setprecision(1)
		<< "\n  Pair medians (" << repeats << " attempts per direction)\n"
		<< "    Average:         " << mean << " ms\n"
		<< "    Std deviation:   " << deviation << " ms\n"
		<< "    Slow cutoff:     " << mean + 3 * deviation << " ms (average + 3 std dev)\n"
		<< "\n  Individual successful seeks\n"
		<< "    Maximum seek:    " << peak.maximumMs << " ms (LBA " << peak.fromLBA << " to " << peak.toLBA << ")\n"
		<< "    Latency spikes:  " << spikes << " (at least 2x the pair median and "
		<< static_cast<int>(spikeMarginMs) << " ms above it)\n"
		<< "\n  Abnormal pairs:   " << abnormal << " / " << results.size()
		<< " (failures, slow medians or spikes)\n"
		<< "  Timings measure SEEK command latency. They cannot diagnose a mechanical fault alone.\n"
		<< std::string(60, '=') << "\n";
	std::cout << out.str();
}
}

void SeekTimeResult::Summarize(int attempts) {
	successfulAttempts = static_cast<int>(timingsMs.size());
	failedAttempts = attempts - successfulAttempts;
	timingAvailable = !timingsMs.empty();
	seekTimeMs = maximumMs = 0;
	spikes = 0;
	abnormal = failedAttempts > 0 || !timingAvailable;
	if (!timingAvailable) return;

	auto sorted = timingsMs;
	std::sort(sorted.begin(), sorted.end());
	const auto n = sorted.size();
	seekTimeMs = (sorted[(n - 1) / 2] + sorted[n / 2]) / 2;
	maximumMs = sorted.back();
	for (double ms : sorted)
		if (ms >= 2 * seekTimeMs && ms >= seekTimeMs + spikeMarginMs) ++spikes;
	if (spikes) abnormal = true;
}

bool OpticalDrive::RunSeekTimeAnalysis(DiscInfo& disc, std::vector<SeekTimeResult>& results) {
	std::cout << "\n=== Seek Time Analysis ===\n";
	results.clear();
	if (g_interrupt.IsInterrupted()) return false;

	AudioLayout audio;
	if (!audio.Build(disc)) {
		std::cout << "INCOMPLETE - invalid or overlapping track ranges. Refresh the disc.\n";
		return false;
	}
	if (audio.count < 2) {
		std::cout << "Not enough distinct audio sectors to test.\n";
		return false;
	}

	// Strictly ordered, disjoint audio ranges make every distinct offset unique.
	std::vector<DWORD> positions;
	for (DWORD i = 0; i <= 10; ++i) {
		const DWORD offset = std::min(audio.count - 1, audio.count * i / 10);
		if (positions.empty() || positions.back() != offset) positions.push_back(offset);
	}
	const int pairs = static_cast<int>(positions.size() * (positions.size() - 1));
	results.reserve(pairs);

	std::cout << "Testing " << pairs << " directional seek pairs. To cancel, choose View > Clear output.\n";
	ProgressIndicator progress(32);
	progress.SetLabel("  Seek pairs");
	progress.SetStepMode();
	bool started = false;
	BalanceProbeEvidence evidence;
	ScopedBalanceReads monitor(m_drive, &evidence);
	const char* problem = nullptr;
	auto running = [&] { return !g_interrupt.IsInterrupted() && !evidence.mediumChanged && !problem; };
	std::optional<MediaIdentity> media;
	auto sameDisc = [&] {
		if (!running()) return false;
		const bool present = media ? m_drive.ReadMediaIdentity() == media : m_drive.TestUnitReady();
		if (!present && !g_interrupt.IsInterrupted()) evidence.mediumChanged = true;
		return running();
	};

	std::array<BYTE, AUDIO_SECTOR_SIZE> buf{};
	auto read = [&](DWORD at) {
		return running() && m_drive.ReadSectorAudioOnly(at, buf.data()) && running();
	};
	auto seek = [&](DWORD at, double* elapsed = nullptr) {
		if (!running()) return false;
		const auto start = std::chrono::steady_clock::now();
		const bool accepted = m_drive.SeekToLBA(at);
		const auto end = std::chrono::steady_clock::now();
		if (!accepted) {
			if (m_drive.LastSeekFoundNoMedium()) evidence.mediumChanged = true;
			else if (m_drive.LastSeekUnsupported()) problem = "Drive does not support SEEK(10).";
			return false;
		}
		if (elapsed) *elapsed = std::chrono::duration<double, std::milli>(end - start).count();
		return running();
	};

	// A clamped read speed is legitimate, even if the write speed differs.
	// Allow a settling drive to replace the maximum-speed sentinel.
	auto speed = [&]() -> WORD {
		for (int i = 0; i < 3 && running(); ++i) {
			if (i) std::this_thread::sleep_for(std::chrono::milliseconds(80));
			WORD kb = 0, write = 0;
			if (running() && m_drive.GetActualSpeed(kb, write) &&
				kb >= CD_SPEED_1X / 2 && kb != CD_SPEED_MAX) return kb;
		}
		return 0;
	};
	bool speedAccepted = false;
	WORD initialKB = 0, finalKB = 0;
	auto measure = [&] {
		if (!running()) return false;
		speedAccepted = m_drive.RequestSpeed(1);
		if (!speedAccepted && !sameDisc()) return false;
		if (!read(audio.At(0)) || !read(audio.At(audio.count - 1))) {
			if (sameDisc()) problem = "Could not warm up at both audio boundaries.";
			return false;
		}
		initialKB = speed();
		if (!running()) return false;
		progress.Start();
		started = true;
		for (DWORD from : positions) {
			// Check the change counter outside the timer, once per origin
			// and after any failure. Sense monitoring covers every command.
			if (!sameDisc()) return false;
			for (DWORD to : positions) {
				if (from == to) continue;
				SeekTimeResult r;
				r.fromLBA = audio.At(from);
				r.toLBA = audio.At(to);
				const DWORD away = audio.Away(from, to);
				r.timingsMs.reserve(repeats);
				for (int rep = 0; rep < repeats; ++rep) {
					// The destination is a SEEK, not a cached data read. A
					// single checked move away and re-position at the origin
					// suffice. No preparation command contributes a timing.
					double ms = 0;
					if (!seek(away) || !read(r.fromLBA) || !seek(r.fromLBA) || !seek(r.toLBA, &ms)) {
						if (!sameDisc()) return false;
						continue;
					}
					r.timingsMs.push_back(ms);
				}
				r.Summarize(repeats);
				results.push_back(std::move(r));
				progress.Update(static_cast<int>(results.size()), pairs);
			}
		}
		finalKB = speed();
		return sameDisc();
	};

	bool completed = false;
	if (running()) {
		DriveDoorLockGuard doorLock(m_drive);
		if (running()) media = m_drive.ReadMediaIdentity();
		if (running() && disc.mediaIdentity && disc.mediaIdentity != media) evidence.mediumChanged = true;
		if (running() && (media || sameDisc())) {
			{
				ScopedDriveSpeed restore(m_drive);
				completed = measure();
			}
			// A speed restoration or tray command can also carry the only
			// medium-change notification. Publish after both guards exit.
			if (completed && sameDisc()) m_drive.SpinDown();
		}
	}
	if (!completed || !running()) {
		results.clear();
		if (started) progress.Finish(false, -1, g_interrupt.IsInterrupted() ? "Cancelled" : "Incomplete");
		if (evidence.mediumChanged) {
			disc.mediaIdentity.reset();
			std::cout << "INCOMPLETE - disc changed, removed or no longer ready. Refresh the disc.\n";
		} else if (g_interrupt.IsInterrupted()) {
			std::cout << "Seek test cancelled.\n";
		} else if (problem) {
			std::cout << "INCOMPLETE - " << problem << "\n";
		}
		return false;
	}

	int failed = 0, unmeasured = 0, spikes = 0;
	double sum = 0;
	const SeekTimeResult* peak = nullptr;
	for (const auto& r : results) {
		failed += r.failedAttempts;
		if (!r.timingAvailable) { ++unmeasured; continue; }
		spikes += r.spikes;
		sum += r.seekTimeMs;
		if (!peak || r.maximumMs > peak->maximumMs) peak = &r;
	}
	const bool speedVerified = speedAccepted && initialKB && finalKB;
	const bool complete = !failed && speedVerified;
	progress.Finish(complete, -1, complete ? "Done" : "Incomplete");
	auto showSpeed = [](WORD kb) {
		if (!kb) return std::string("unavailable");
		std::ostringstream label;
		label << std::fixed << std::setprecision(1) << static_cast<double>(kb) / CD_SPEED_1X << "x";
		return label.str();
	};
	std::cout << "  Read speed requested 1x" << (speedAccepted ? "" : " (request rejected)")
		<< " | Start " << showSpeed(initialKB) << " | End " << showSpeed(finalKB) << "\n";
	if (!peak) {
		std::cout << "INCOMPLETE - no successful seek measurements. " << failed
			<< " failed attempts across " << unmeasured << " pairs.\n";
		return false;
	}

	const int measured = pairs - unmeasured;
	const double mean = sum / measured;
	double variance = 0;
	for (const auto& r : results) {
		if (!r.timingAvailable) continue;
		const double diff = r.seekTimeMs - mean;
		variance += diff * diff;
	}
	const double deviation = measured > 1 ? std::sqrt(variance / (measured - 1)) : 0;
	int abnormal = 0;
	for (auto& r : results) {
		if (r.timingAvailable && r.seekTimeMs > mean + 3 * deviation) r.abnormal = true;
		if (r.abnormal) ++abnormal;
	}
	Report(results, failed, unmeasured, abnormal, spikes, mean, deviation, *peak, speedVerified);
	return complete;
}
