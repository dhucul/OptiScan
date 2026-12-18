#define NOMINMAX
#include "OpticalDrive.h"
#include "C2Sampling.h"
#include "QualityScanPreparation.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <iomanip>
#include <optional>
#include <sstream>
#include <thread>

namespace {
using Status = OpticalDrive::C2Validation::Status;
using Diagnostics::WithinSpeedTolerance;
constexpr int requests[] = { 8, 4, 8, 16, 0 };

struct Sample {
	std::array<BYTE, AUDIO_SECTOR_SIZE> audio{};
	std::array<BYTE, C2_ERROR_SIZE> bitmap{};
	int pointers = 0;
};

struct Site {
	DWORD lba;
	bool reserve;
	std::vector<Sample> reads;
	WORD slowest = CD_SPEED_MAX, fastest = 0;
};

// Address the selected program as one sequence, skipping data, gaps and
// excluded sessions. Each third gets a second candidate for a flagged start.
std::vector<Site> Sites(const DiscRot::AudioRanges& programs) {
	DWORD length = 0;
	for (auto [lo, hi] : programs) length += hi - lo + 1;
	auto address = [&](DWORD offset) {
		for (auto [lo, hi] : programs) {
			if (offset <= hi - lo) return lo + offset;
			offset -= hi - lo + 1;
		}
		return programs.back().second;
	};
	std::vector<Site> sites;
	const DWORD count = std::min<DWORD>(3, length);
	for (DWORD i = 0; i < count; ++i) {
		const DWORD start = length * i / count, size = length * (i + 1) / count - start;
		const DWORD primary = address(start + size / 2);
		sites.push_back({primary, false, {}});
		const DWORD reserve = address(start + 3 * size / 4);
		if (reserve != primary) sites.push_back({reserve, true, {}});
	}
	return sites;
}

struct Findings {
	int flagged = 0, matched = 0, locations = 0, reads = 0;
	DWORD mismatchLBA = 0;
	bool mismatch = false, ambiguous = false, distinct = true;

	void Inspect(const Site& site) {
		if (site.reads.empty()) return;
		++locations;
		reads += static_cast<int>(site.reads.size());
		if (WithinSpeedTolerance(site.slowest, site.fastest)) distinct = false;
		// Every pair of unflagged values must agree. An all-zero bitmap
		// never supplies positive evidence, even on identical audio.
		for (int i = 0; i < AUDIO_SECTOR_SIZE; ++i) {
			int clean = 0, value = -1;
			for (const auto& r : site.reads) {
				if (C2Sampling::Flagged(r.bitmap.data(), i)) continue;
				if (clean && value != r.audio[i] && !mismatch) {
					mismatch = true;
					mismatchLBA = site.lba;
				}
				value = r.audio[i];
				++clean;
			}
			for (const auto& r : site.reads) {
				if (!C2Sampling::Flagged(r.bitmap.data(), i)) continue;
				if (clean < 2 || value == r.audio[i]) ambiguous = true;
				else ++matched;
			}
		}
		for (const auto& r : site.reads) flagged += r.pointers > 0;
	}
};
}

