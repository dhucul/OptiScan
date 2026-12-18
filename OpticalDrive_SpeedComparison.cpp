#define NOMINMAX
#include "OpticalDrive.h"
#include "BalanceRotation.h"
#include "QualityScanPreparation.h"
#include "InterruptHandler.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <thread>

namespace {
using Status = SpeedComparisonSummary::Status;
using Diagnostics::WithinSpeedTolerance;
using Diagnostics::HardwareSpeedEvidence;
using DiscRot::AudioRanges;

// Restrict probes, preparation and both passes to known program audio.
// Validate the original track boundaries before filtering by session.
bool Programs(const DiscInfo& disc, AudioRanges& ranges) {
	if (!disc.leadOutLBA || disc.leadOutLBA > 450000 || disc.selectedSession < 0) return false;
	DWORD next = 0;
	int previous = 0;
	for (const auto& t : disc.tracks) {
		const DWORD first = !t.isAudio ? t.startLBA : t.trackNumber == 1 ? 0 : t.pregapLBA;
		if (t.trackNumber <= previous || t.trackNumber > 99 || first < next ||
			t.startLBA > t.endLBA || t.endLBA >= disc.leadOutLBA) return false;
		next = t.endLBA + 1;
		previous = t.trackNumber;
		if (!t.isAudio) continue;
		if (t.pregapLBA > t.startLBA ||
			(t.session == 1 && disc.audioLeadOutLBA && t.endLBA >= disc.audioLeadOutLBA)) return false;
		DWORD start = std::max(t.startLBA, t.index01LBA);
		if (t.qIndexes) {
			start = t.qIndexes->index01LBA;
			if (t.qIndexes->index00LBA < first || t.qIndexes->index00LBA > start) return false;
		}
		if (start > t.endLBA) return false;
		if (!disc.selectedSession || t.session == disc.selectedSession)
			ranges.emplace_back(start, t.endLBA);
	}
	return true;
}

struct Plan {
	std::vector<SpeedComparisonResult> rows;
	DiscRot::EvictionSpace space;
	uint64_t required = 0;

	// Give each track one site, then apportion the rest by program length.
	// Both sweeps use the identical, sorted list of distinct midpoints.
	bool Build(const AudioRanges& programs, int bufferKB) {
		required = DiscRot::EvictionSectors(bufferKB);
		if (!required) return false;
		uint64_t extra = 0;
		for (auto [lo, hi] : programs) extra += hi - lo;
		const auto audio = DiscRot::NormalizeAudioRanges(programs);
		for (uint64_t budget = std::min<uint64_t>(extra, 100 - programs.size()); ; budget /= 2) {
			rows.clear();
			uint64_t used = 0, allocated = 0;
			for (auto [lo, hi] : programs) {
				used += hi - lo;
				const uint64_t target = extra ? used * budget / extra : 0;
				const uint64_t count = 1 + target - allocated;
				allocated = target;
				for (uint64_t i = 0; i < count; ++i) {
					const auto offset = (2 * i + 1) * (hi - lo + 1) / (2 * count);
					rows.push_back({lo + static_cast<DWORD>(offset)});
				}
			}

			// Never prime another target during eviction. Leave the same
			// 75-sector read-ahead guard as the disc rot preparation code.
			space = {};
			auto add = [&](DWORD first, DWORD end) {
				if (first >= end) return;
				space.spans.emplace_back(first, end);
				space.available += end - first;
			};
			for (auto [lo, hi] : audio) {
				for (const auto& row : rows) {
					if (row.lba + 75 < lo) continue;
					if (row.lba > hi + 75) break;
					if (row.lba > 75) add(lo, row.lba - 75);
					lo = std::max(lo, row.lba + 76);
				}
				add(lo, hi + 1);
			}
			if (space.available >= required) return true;
			if (!budget) return false;
		}
	}
};

struct Pass {
	HardwareSpeedEvidence speeds;
	Diagnostics::BalanceLocalRates radial;
	int reads = 0, failures = 0, recovered = 0, conflicts = 0, pointers = 0;

