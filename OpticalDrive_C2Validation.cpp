#define NOMINMAX
#include "DriveProfileLock.h"
#include "OpticalDrive.h"
#include "C2Sampling.h"
#include "ArtifactTransaction.h"
#include <fstream>
#include <cctype>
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
using QuickC2::Reporting;

// Never use the drive letter, disc identity or model alone. Encoding the
// exact fields keeps path separators and case folding out of the key.
std::string DeviceKey(const DriveCapabilities& caps) {
	std::string serial;
	for (unsigned char c : caps.serialNumber)
		if (std::isalnum(c)) serial += static_cast<char>(std::toupper(c));
	if (serial.size() < 4 || serial.find_first_not_of(serial.front()) == std::string::npos ||
		serial == "UNKNOWN" || serial == "NONE" || serial == "DEFAULT" || serial == "NOTAVAILABLE" ||
		serial == "SERIALNUMBER" || serial == "123456789" || serial == "1234567890" ||
		serial == "0123456789") return {};
	constexpr char hex[] = "0123456789abcdef";
	std::string key;
	for (const auto* field : {&caps.vendor, &caps.model, &caps.firmware, &caps.serialNumber}) {
		if (field->find_first_not_of(' ') == std::string::npos) return {};
		key += '-';
		for (unsigned char c : *field) {
			if (c < 32 || c > 126) return {};
			key += hex[c >> 4];
			key += hex[c & 15];
		}
	}
	return key.size() <= 200 ? key : std::string{};
}

std::filesystem::path ProfilePath(const std::string& identity, C2Mode method) {
	const char* format = method == C2Mode::PlextorD8 ? "d8" :
		method == C2Mode::ErrorBlock ? "mmc294" : "mmc296";
	const std::filesystem::path profiles(GetDriveCharacterizationProfilePath());
	return profiles.parent_path() / ("c2-v1-" + std::string(format) + identity + ".txt");
}

Reporting LoadProfile(const std::filesystem::path& path) {
	std::ifstream input(path);
	std::string line;
	if (std::getline(input, line) && input.peek() == EOF) {
		for (auto state : {Reporting::Confirmed, Reporting::Unreliable, Reporting::Active, Reporting::Inconclusive})
			if (line == QuickC2::Name(state)) return state;
	}
	return Reporting::Unknown;
}

bool SaveProfile(const std::filesystem::path& path, Reporting state) {
	ArtifactTransaction transaction(path);
	std::ofstream out(transaction.Stage(path));
	out << QuickC2::Name(state) << '\n';
	out.close();
	return out && !g_interrupt.IsInterrupted() && transaction.Commit();
}

// Each lookup sees the latest committed result, including updates from
// another open drive connection. A write re-reads under the same lock so
// a quiet test cannot overwrite a newer decisive comparison.
class ValidationProfile {
	Reporting& local;
	std::filesystem::path path;
	std::optional<DriveProfileLock> lock;
public:
	ValidationProfile(const std::string& identity, C2Mode method, Reporting& session)
		: local(session) {
		if (!identity.empty()) {
			path = ProfilePath(identity, method);
			lock.emplace();
		}
	}

	Reporting Read() const {
		if (!lock || local == Reporting::Unreliable) return local;
		if (!lock->Acquired()) return Reporting::Unknown;
		const auto saved = LoadProfile(path);
		return saved == Reporting::Unknown ? local : saved;
	}