OpticalDrive::C2Validation OpticalDrive::ValidateC2Accuracy(DiscInfo& disc, bool forRip) {
	if (g_interrupt.IsInterrupted()) return {};
	std::cout << (forRip ? "\n  Checking C2 for optional tie-breaking...\n" : "\n=== C2 Validation Test ===\n");
	DiscRot::AudioRanges programs;
	if (!C2Sampling::Programs(disc, programs) || programs.empty()) {
		std::cout << "  INCOMPLETE - No valid program audio in the selected session.\n";
		return { Status::Incomplete };
	}
	auto sites = Sites(programs);
	BalanceProbeEvidence evidence;
	// A rip keeps the tested read format for the subsequent votes. The
	// caller isolates its settings for the lifetime of the rip.
	ScopedBalanceReads monitor(m_drive, &evidence, !forRip);
	auto stopped = [&] { return g_interrupt.IsInterrupted() || evidence.mediumChanged; };
	std::optional<MediaIdentity> media;
	auto present = [&] {
		if (stopped()) return false;
		if (media ? m_drive.ReadMediaIdentity() != media : !m_drive.TestUnitReady())
			evidence.mediumChanged = true;
		return !stopped();
	};
	C2Validation result{Status::Incomplete};
	std::ostringstream report;
	auto measure = [&]() -> std::string {
		bool available = false;
		for (const auto& site : sites) {
			if (site.reserve) continue;
			if (!present()) return {};
			available = m_drive.CheckBalanceC2Support(site.lba, &evidence) &&
				m_drive.ActiveC2Mode() != C2Mode::NotSupported;
			if (available || stopped() || !evidence.ReadWarning()) break;
		}
		if (!present()) return {};
		if (!available) {
			if (evidence.ReadWarning()) return "C2 probe failed on audio. Check the disc and retry.";
			result.status = Status::Unavailable;
			return "The drive did not provide usable C2 pointers on audio.";
		}
		const auto required = DiscRot::EvictionSectors(Diagnostics::QualityScanBufferKB(m_drive));
		if (!required) return "Unknown drive buffer size. Independent reads could not be checked.";
		const auto space = C2Sampling::OutsideTargets(DiscRot::NormalizeAudioRanges(programs), sites,
			[](const Site& site) { return site.lba; });
		if (space.available < required) return "Too little unrelated program audio to clear the drive buffer.";

		ScopedDriveSpeed restore(m_drive);
		auto rate = [&]() -> WORD {
			WORD read = 0, write = 0;
			return !stopped() && m_drive.GetActualSpeed(read, write) &&
				read >= CD_SPEED_1X / 2 && read != CD_SPEED_MAX ? read : 0;
		};
		int pass = 0;
		for (int request : requests) {
			if (!present()) return {};
			const auto label = request ? std::to_string(request) + "x" : "Maximum";
			if (!forRip) std::cout << "  Pass " << ++pass << " of " << std::size(requests)
				<< "   " << label << " requested\n";
			if (stopped()) return {};
			if (!m_drive.RequestSpeed(request)) return "Drive rejected the " + label + " speed request.";
			evidence.audioPhase = BalanceProbeEvidence::Phase::Eviction;
			const auto faults = evidence.faults.size();
			const bool cleared = DiscRot::ReadEvictionSpace(space, required,
				[&](DWORD at, DWORD count, BYTE* data) {
					C2ReadTrace trace;
					return !stopped() && m_drive.ReadSectorsAudioOnly(at, count, data, &trace) &&
						(!trace.attempts || trace.Usable(0));
				}, stopped);
			evidence.audioPhase = BalanceProbeEvidence::Phase::Sweep;
			if (!cleared || faults != evidence.faults.size())
				return "Cache preparation failed. Independent reads could not be checked.";
			if (!present()) return {};

			WORD previous = rate();
			Diagnostics::HardwareSpeedEvidence speeds;
			for (int attempt = 0; attempt < 3 && !stopped(); ++attempt) {
				std::this_thread::sleep_for(std::chrono::milliseconds(60));
				const WORD current = rate();
				if (WithinSpeedTolerance(std::min(previous, current), std::max(previous, current))) {
					speeds.Record(true, previous);
					speeds.Record(true, current);
					break;
				}
				previous = current;
			}
			if (!speeds.Stable()) return "Could not confirm a stable speed for " + label + ".";
			bool useReserve = false;
			for (auto& site : sites) {
				if (site.reserve && !useReserve && site.reads.empty()) continue;
				if (!present()) return {};
				Sample sample;
				if (!m_drive.ReadCheckedC2(site.lba, sample.audio.data(), nullptr, sample.pointers, sample.bitmap.data()))
					return "Read failure or conflicting C2 data at LBA " + std::to_string(site.lba) + ".";
				if (!present()) return {};
				const WORD actual = rate();
				speeds.Record(actual != 0, actual);
				if (!speeds.Stable()) return "Unstable or missing speed readback for " + label + ".";
				site.slowest = std::min(site.slowest, actual);
				site.fastest = std::max(site.fastest, actual);
				site.reads.push_back(sample);
				useReserve = !site.reserve && site.reads.size() == 1 && sample.pointers > 0;
			}
			report << "    " << std::setw(8) << label << " requested    " << std::fixed << std::setprecision(1)
				<< double(speeds.minimumKB) / CD_SPEED_1X;
			if (speeds.minimumKB != speeds.maximumKB)
				report << " to " << double(speeds.maximumKB) / CD_SPEED_1X;
			report << "x reported\n";
		}
		return {};
	};

	std::string problem;
	{
		DriveDoorLockGuard lock(m_drive);
		if (!stopped()) media = m_drive.ReadMediaIdentity();
		if (disc.mediaIdentity && media != disc.mediaIdentity && !stopped()) evidence.mediumChanged = true;
		if (present()) problem = measure();
	}
	// Cleanup commands can deliver a pending medium change or cancellation.
	if (!present()) {
		if (evidence.mediumChanged) disc.mediaIdentity.reset();
		std::cout << (g_interrupt.IsInterrupted() ? "  C2 validation cancelled.\n" :
			"  INCOMPLETE - Disc changed or removed. Refresh the disc.\n");
		return {};
	}

	Findings findings;
	for (const auto& site : sites) findings.Inspect(site);
	if (problem.empty() && !findings.distinct) problem = "No distinct speeds confirmed at every sampled location.";
	if (problem.empty() && (evidence.mediumErrors || !evidence.faults.empty()))
		problem = "C2 probing encountered read errors. The drive's accuracy is unknown.";
	if (problem.empty() && (evidence.mmc.Mismatch() ||
		(evidence.blocks >= 0 && (evidence.blocks > 0) != (evidence.pointers > 0))))
		problem = "C2 counters disagreed during the support probe.";
	if (!forRip && findings.locations) {
		report << "  Sampled LBAs";
		for (const auto& site : sites) if (!site.reads.empty()) report << "  " << site.lba;
		report << "\n  Reads with C2 activity   " << findings.flagged << " of " << findings.reads << "\n";
	}
	if (evidence.pointers || evidence.blocks > 0)
		report << "  The capability probe also reported C2 activity.\n";
	if (!problem.empty()) {
		report << (result.status == Status::Unavailable ? "  UNAVAILABLE - " : "  INCOMPLETE - ") << problem << "\n";
	} else if (findings.mismatch) {
		result.status = Status::Mismatch;
		report << "  WARNING - Audio changed without matching C2 flags at LBA " << findings.mismatchLBA
			<< ". Verify by independent rereads.\n";
	} else if (findings.flagged || evidence.pointers) {
		result.status = Status::Activity;
		result.advisory = findings.matched && !findings.ambiguous;
		report << "  C2 ACTIVITY - The disc may have real read errors.\n"
			<< (result.advisory ? "  Flags matched changed bytes in these samples only.\n" :
				"  These samples cannot establish C2 accuracy.\n");
	} else {
		result.status = Status::Consistent;
		report << "  CONSISTENT - Sampled audio matched. No C2 errors were reported.\n"
			<< "  Error detection remains unverified on clean audio.\n";
	}
	if (g_interrupt.IsInterrupted()) return {};
	if (!forRip || !result.Completed()) std::cout << report.str();
	else if (result.status == Status::Activity)
		std::cout << "  C2 activity observed in the samples. Audio will be verified by rereading.\n";
	return result;
}