	// Two stable polls after warm-up, then one at each target. Preserve
	// positional rate changes only if they fit the drive's CAV profile.
	bool Verified() const {
		return reads && !speeds.missing && (speeds.Stable() || radial.Verified(speeds));
	}

	void Sample(ScsiDrive& drive, SpeedComparisonResult& row, bool high) {
		std::array<BYTE, AUDIO_SECTOR_SIZE> pcm{};
		C2ReadTrace trace;
		C2ReadOptions options;
		options.trace = &trace;
		int count = 0;
		const bool ok = drive.ReadSectorWithC2Ex(row.lba, pcm.data(), nullptr, count, nullptr, options);
		++reads;
		if (!ok) { ++failures; return; }

		// The final command can hide a failed primary or a contradictory
		// zero-buffer verification. Unsupported fields are just negotiation.
		bool fault = false;
		bool conflict = trace.conflictingCounters || trace.lastSuccess < 0 ||
			trace.lastSuccess != trace.attempts - 1;
		for (int i = 0; i < trace.attempts; ++i) {
			const auto& cmd = trace.commands[i];
			if (cmd.ok) conflict |= cmd.pointers != count;
			else if (!(cmd.key == 5 && (cmd.asc == 0x20 || cmd.asc == 0x24) && !cmd.ascq))
				fault = true;
		}
		(high ? row.highSpeedC2 : row.lowSpeedC2) = count;
		(high ? row.highConflict : row.lowConflict) = conflict;
		(high ? row.highRecovered : row.lowRecovered) = fault && !conflict;
		if (conflict) ++conflicts;
		else if (fault) ++recovered;
	}
};

std::string Rate(WORD kb) {
	std::ostringstream out;
	out << std::fixed << std::setprecision(kb % CD_SPEED_1X ? 1 : 0)
		<< double(kb) / CD_SPEED_1X << "x";
	return out.str();
}

void PrintPass(std::ostream& out, const char* request, const Pass& pass) {
	out << "  " << request << " requested";
	if (!pass.reads) { out << "   No samples\n"; return; }
	out << "   Drive reported ";
	if (!pass.Verified()) out << "unverified speed";
	else {
		out << Rate(pass.speeds.minimumKB);
		if (pass.speeds.maximumKB != pass.speeds.minimumKB)
			out << " to " << Rate(pass.speeds.maximumKB);
	}
	out << "\n    Readable: " << pass.reads - pass.failures << "/" << pass.reads;
	if (pass.failures) out << "   Failed: " << pass.failures;
	if (pass.recovered) out << "   Recovered: " << pass.recovered;
	if (pass.conflicts) out << "   Unverified C2: " << pass.conflicts;
	out << "\n";
}

void Assess(Plan& plan, Pass& low, Pass& high, SpeedComparisonSummary& summary,
	const BalanceProbeEvidence& evidence, const std::string& problem) {
	summary.planned = static_cast<int>(plan.rows.size());
	const bool verified = problem.empty() && low.Verified() && high.Verified();
	int different = 0, indistinct = 0;
	for (auto& r : plan.rows) {
		if (!verified) continue;
		if (r.highKB <= r.lowKB || WithinSpeedTolerance(r.lowKB, r.highKB)) {
			++indistinct;
			continue;
		}
		if (r.lowSpeedC2 < 0 || r.highSpeedC2 < 0 || r.lowConflict || r.highConflict) continue;
		r.paired = true;
		++summary.paired;
		low.pointers += r.lowSpeedC2;
		high.pointers += r.highSpeedC2;
		r.inconsistent = std::max(r.lowSpeedC2, r.highSpeedC2) > 2 * std::min(r.lowSpeedC2, r.highSpeedC2);
		if (r.inconsistent) ++different;
	}
	const bool caution = evidence.ReadWarning() || low.recovered || high.recovered;
	summary.warning = caution || low.pointers || high.pointers;
	if (summary.status != Status::Unsupported)
		summary.status = verified && summary.paired == summary.planned ? Status::Complete : Status::Incomplete;

	std::ostringstream out;
	out << "\n              SPEED COMPARISON\n" << std::string(54, '=') << "\n"
		<< "  Assessment: " << (summary.status == Status::Unsupported ? "UNAVAILABLE" :
			!summary.Complete() ? "INCOMPLETE" : summary.warning ? "REVIEW" : "NO C2 DETECTED") << "\n\n";
	PrintPass(out, "1x", low);
	PrintPass(out, "Maximum", high);
	if (summary.planned)
		out << "\n  Matched sectors: " << summary.paired << " of " << summary.planned << "\n";
	if (summary.paired) {
		out << "  C2 pointers on matched sectors\n"
			<< "    Lower speed: " << low.pointers << "   Higher speed: " << high.pointers << "\n"
			<< "  Sectors with large C2 differences: " << different << "\n";
	}
	if (!problem.empty()) out << "  " << problem << "\n";
	else if (!verified) out << "  Speed changed unexpectedly or could not be verified.\n";
	if (indistinct) out << "  Maximum was not clearly faster at " << indistinct << " sampled positions.\n";
	if (evidence.ReadWarning()) out << "  The probe or cache preparation encountered errors or C2 activity.\n";
	out << "\n";
	if (!summary.Complete() || caution)
		out << "  No speed recommendation. Use secure extraction and verify the rip.\n";
	else if (low.pointers && high.pointers)
		out << "  Both speeds showed C2 activity. Use secure extraction and verify the rip.\n";
	else if (low.pointers || high.pointers)
		out << "  Only the " << (low.pointers ? "maximum" : "1x") << " request had no C2 pointers.\n"
			<< "  Try that setting and verify the rip independently.\n";
	else out << "  Neither setting showed C2 activity in these samples.\n"
		<< "  No speed preference from this test.\n";
	out << std::string(54, '=') << "\n";
	summary.report = out.str();
}
}