	bool Store(Reporting state) {
		// Keep a failed write local, particularly a missed pointer that
		// must still override an older confirmation on this connection.
		const bool saved = lock && lock->Acquired() && SaveProfile(path, state);
		local = saved ? Reporting::Unknown : state;
		return saved || !lock;
	}
};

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
std::vector<Site> Sites(const DiscRot::AudioRanges& programs, const QuickC2::Evidence* scan) {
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
		DWORD primary = address(start + size / 2);
		// Keep one target per third. A flagged program sector is more
		// informative than an arbitrary midpoint. Never sample a pregap.
		if (scan) {
			const DWORD first = address(start), last = address(start + size - 1);
			for (const auto& e : scan->events) {
				if (e.lba > last) break;
				if (e.lba < first || !e.readable || !e.pointers || e.retryFault || e.trace.conflictingCounters) continue;
				if (std::any_of(programs.begin(), programs.end(), [&](const auto& span) {
					return e.lba >= span.first && e.lba <= span.second;
				})) {
					primary = e.lba;
					break;
				}
			}
		}
		sites.push_back({primary, false, {}});
		// Keep targets ordered for OutsideTargets, including a primary
		// near the end of its third.
		const DWORD reserve = (std::max)(primary, address(start + 3 * size / 4));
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

Reporting OpticalDrive::C2Profile(C2Mode method) {
	if (method == C2Mode::NotSupported) return Reporting::Unknown;
	if (m_c2History.session != m_drive.OpenSession()) {
		m_c2History = {};
		m_c2History.session = m_drive.OpenSession();
	}
	if (m_c2History.identity.empty()) {
		DriveCapabilities caps;
		if (m_drive.ReadDriveMetadata(caps)) m_c2History.identity = DeviceKey(caps);
	}
	return ValidationProfile(m_c2History.identity, method,
		m_c2History.results[static_cast<size_t>(method)]).Read();
}

void OpticalDrive::RememberC2(const C2Validation& result, QuickC2::Evidence* scan, bool forRip) {
	if (result.method == C2Mode::NotSupported || result.changedFormat ||
		m_drive.OpenSession() != m_c2History.session || g_interrupt.IsInterrupted()) return;
	const bool missed = result.status == Status::Mismatch;
	if (forRip && !missed) return; // Rip votes always use fresh evidence only.
	const auto comparison = missed ? Reporting::Unreliable :
		!result.Completed() ? Reporting::Unknown :
		result.advisory ? Reporting::Confirmed :
		result.status == Status::Activity ? Reporting::Active : Reporting::Inconclusive;
	if (scan) scan->comparison = comparison;
	// Pointers observed outside the comparison establish activity, never
	// accuracy. Keep their counts separate from the validation reads.
	auto fresh = comparison;
	if (scan && (fresh == Reporting::Inconclusive || fresh == Reporting::Unknown) &&
		scan->HasActivity() && !scan->validationFault)
		fresh = Reporting::Active;
	if (fresh == Reporting::Unknown) return;

	const bool sessionOnly = m_c2History.identity.empty();
	bool keep = false, failed = false;
	Reporting effective = fresh;
	{
		ValidationProfile profile(m_c2History.identity, result.method,
			m_c2History.results[static_cast<size_t>(result.method)]);
		const auto prior = profile.Read();
		// Retain stronger evidence across clean or ambiguous retests.
		keep = (comparison == Reporting::Inconclusive && prior == Reporting::Active) ||
			((fresh == Reporting::Active || fresh == Reporting::Inconclusive) &&
				(prior == Reporting::Confirmed || prior == Reporting::Unreliable));
		if (keep) effective = prior;
		else failed = !profile.Store(fresh);
	}
	if (scan) {
		scan->validation = effective;
		scan->reused = keep;
		if (failed || sessionOnly) {
			if (!scan->validationNote.empty()) scan->validationNote += " ";
			scan->validationNote += failed ? "Could not save validation beyond this connection." :
				"No unique drive ID. Reuse is limited to this connection.";
		}
	} else if (!forRip) {
		std::cout << "  Drive C2 reporting  " << QuickC2::Name(fresh) << '\n';
		if (keep)
			std::cout << "  Prior evidence retained for this method: " << QuickC2::Name(effective) << ".\n";
		if (sessionOnly) std::cout << "  No unique drive ID. Reuse is limited to this connection.\n";
		else if (!failed && !keep) std::cout << "  Saved for C2 Error Scan and BLER Scan on this drive and read method.\n";
	}
	if (!scan && failed) std::cout << "  Could not save validation beyond this connection.\n";
}

OpticalDrive::C2Validation OpticalDrive::ValidateC2Accuracy(DiscInfo& disc, bool forRip) {
	auto result = MeasureC2(disc, forRip, nullptr, disc.mediaIdentity);
	if (result.mediumChanged) disc.mediaIdentity.reset();
	RememberC2(result, nullptr, forRip);
	return result;
}

bool OpticalDrive::CheckScanReporting(const DiscInfo& disc, QuickC2::Evidence& scan,
	Diagnostics::QualityMedium& medium, BalanceProbeEvidence& evidence) {
	if (!scan.readable || scan.changedFormat || scan.conflicts || scan.ProbeConflict()) return true;
	scan.validationFault = scan.probe.mediumErrors || !scan.probe.faults.empty();
	const auto prior = C2Profile(m_drive.ActiveC2Mode());
	if (g_interrupt.IsInterrupted() || !medium.Check(m_drive, evidence)) return false;
	if (prior == Reporting::Unreliable ||
		(prior == Reporting::Confirmed && !scan.validationFault) ||
		((prior == Reporting::Active || prior == Reporting::Inconclusive) && !scan.HasActivity())) {
		scan.validation = prior;
		scan.reused = true;
		return true;
	}
	std::cout << "  Checking C2 reporting with independent sample reads...\n";
	scan.tested = true;
	const auto validation = MeasureC2(disc, false, &scan, medium.expected);
	evidence.mediumChanged |= validation.mediumChanged;
	if (validation.status == Status::Aborted || g_interrupt.IsInterrupted() ||
		!medium.Check(m_drive, evidence)) return false;
	RememberC2(validation, &scan);
	return true;
}

OpticalDrive::C2Validation OpticalDrive::MeasureC2(const DiscInfo& disc, bool forRip,
	QuickC2::Evidence* scan, const std::optional<MediaIdentity>& expected) {
	if (g_interrupt.IsInterrupted()) return {};
	if (!scan) std::cout << (forRip ? "\n  Checking C2 for optional tie-breaking...\n" : "\n=== C2 Validation Test ===\n");
	DiscRot::AudioRanges programs;
	if (!C2Sampling::Programs(disc, programs) || programs.empty()) {
		if (scan) scan->validationNote = "No program audio available for validation.";
		else std::cout << "  INCOMPLETE - No valid program audio in the selected session.\n";
		return { Status::Incomplete };
	}
	auto sites = Sites(programs, scan);
	// Automatic validation uses the sweep's actual capability probe,
	// including failures before the successful retry. Do not probe twice.
	BalanceProbeEvidence evidence = scan ? scan->probe : BalanceProbeEvidence{};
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
	// A recovered read can still match a changed audio byte. Retain its
	// evidence for drive validation but withhold the scan's overall grade.
	auto recordValidation = [&](DWORD lba, DWORD count, const C2ReadTrace& trace, bool fault) {
		if (!scan || (!fault && !trace.Recovered())) return;
		auto& event = scan->validationEvents.emplace_back();
		event.lba = lba;
		event.sectors = count;
		event.trace = trace;
		scan->validationFault |= fault;
	};
	auto measure = [&]() -> std::string {
		// The sector sweep has already negotiated the method on this disc.
		bool available = scan && m_drive.ActiveC2Mode() != C2Mode::NotSupported;
		if (!scan) {
			for (const auto& site : sites) {
				if (site.reserve) continue;
				if (!present()) return {};
				available = m_drive.CheckBalanceC2Support(site.lba, &evidence) &&
					m_drive.ActiveC2Mode() != C2Mode::NotSupported;
				if (available || stopped() || !evidence.ReadWarning()) break;
			}
		}
		if (!present()) return {};
		if (!available) {
			if (evidence.ReadWarning()) return "C2 probe failed on audio. Check the disc and retry.";
			result.status = Status::Unavailable;
			return "The drive did not provide usable C2 pointers on audio.";
		}
		result.method = m_drive.ActiveC2Mode();
		if (!scan) {
			C2Profile(result.method);
			if (!present()) return {};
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
			if (!forRip && !scan) std::cout << "  Pass " << ++pass << " of " << std::size(requests)
				<< "   " << label << " requested\n";
			if (stopped()) return {};
			if (!m_drive.RequestSpeed(request)) return "Drive rejected the " + label + " speed request.";
			evidence.audioPhase = BalanceProbeEvidence::Phase::Eviction;
			const auto faults = evidence.faults.size();
			const bool cleared = DiscRot::ReadEvictionSpace(space, required,
				[&](DWORD at, DWORD count, BYTE* data) {
					C2ReadTrace trace;
					if (stopped()) return false;
					const bool valid = m_drive.ReadSectorsAudioOnly(at, count, data, &trace) &&
						(!trace.attempts || trace.Usable(0));
					recordValidation(at, count, trace, !valid);
					return valid;
				}, stopped);
			evidence.audioPhase = BalanceProbeEvidence::Phase::Sweep;
			if (!cleared || faults != evidence.faults.size()) {
				if (scan) scan->validationFault = true;
				return "Cache preparation failed. Independent reads could not be checked.";
			}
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
				C2ReadTrace trace;
				const bool valid = m_drive.ReadCheckedC2(site.lba, sample.audio.data(), nullptr,
					sample.pointers, sample.bitmap.data(), &trace);
				result.changedFormat |= trace.ChangedFormat() || m_drive.ActiveC2Mode() != result.method;
				recordValidation(site.lba, 1, trace, !valid || trace.ChangedFormat());
				if (!valid)
					return "Read failure or conflicting C2 data at LBA " + std::to_string(site.lba) + ".";
				if (!present()) return {};
				const WORD actual = rate();
				speeds.Record(actual != 0, actual);
				// A failed speed readback prevents confirmation, but cannot
				// erase a disagreement in a valid, independently read byte.
				site.reads.push_back(sample);
				if (!speeds.Stable()) return "Unstable or missing speed readback for " + label + ".";
				site.slowest = std::min(site.slowest, actual);
				site.fastest = std::max(site.fastest, actual);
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
		if (expected && media != expected && !stopped()) evidence.mediumChanged = true;
		if (present()) problem = measure();
	}
	// Cleanup commands can deliver a pending medium change or cancellation.
	if (!present()) {
		result.status = Status::Aborted;
		result.mediumChanged = evidence.mediumChanged;
		if (!scan) std::cout << (g_interrupt.IsInterrupted() ? "  C2 validation cancelled.\n" :
			"  INCOMPLETE - Disc changed or removed. Refresh the disc.\n");
		return result;
	}

	Findings findings;
	for (const auto& site : sites) findings.Inspect(site);
	if (problem.empty() && !findings.distinct) problem = "The drive did not report two distinct speeds at each sample.";
	if (problem.empty() && (evidence.mediumErrors || !evidence.faults.empty()))
		problem = "C2 probing encountered read errors. The drive's accuracy is unknown.";
	if (problem.empty() && (evidence.mmc.Mismatch() ||
		(evidence.blocks >= 0 && (evidence.blocks > 0) != (evidence.pointers > 0))))
		problem = "C2 counters disagreed during the support probe.";
	if (!forRip && !scan && findings.locations) {
		report << "  Sampled LBAs";
		for (const auto& site : sites) if (!site.reads.empty()) report << "  " << site.lba;
		report << "\n  Reads with C2 activity   " << findings.flagged << " of " << findings.reads << "\n";
	}
	if (evidence.pointers || evidence.blocks > 0)
		report << "  The capability probe also reported C2 activity.\n";
	if (!problem.empty()) {
		report << (result.status == Status::Unavailable ? "  UNAVAILABLE - " : "  INCOMPLETE - ") << problem << "\n";
	}
	// A valid unflagged change disproves detection even when a later
	// failure or a fixed speed prevents a positive validation.
	if (findings.mismatch && !result.changedFormat) {
		result.status = Status::Mismatch;
		report << "  WARNING - Audio changed without matching C2 flags at LBA " << findings.mismatchLBA
			<< ". Verify by independent rereads.\n";
	} else if (problem.empty() && (findings.flagged || evidence.pointers)) {
		result.status = Status::Activity;
		result.advisory = !result.changedFormat && findings.matched && !findings.ambiguous;
		report << "  C2 ACTIVITY - The disc may have real read errors.\n"
			<< (result.advisory ? "  Flags matched changed bytes in these samples only.\n" :
				"  These samples cannot establish C2 accuracy.\n");
	} else if (problem.empty()) {
		result.status = Status::Consistent;
		report << "  CONSISTENT - Sampled audio matched. No C2 pointers were reported.\n"
			<< "  Error detection remains unverified on clean audio.\n";
	}
	if (g_interrupt.IsInterrupted()) return {};
	if (scan) {
		if (result.changedFormat) {
			scan->validationFault = true;
			scan->validationNote = "The validation reads switched C2 formats.";
		} else {
			scan->validationPointers = findings.flagged > 0;
			if (findings.mismatch) scan->validationNote =
				"Unflagged audio change at LBA " + std::to_string(findings.mismatchLBA) + ".";
			if (!problem.empty()) {
				if (!scan->validationNote.empty()) scan->validationNote += " ";
				scan->validationNote += "Validation incomplete. " + problem;
			}
		}
		return result;
	}
	if (!forRip && result.changedFormat)
		report << "  C2 format changed during validation. This result will not be reused.\n";
	if (!forRip || !result.Completed()) std::cout << report.str();
	else if (result.status == Status::Activity)
		std::cout << "  C2 activity observed in the samples. Audio will be verified by rereading.\n";
	return result;
}