bool OpticalDrive::RunSpeedComparisonTest(DiscInfo& disc, std::vector<SpeedComparisonResult>& results,
	SpeedComparisonSummary* output) {
	results.clear();
	SpeedComparisonSummary local;
	auto& summary = output ? *output : local;
	summary = {};
	summary.status = Status::Aborted;
	if (g_interrupt.IsInterrupted()) return false;
	std::cout << "\n=== Speed Comparison Test ===\n";
	AudioRanges programs;
	if (!Programs(disc, programs) || programs.empty()) {
		std::cout << "INCOMPLETE - No valid audio layout for this session. Refresh the disc.\n";
		return false;
	}

	BalanceProbeEvidence evidence;
	ScopedBalanceReads monitor(m_drive, &evidence, true);
	auto stopped = [&] { return g_interrupt.IsInterrupted() || evidence.mediumChanged; };
	std::optional<MediaIdentity> media;
	auto sameDisc = [&] {
		if (stopped()) return false;
		const bool present = media ? m_drive.ReadMediaIdentity() == media : m_drive.TestUnitReady();
		if (!present && !g_interrupt.IsInterrupted()) evidence.mediumChanged = true;
		return !stopped();
	};

	std::cout << "Comparing two passes over the same audio sectors.\n"
		<< "To cancel, choose View > Clear output.\n";
	ProgressIndicator progress(32);
	progress.SetStepMode();
	progress.SetLabel("  Speed comparison");
	progress.Start();
	Pass low, high;
	Plan plan;
	int done = 0;
	std::string problem;

	auto rate = [&]() -> WORD {
		WORD kb = 0, write = 0;
		if (stopped() || !m_drive.GetActualSpeed(kb, write) || kb < CD_SPEED_1X / 2 || kb == CD_SPEED_MAX)
			return 0;
		return kb;
	};
	auto sweep = [&](Pass& pass, bool maximum) -> std::string {
		if (!sameDisc()) return {};
		if (!m_drive.RequestSpeed(maximum ? 0 : 1))
			return maximum ? "Drive rejected the maximum request." : "Drive rejected the 1x request.";

		// The preparation reads also warm up the drive after changing speed.
		evidence.audioPhase = BalanceProbeEvidence::Phase::Eviction;
		const bool cleared = DiscRot::ReadEvictionSpace(plan.space, plan.required,
			[&](DWORD at, DWORD count, BYTE* data) {
				C2ReadTrace trace;
				return !stopped() && m_drive.ReadSectorsAudioOnly(at, count, data, &trace) &&
					(!trace.attempts || trace.lastSuccess == trace.attempts - 1);
			}, stopped);
		evidence.audioPhase = BalanceProbeEvidence::Phase::Sweep;
		if (!cleared) return "Cache preparation failed. Independent reads could not be verified.";
		if (!sameDisc()) return {};

		WORD previous = rate();
		for (int i = 0; i < 3 && !stopped(); ++i) {
			std::this_thread::sleep_for(std::chrono::milliseconds(60));
			const WORD current = rate();
			if (WithinSpeedTolerance(std::min(previous, current), std::max(previous, current))) {
				pass.speeds.Record(true, previous);
				pass.speeds.Record(true, current);
				break;
			}
			previous = current;
		}
		if (!pass.speeds.Stable()) return "Could not verify a settled read speed.";
		for (auto& row : plan.rows) {
			if (stopped()) return {};
			pass.Sample(m_drive, row, maximum);
			if (stopped()) return {};
			const WORD kb = rate();
			(maximum ? row.highKB : row.lowKB) = kb;
			if (kb) pass.radial.Record(pass.speeds, kb, row.lba, programs, true);
			pass.speeds.Record(kb != 0, kb);
			if (!sameDisc()) return {};
			progress.Update(++done, static_cast<int>(2 * plan.rows.size()));
		}
		return {};
	};
	auto measure = [&]() -> std::string {
		const int bufferKB = Diagnostics::QualityScanBufferKB(m_drive);
		if (stopped()) return {};
		if (!bufferKB) return "Drive buffer size unavailable. Independent reads could not be verified.";
		if (!plan.Build(programs, bufferKB))
			return "Too little unrelated audio to clear the drive buffer.";

		// A medium error at one address does not establish drive capability.
		const size_t middle = plan.rows.size() / 2;
		const size_t candidates[] = {0, middle, plan.rows.size() - 1};
		bool supported = false;
		for (auto it = std::begin(candidates); it != std::end(candidates); ++it) {
			if (std::find(std::begin(candidates), it, *it) != it) continue;
			if (!sameDisc()) return {};
			supported = m_drive.CheckBalanceC2Support(plan.rows[*it].lba, &evidence) &&
				m_drive.ActiveC2Mode() != C2Mode::NotSupported;
			if (stopped()) return {};
			if (supported || !evidence.ReadWarning()) break;
		}
		if (!supported) {
			if (evidence.ReadWarning()) return "C2 probing failed on the sampled audio.";
			summary.status = Status::Unsupported;
			return "The drive did not provide C2 pointers on audio.";
		}

		ScopedDriveSpeed restore(m_drive);
		auto error = sweep(low, false);
		if (!error.empty() || stopped()) return error;
		return sweep(high, true);
	};

	{
		DriveDoorLockGuard lock(m_drive);
		if (!stopped()) media = m_drive.ReadMediaIdentity();
		if (!stopped() && disc.mediaIdentity && media != disc.mediaIdentity) evidence.mediumChanged = true;
		if (sameDisc()) problem = measure();
	}
	// Speed restoration and tray release can also deliver a media change.
	if (!sameDisc()) {
		summary.status = Status::Aborted;
		progress.Finish(false, -1, g_interrupt.IsInterrupted() ? "Cancelled" : "Incomplete");
		if (evidence.mediumChanged) {
			disc.mediaIdentity.reset();
			std::cout << "INCOMPLETE - Disc changed or removed. Refresh the disc.\n";
		}
		return false;
	}

	Assess(plan, low, high, summary, evidence, problem);
	if (g_interrupt.IsInterrupted()) {
		summary = {};
		summary.status = Status::Aborted;
		progress.Finish(false, -1, "Cancelled");
		return false;
	}
	if (problem.empty()) results = std::move(plan.rows);
	progress.Finish(summary.Complete(), -1, summary.Complete() ? "Done" : "Incomplete");
	std::cout << summary.report;
	return summary.Complete();
}
