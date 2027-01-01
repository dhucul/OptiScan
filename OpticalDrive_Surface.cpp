#define NOMINMAX
#include "OpticalDrive.h"
#include "BuildInfo.h"
#include "LeadAreaToc.h"
#include "GuiSink.h"
#include "SurfaceMapPlot.h"
#include "ArtifactTransaction.h"
#include "InterruptHandler.h"
#include "PioneerVendor.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <iomanip>
#include <locale>
#include <map>
#include <optional>
#include <sstream>
#include <string_view>
#include <vector>

// ============================================================================
// Surface Mapping & Lead Area Checks
// ============================================================================

// A command accepted outside the program area can be unusable for ordinary
// audio. Scope discovery to the whole diagnostic and each overread separately.
class ScopedLeadAreaReadForm {
	ScsiDrive& drive;
	const uint64_t session;
	const C2Mode mode;
	const BYTE sectorType, mainChannel;
	const bool discovered, probed, c1;
	size_t next = 0;
public:
	explicit ScopedLeadAreaReadForm(ScsiDrive& d)
		: drive(d), session(d.m_openSession), mode(d.m_c2Mode),
		  sectorType(d.m_cddaSectorType), mainChannel(d.m_cddaMainChannelFlags),
		  discovered(d.m_cddaFormDiscovered), probed(d.m_cddaReadFormProbed),
		  c1(d.m_c1BlockErrorsAvailable) {}
	ScopedLeadAreaReadForm(const ScopedLeadAreaReadForm&) = delete;
	ScopedLeadAreaReadForm& operator=(const ScopedLeadAreaReadForm&) = delete;
	~ScopedLeadAreaReadForm() {
		if (drive.m_openSession != session) return;
		drive.m_cddaSectorType = sectorType;
		drive.m_cddaMainChannelFlags = mainChannel;
		drive.m_cddaFormDiscovered = discovered;
		drive.m_cddaReadFormProbed = probed;
		if (drive.m_c2Functional) {
			drive.m_c2Mode = mode;
			drive.m_c1BlockErrorsAvailable = c1;
		}
	}

	// Keep the first working form for this boundary. Reuse the traced C2
	// reader for both pointer layouts, exact lengths and counter validation.
	bool NextMmc() {
		struct Form { BYTE type, channel; C2Mode method; };
		static constexpr Form forms[] = {
			{4,0x10,C2Mode::ErrorBlock}, {0,0x10,C2Mode::ErrorBlock},
			{4,0xf8,C2Mode::ErrorBlock}, {0,0xf8,C2Mode::ErrorBlock},
			{4,0x10,C2Mode::ErrorPointers}, {0,0x10,C2Mode::ErrorPointers},
			{4,0xf8,C2Mode::ErrorPointers}, {0,0xf8,C2Mode::ErrorPointers}
		};
		while (next < std::size(forms)) {
			const auto& f = forms[next++];
			if (f.method == mode && f.type == sectorType && f.channel == mainChannel) continue;
			drive.m_c2Mode = f.method;
			drive.m_c1BlockErrorsAvailable = false;
			drive.m_cddaSectorType = f.type;
			drive.m_cddaMainChannelFlags = f.channel;
			drive.m_cddaReadFormProbed = drive.m_cddaFormDiscovered = true;
			return true;
		}
		return false;
	}
};

namespace {
constexpr int kBoundarySectors = 150;

struct BoundaryRange {
	int first, last; // inclusive, signed for pre-program LBAs
	int Size() const { return last - first + 1; }
};

// Stop at data tracks and session gaps, even on discs with very little audio.
// Validate the entire layout before sending a capability probe to the drive.
bool PlanAudioBoundaries(const DiscInfo& disc, BoundaryRange& inner, BoundaryRange& outer) {
	if (!disc.leadOutLBA || disc.leadOutLBA > 450000) return false;
	std::vector<BoundaryRange> audio;
	DWORD next = 0;
	for (const auto& t : disc.tracks) {
		DWORD first = t.startLBA;
		if (t.isAudio) {
			if (t.trackNumber == 1) first = 0;
			else if (t.pregapLBA) first = t.pregapLBA;
		}
		if (first < next || first > t.startLBA || t.startLBA > t.endLBA ||
			t.endLBA >= disc.leadOutLBA) return false;
		next = t.endLBA + 1;
		if (!t.isAudio) continue;
		if (!audio.empty() && audio.back().last + 1 == static_cast<int>(first))
			audio.back().last = static_cast<int>(t.endLBA);
		else
			audio.push_back({static_cast<int>(first), static_cast<int>(t.endLBA)});
	}
	if (audio.empty()) return false;
	inner = audio.front();
	outer = audio.back();
	inner.last = std::min(inner.last, inner.first + kBoundarySectors - 1);
	outer.first = std::max(outer.first, outer.last - kBoundarySectors + 1);
	return true;
}

struct BoundaryReading {
	bool read = false, pointers = false, blocks = false, conflict = false;
	bool unavailable = false, failedCommand = false;
	BYTE rejection = 0;
};

bool RejectedBoundaryRead(BYTE sense, BYTE code) {
	return sense == 5 && (code == 0x20 || code == 0x21 || code == 0x24 || code == 0x64);
}

// READ CD at a lead-out can require the user-data-only form used by
// TestOverread, even if program sectors accepted 0xF8. Keep negotiation
// local so the probe never changes the drive's normal CD-DA read form.
struct PlainLeadOutReader {
	size_t form = 0;
	BoundaryReading Read(ScsiDrive& drive, DWORD lba, BYTE* buf, const BalanceProbeEvidence& evidence) {
		static constexpr BYTE forms[][2] = {{4,0x10}, {0,0x10}, {4,0xf8}, {0,0xf8}};
		for (;;) {
			// A rejected form says nothing about the next transfer at this LBA.
			BoundaryReading sample;
			BYTE cdb[12] = {SCSI_READ_CD, forms[form][0], BYTE(lba >> 24), BYTE(lba >> 16),
				BYTE(lba >> 8), BYTE(lba), 0, 0, 1, forms[form][1], 0, 0};
			BYTE key = 0, asc = 0, ascq = 0;
			DWORD got = 0;
			if (drive.SendSCSIWithSense(cdb, 12, buf, AUDIO_SECTOR_SIZE,
				&key, &asc, &ascq, true, 10, &got)) {
				sample.read = got == AUDIO_SECTOR_SIZE;
				return sample;
			}
			sample.unavailable = RejectedBoundaryRead(key, asc);
			// Retry only a rejected field or track mode. An out-of-range
			// address ends the sweep, and a medium error remains a failure.
			if (!sample.unavailable || (asc != 0x24 && asc != 0x64) ||
				form + 1 == std::size(forms) || evidence.mediumChanged || g_interrupt.IsInterrupted())
				return sample;
			++form;
		}
	}
};

BoundaryReading ReadBoundarySector(ScsiDrive& drive, int lba, BYTE* buf, bool optional) {
	C2ReadTrace trace;
	C2ReadOptions options;
	options.trace = &trace;
	BYTE key = 0, asc = 0;
	int pointers = 0;
	const bool ok = drive.ReadSectorWithC2Ex(static_cast<DWORD>(lba), buf, nullptr,
		pointers, nullptr, options, &key, &asc);
	BoundaryReading sample;
	sample.read = ok && trace.lastSuccess >= 0;
	sample.conflict = trace.conflictingCounters;
	for (int i = 0; i < trace.attempts; ++i) {
		const auto& cmd = trace.commands[i];
		if (!cmd.ok) {
			if (cmd.shortTransfer || !RejectedBoundaryRead(cmd.key, cmd.asc)) sample.failedCommand = true;
			continue;
		}
		// A successful alternate form must not erase the first response.
		// Count each affected sector only once, even with multiple replies.
		sample.pointers |= cmd.pointers > 0;
		sample.blocks |= cmd.blocks > 0;
	}
	sample.unavailable = optional && !ok && RejectedBoundaryRead(key, asc) && !sample.failedCommand;
	if (sample.unavailable) sample.rejection = asc;
	return sample;
}

struct BoundaryCounts {
	int read = 0, failed = 0, pointers = 0, blocks = 0, conflicts = 0;
	int firstFailure = 0, recovered = 0, firstRecovered = 0;
	bool ReadProblem() const { return failed || recovered; }
	void Add(const BoundaryReading& sample, int lba) {
		if (sample.read) {
			++read;
			if (sample.failedCommand) {
				if (!recovered) firstRecovered = lba;
				++recovered;
			}
		} else if (!sample.unavailable) {
			if (!failed) firstFailure = lba;
			++failed;
		}
		pointers += sample.pointers;
		blocks += sample.blocks;
		conflicts += sample.conflict;
	}
	bool Activity() const { return pointers || blocks || conflicts; }
	// Keep column formatting local. The GUI also uses the leading tag for colour.
	static void Row(const char* status, const char* area, const std::string& lbas,
		const std::string& sectors, const std::string& c2) {
		std::ostringstream row;
		row << "  " << std::left << std::setw(8) << status << std::setw(14) << area
			<< std::setw(19) << lbas << std::right << std::setw(8) << sectors
			<< std::setw(18) << c2 << "\n";
		std::cout << row.str();
	}
	void Print(const char* label, BoundaryRange range, int audioOnly = 0, bool optional = false) const {
		const int measured = read - audioOnly;
		const char* status = ReadProblem() && !optional ? "[FAIL]" : (ReadProblem() || Activity()) ? "[WARN]" :
			(audioOnly || read < range.Size()) ? "[INFO]" : "[OK]";
		Row(status, label, std::to_string(range.first) + " to " + std::to_string(range.last),
			std::to_string(read) + "/" + std::to_string(range.Size()),
			measured ? std::to_string(pointers) + " of " + std::to_string(measured) : "Not measured");
	}
	void Details(const char* label) const {
		if (blocks) std::cout << "  [WARN] " << label << " - " << blocks
			<< (blocks == 1 ? " sector" : " sectors") << " with D8 C2 block activity.\n";
		if (conflicts) std::cout << "  [WARN] " << label << " - " << conflicts
			<< (conflicts == 1 ? " sector" : " sectors") << " with conflicting C2 counters.\n";
	}
};
}

OpticalDrive::LeadAreaResult OpticalDrive::CheckLeadAreas(DiscInfo& disc, int scanSpeed) {
	std::cout << "\n=== Lead Area Check ===\n";
	BoundaryRange inner{}, outer{};
	if (!PlanAudioBoundaries(disc, inner, outer)) {
		std::cout << "  [WARN] INCOMPLETE - No valid audio boundaries in the track layout.\n";
		return LeadAreaResult::Failed;
	}

	auto cancelled = [] { return g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey(); };
	if (cancelled()) return LeadAreaResult::Failed;
	BalanceProbeEvidence evidence;
	ScopedBalanceReads monitor(m_drive, &evidence);
	ScopedLeadAreaReadForm originalForm(m_drive);
	DriveDoorLockGuard doorLock(m_drive);
	const auto media = m_drive.ReadMediaIdentity();
	auto stopped = [&](bool verifyMedia = false) {
		if (evidence.mediumChanged || (disc.mediaIdentity && disc.mediaIdentity != media) ||
			(verifyMedia && !cancelled() && (media ? m_drive.ReadMediaIdentity() != media : !m_drive.TestUnitReady()))) {
			disc.mediaIdentity.reset();
			std::cout << "  [WARN] INCOMPLETE - Disc changed, was removed or is no longer ready. Refresh the disc.\n";
			return true;
		}
		if (!cancelled()) return false;
		std::cout << "Lead area check cancelled.\n";
		return true;
	};
	if (stopped(!media)) return LeadAreaResult::Failed;

	// Full TOC is a separate read of the lead-in Q descriptors. Never use
	// program-area C2, or a negative-LBA audio read, as proof of TOC integrity.
	using LeadArea::TocState;
	const auto toc = LeadArea::ReadFullToc(m_drive, disc);
	if (stopped(true)) return LeadAreaResult::Failed;
	if (toc.state == TocState::Invalid) {
		std::cout << "  [WARN] INCOMPLETE - Lead-in TOC validation failed.\n"
			<< "  [FAIL] " << toc.detail << ".\n  No sectors were sampled.\n";
		return LeadAreaResult::Failed;
	}
	const bool matched = toc.state == TocState::Matched;
	const auto audio = std::find_if(disc.tracks.rbegin(), disc.tracks.rend(),
		[](const TrackInfo& track) { return track.isAudio; });
	std::optional<BoundaryRange> leadOut;
	std::string skipped;
	if (audio == disc.tracks.rbegin()) {
		// Format 0 AA describes the final session only. A validated format 2
		// already provided its A2 and matched it to the scanned lead-out.
		if (!matched) {
			const auto end = LeadArea::CheckDiscEnd(m_drive, disc);
			if (stopped(true)) return LeadAreaResult::Failed;
			if (end.state == TocState::Invalid || end.state == TocState::ReadFailure) {
				std::cout << "  [WARN] INCOMPLETE - Could not confirm the lead-out.\n"
					<< "  [INFO] Lead-in TOC unverified. " << toc.detail << ".\n"
					<< "  [FAIL] " << end.detail << ".\n";
				return LeadAreaResult::Failed;
			}
			if (end.state == TocState::Unsupported) skipped = end.detail;
		}
		if (skipped.empty()) {
			const int first = static_cast<int>(disc.leadOutLBA);
			leadOut = BoundaryRange{first, first + kBoundarySectors - 1};
		}
	} else {
		// Enhanced CDs can have a separate audio session before a data session.
		// Only use the confirmed audio A2, and never cross into the next track.
		const auto& next = *audio.base();
		if (matched && next.session != audio->session && audio->endLBA + 1 < next.startLBA) {
			const int first = static_cast<int>(audio->endLBA + 1);
			leadOut = BoundaryRange{first, std::min(first + kBoundarySectors,
				static_cast<int>(next.startLBA)) - 1};
		} else skipped = "No verified CD-DA lead-out before the data tracks";
	}

	// A medium error at the first sector says nothing about drive capability.
	// Only retry a failed media probe, at distinct positions inside audio.
	bool supported = false;
	const int candidates[] = {inner.first, inner.last,
		outer.last == inner.last ? (inner.first + inner.last) / 2 : outer.last};
	for (auto at = std::begin(candidates); at != std::end(candidates); ++at) {
		if (std::find(std::begin(candidates), at, *at) != at) continue;
		const int errors = evidence.mediumErrors;
		const size_t faults = evidence.faults.size();
		evidence.lba = *at;
		supported = m_drive.CheckBalanceC2Support(*at, &evidence) &&
			m_drive.ActiveC2Mode() != C2Mode::NotSupported;
		if (stopped(true)) return LeadAreaResult::Failed;
		if (supported || (evidence.mediumErrors == errors && evidence.faults.size() == faults)) break;
		std::cout << "  [WARN] C2 probe failed at audio LBA " << *at
			<< (evidence.mediumErrors > errors ? " (medium error).\n" : " (command failure).\n");
	}
	const bool probeMediumError = evidence.mediumErrors != 0;
	constexpr BoundaryRange pre{-kBoundarySectors, -1};
	const bool tryPre = inner.first == 0;
	BoundaryCounts negative, start, end, overread;
	int audioOnly = 0;
	{
		ScopedDriveSpeed restoreSpeed(m_drive);
		m_drive.SetSpeed(scanSpeed);
		if (stopped()) return LeadAreaResult::Failed;
		std::array<BYTE, AUDIO_SECTOR_SIZE> buf{};
		auto overreadC2 = [&](int lba, ScopedLeadAreaReadForm& form, BoundaryReading& sample) {
			for (;;) {
				if (stopped()) return false;
				sample = ReadBoundarySector(m_drive, lba, buf.data(), true);
				if (stopped(!sample.read || sample.failedCommand)) return false;
				// Never retry or downgrade a medium error or a short transfer.
				if (!sample.unavailable) return true;
				// An out-of-range address ends a negative sweep. A vendor
				// command may still be rejected where standard MMC works.
				if (lba < 0 && sample.rejection == 0x21 &&
					m_drive.ActiveC2Mode() != C2Mode::PlextorD8) return true;
				if (!form.NextMmc()) return true;
			}
		};
		// Short discs can have overlapping windows. Reuse the actual result,
		// including failures, so both boundaries describe the same observation.
		std::map<int, BoundaryReading> readings;
		auto scan = [&](BoundaryRange range, BoundaryCounts& counts) {
			for (int lba = range.first; lba <= range.last; ++lba) {
				if (stopped()) return false;
				auto [it, fresh] = readings.try_emplace(lba);
				auto& sample = it->second;
				if (fresh) {
					sample = ReadBoundarySector(m_drive, lba, buf.data(), false);
					if (stopped(!sample.read || sample.failedCommand)) return false;
				}
				counts.Add(sample, lba);
			}
			return true;
		};
		if (supported) {
			if (tryPre) {
				ScopedLeadAreaReadForm preForm(m_drive);
				// Work outwards so drives exposing only the last few negative
				// addresses contribute their measurements before the proxy.
				for (int lba = pre.last; lba >= pre.first; --lba) {
					BoundaryReading sample;
					if (!overreadC2(lba, preForm, sample)) return LeadAreaResult::Failed;
					negative.Add(sample, lba);
					if (!sample.read) break;
				}
			}
			if (negative.read != pre.Size() && !scan(inner, start)) return LeadAreaResult::Failed;
			if (!scan(outer, end)) return LeadAreaResult::Failed;
		}

		if (leadOut) {
			if (stopped(true)) return LeadAreaResult::Failed;
			bool useC2 = supported;
			ScopedLeadAreaReadForm leadOutForm(m_drive);
			PlainLeadOutReader plain;
			for (int lba = leadOut->first; lba <= leadOut->last; ++lba) {
				if (stopped()) return LeadAreaResult::Failed;
				BoundaryReading sample;
				if (useC2) {
					if (!overreadC2(lba, leadOutForm, sample)) return LeadAreaResult::Failed;
					if (sample.unavailable) useC2 = false;
				}
				if (!useC2) {
					sample = plain.Read(m_drive, lba, buf.data(), evidence);
					if (stopped(!sample.read || sample.failedCommand)) return LeadAreaResult::Failed;
				}
				overread.Add(sample, lba);
				if (!sample.read) break;
				if (!useC2) ++audioOnly;
			}
		}
	}

	// Include cancellation or a media change during the last read or speed
	// restoration. Never publish an apparently clean result for a stale TOC.
	if (stopped(true)) return LeadAreaResult::Failed;
	const bool probeConflict = evidence.mmc.Mismatch() ||
		(evidence.blocks >= 0 && (evidence.pointers > 0) != (evidence.blocks > 0));
	const bool conflict = probeConflict || negative.conflicts || start.conflicts || end.conflicts || overread.conflicts;
	// The overreads are optional. The audio probe and every required audio
	// sample must still succeed, including the fallback at the inner edge.
	const bool useInner = supported && negative.read != pre.Size();
	// Some drives reject the CD-DA sector type and accept the alternate form.
	// Excuse only command negotiation at the LBA where support was established.
	// Never discard short transfers, medium errors or faults at earlier LBAs.
	const auto negotiated = std::count_if(evidence.faults.begin(), evidence.faults.end(),
		[&](const BalanceProbeEvidence::Fault& fault) {
			using Phase = BalanceProbeEvidence::Phase;
			return supported && fault.at == evidence.lba && !fault.shortTransfer &&
				(fault.phase == Phase::AudioForm || fault.phase == Phase::C2) &&
				fault.key == 5 && fault.asc == 0x64 && fault.ascq == 0;
		});
	const auto probeFailures = evidence.faults.size() - negotiated;
	const bool probeFailed = evidence.mediumErrors || probeFailures;
	const bool complete = supported && !probeFailed && !conflict && toc.state != TocState::ReadFailure &&
		!start.ReadProblem() && !end.ReadProblem() && (!useInner || start.read == inner.Size()) && end.read == outer.Size();
	const bool optionalProblem = negative.ReadProblem() || overread.ReadProblem();
	const bool probeActivity = evidence.pointers || evidence.blocks > 0 || probeConflict;
	const bool activity = negative.Activity() || start.Activity() || end.Activity() || overread.Activity() || probeActivity;
	const bool showLeadOut = leadOut && (overread.read || overread.failed);

	std::cout << "\n--- Lead Area Results ---\n";
	if (!complete || optionalProblem) {
		bool first = !complete;
		auto issue = [&]() -> std::ostream& {
			std::cout << (first ? "  [WARN] INCOMPLETE - " : "  [WARN] ");
			first = false;
			return std::cout;
		};
		auto reportReads = [&](const char* area, const BoundaryCounts& counts) {
			if (counts.failed) {
				issue() << area << " read failed at LBA " << counts.firstFailure;
				if (counts.failed > 1) std::cout << " (" << counts.failed << " sectors affected)";
				std::cout << ".\n";
			}
			if (counts.recovered) {
				issue() << area << " read recovered at LBA " << counts.firstRecovered
					<< ". One command failed, another returned the sector.";
				if (counts.recovered > 1) std::cout << " " << counts.recovered << " sectors recovered.";
				std::cout << "\n";
			}
		};
		if (conflict) issue() << "C2 counters disagree. Results are uncertain.\n";
		if (probeFailed) issue() << "C2 probing encountered an audio read failure.\n";
		reportReads("Inner audio", start);
		reportReads("Outer audio", end);
		if (toc.state == TocState::ReadFailure) issue() << toc.detail << ".\n";
		if (!supported) issue() << "C2 measurement unavailable at audio LBA " << evidence.lba << ".\n";
		reportReads("Pre-program", negative);
		reportReads("Lead-out", overread);
	}
	if (activity && !conflict)
		std::cout << "  [WARN] C2 activity detected. Cause unknown.\n";
	else if (complete && !optionalProblem)
		std::cout << "  [OK]   No C2 activity reported in the measured sectors.\n";
	if (negotiated)
		std::cout << "  [INFO] The drive accepted an alternate read format at audio LBA " << evidence.lba << ".\n";

	if (matched)
		std::cout << "  [OK]   Lead-in TOC matches the scanned layout (" << toc.detail << ").\n";
	else if (toc.state == TocState::Unsupported)
		std::cout << "  [INFO] Lead-in TOC unverified. " << toc.detail << ".\n";
	if (!leadOut)
		std::cout << "  [INFO] Lead-out unverified. " << skipped << ".\n";
	else if (!showLeadOut)
		std::cout << "  [INFO] Lead-out unverified. Drive rejected overread at LBA " << leadOut->first << ".\n";

	if (supported || showLeadOut) {
		std::cout << "\n";
		BoundaryCounts::Row("Status", "Area", "Target LBAs", "Read", "With C2 pointers");
		if (negative.read || negative.failed) negative.Print("Pre-program", pre, 0, true);
		if (useInner) start.Print("Inner audio", inner);
		if (supported) end.Print("Outer audio", outer);
		if (showLeadOut) overread.Print("Lead-out", *leadOut, audioOnly, true);
		std::cout << "\n";
	}

	negative.Details("Pre-program");
	start.Details("Inner audio");
	end.Details("Outer audio");
	overread.Details("Lead-out");
	if (useInner && tryPre) {
		if (!negative.failed)
			std::cout << "  [INFO] Pre-program overread stopped at LBA " << pre.last - negative.read << ".\n";
		std::cout << "  [INFO] Inner audio was sampled as a fallback for the pre-program area.\n";
	}
	if (useInner && inner.last >= outer.first)
		std::cout << "  [INFO] Both samples share " << inner.last - outer.first + 1 << " sectors, read once.\n";
	if (audioOnly)
		std::cout << "  [INFO] " << audioOnly << (audioOnly == 1 ? " lead-out sector was" : " lead-out sectors were")
			<< " checked for readability only.\n";
	if (showLeadOut && overread.read < leadOut->Size() && !overread.failed)
		std::cout << "  [INFO] Lead-out sampling stopped at LBA " << leadOut->first + overread.read << ".\n";
	if (probeFailed || probeActivity) {
		std::cout << "  [WARN] C2 probe totals (last LBA " << evidence.lba << ")\n"
			<< "         " << evidence.pointers << (evidence.pointers == 1 ? " pointer" : " pointers");
		if (evidence.blocks >= 0) std::cout << ", " << evidence.blocks << (evidence.blocks == 1 ? " D8 block" : " D8 blocks");
		std::cout << ", " << evidence.mediumErrors << (evidence.mediumErrors == 1 ? " medium error, " : " medium errors, ")
			<< probeFailures << (probeFailures == 1 ? " other failed command.\n" : " other failed commands.\n");
	}
	std::cout << "  Only the drive-reported TOC and sampled sectors were checked.\n";
	// Optional overreads do not measure the recorded program.
	auto advice = start.ReadProblem() || end.ReadProblem() || probeMediumError ? DiscAdvice::CheckAudio :
		start.Activity() || end.Activity() || probeActivity ? DiscAdvice::CheckC2 :
		!complete ? DiscAdvice::CheckMeasurement : DiscAdvice::Clean;
	advice.detail = "Lead check covers audio boundary samples only. Unsupported overreads do not establish audio damage.";
	advice.Print(std::cout);
	if (!complete) return LeadAreaResult::Failed;
	return (optionalProblem || activity) ? LeadAreaResult::CompletedWithWarnings : LeadAreaResult::Completed;
}

namespace {

// The embedded view receives runs of [length, reading, optional unconfirmed bits]
// in absolute LBA order, including data tracks and other unmeasured gaps.
bool WriteSurfaceView(std::ostream& out, const DiscInfo& disc, const std::vector<int>& readings,
	const std::vector<uint16_t>& unconfirmed, double velocity, double pitch) {
	const HRSRC resource = FindResourceW(nullptr, L"SURFACE_MAP", RT_RCDATA);
	if (!resource) return false;
	const HGLOBAL handle = LoadResource(nullptr, resource);
	const char* bytes = handle ? static_cast<const char*>(LockResource(handle)) : nullptr;
	if (!bytes) return false;
	const std::string_view view(bytes, SizeofResource(nullptr, resource));
	constexpr std::string_view marker = "/*OPTISCAN_DATA*/";
	const auto position = view.find(marker);
	if (position == std::string_view::npos) return false;

	out.imbue(std::locale::classic());
	out << view.substr(0, position) << std::setprecision(15)
		<< "{\"velocity\":" << velocity << ",\"pitch\":" << pitch << ",\"tracks\":[";
	bool first = true;
	for (const auto& t : disc.tracks) {
		if (!t.isAudio) continue;
		if (!first) out << ',';
		first = false;
		out << '[' << t.trackNumber << ',' << (t.trackNumber == 1 ? 0 : t.pregapLBA)
			<< ',' << t.startLBA << ',' << t.endLBA << ']';
	}
	out << "],\"runs\":[";
	for (size_t i = 0; i < readings.size();) {
		size_t end = i + 1;
		while (end < readings.size() && readings[end] == readings[i] && unconfirmed[end] == unconfirmed[i]) ++end;
		if (i) out << ',';
		out << '[' << end - i << ',' << readings[i];
		if (unconfirmed[i]) out << ',' << unconfirmed[i];
		out << ']';
		i = end;
	}
	out << "]}" << view.substr(position + marker.size());
	return out.good();
}
}

bool OpticalDrive::GenerateSurfaceMap(DiscInfo& disc, const std::wstring& filename, int scanSpeed,
	std::shared_ptr<const SurfaceMapPlot>* finalMap) {
	std::cout << "\n=== Generating Disc Surface Map ===\n";
	// Keep physical addresses intact across mixed-mode and multi-session gaps.
	constexpr DWORD maxSectors = 450000;
	DWORD length = disc.leadOutLBA, audioEnd = 0, nextLBA = 0;
	for (const auto& t : disc.tracks) {
		const DWORD start = t.isAudio ? (t.trackNumber == 1 ? 0 : t.pregapLBA) : t.startLBA;
		if (t.endLBA >= maxSectors || start > t.endLBA || start < nextLBA) {
			Console::Error("Invalid or overlapping track ranges. Cannot place sectors on the map.\n");
			return false;
		}
		nextLBA = t.endLBA + 1;
		length = std::max(length, nextLBA);
		if (t.isAudio) audioEnd = nextLBA;
	}
	if (!audioEnd || length > maxSectors) {
		Console::Error("No valid audio area to map.\n");
		return false;
	}
	if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) return false;
	DriveDoorLockGuard doorLock(m_drive);
	// Keep the TOC, sector data and reports tied to the same disc, including
	// on drives where PREVENT MEDIUM REMOVAL is only advisory.
	const auto media = m_drive.ReadMediaIdentity();
	auto mediaPresent = [&] {
		return media ? m_drive.ReadMediaIdentity() == media : m_drive.TestUnitReady();
	};
	auto lostMedia = [&] {
		disc.mediaIdentity.reset();
		Console::Error("Disc changed, was removed or is no longer ready. Surface reports were not replaced.\n");
		return false;
	};
	if ((disc.mediaIdentity && disc.mediaIdentity != media) || (!media && !mediaPresent()))
		return lostMedia();
	// Capture medium-change sense even if a different READ CD format is
	// available as a fallback or a compact recheck is in progress.
	BalanceProbeEvidence evidence;
	ScopedBalanceReads monitor(m_drive, &evidence);
	if (!m_drive.CheckC2Support()) {
		if (evidence.mediumChanged || !mediaPresent()) return lostMedia();
		Console::Warning("Surface map unavailable: C2 measurement is not supported.\n");
		return false;
	}
	if (evidence.mediumChanged) return lostMedia();
	ScopedDriveSpeed restoreSpeed(m_drive);
	m_drive.SetSpeed(scanSpeed);
	const DWORD totalSectors = CalculateTotalAudioSectors(disc);

	std::optional<ArtifactTransaction> reports;
	std::filesystem::path htmlPath(filename);
	std::ofstream mapFile, html;
	std::vector<int> readings;
	std::vector<uint16_t> unconfirmed;
	try {
		readings.assign(length, SurfaceMapPlot::unscanned);
		if (!filename.empty()) unconfirmed.resize(length);
	}
	catch (const std::bad_alloc&) {
		Console::Error("Could not allocate the sector map.\n");
		return false;
	}
	double velocity = 0, pitch = 0;
	if (!filename.empty()) {
		htmlPath.replace_extension(L".html");
		if (_wcsicmp(filename.c_str(), htmlPath.c_str()) == 0) {
			Console::Error("Choose a separate CSV filename for the sector log.\n");
			return false;
		}
		reports.emplace(filename);
		mapFile.open(reports->Stage(filename));
		html.open(reports->Stage(htmlPath), std::ios::binary);
		if (!mapFile || !html) {
			Console::Error("Cannot create surface map reports.\n");
			return false;
		}
		mapFile << BuildInfo::Current().csv;
		// Same inner address convention as Pioneer CD Check. No inspection
		// session is started. Zeroes select the labelled nominal model.
		PioneerVendor vendor(m_drive);
		if (vendor.IsPioneerDrive() && !g_interrupt.IsInterrupted()) {
			double v = 0, p = 0;
			if (vendor.GetCdPhysicalTrackParameters(audioEnd - 1 + 150 + 0x6000, v, p)
				&& std::isfinite(v) && std::isfinite(p) && v >= 1.1 && v <= 1.5 && p >= 1.3 && p <= 1.8) {
				velocity = v;
				pitch = p;
			}
		}
	}

	ProgressIndicator progress(40);
	progress.SetLabel("  Surface Scan");
	progress.Start();

	std::array<BYTE, AUDIO_SECTOR_SIZE> buf{};
	DWORD scannedSectors = 0;
	int totalC2Errors = 0;
	int failedReads = 0;
	int errorSectors = 0;
	int retriedReads = 0, reviewOnly = 0, unconfirmedBits = 0, conflicts = 0, changedAudio = 0, unavailable = 0;
	bool headerWritten = false;

	for (const auto& t : disc.tracks) {
		if (!t.isAudio) continue;

		// Calculate range: for Track 1, start at LBA 0; for others, include pregap
		DWORD start = (t.trackNumber == 1) ? 0 : t.pregapLBA;

		for (DWORD lba = start;; ++lba) {
			if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
				m_drive.SetSpeed(0);
				progress.Finish(false);
				return false;
			}

			const auto event = QuickC2::ReadSweepSector(m_drive, lba, t.trackNumber, buf.data());
			const auto& trace = event.trace;
			const bool readOk = event.readable;
			const int c2Errors = readOk ? event.pointers : 0;
			// Check the first failure and periodically during a long scan.
			// A damaged disc should not need a second command per sector.
			const bool checkMedia = (!readOk && failedReads % 64 == 0) || (scannedSectors + 1) % 4096 == 0;
			if (evidence.mediumChanged || (checkMedia && !mediaPresent())) {
				progress.Finish(false);
				return lostMedia();
			}
			if (!readOk) ++failedReads;
			const bool review = readOk && !c2Errors && event.Flagged();
			if (review) ++reviewOnly;
			if (readOk && (event.recovered || event.retryFault)) ++retriedReads;
			if (readOk) {
				if (!unconfirmed.empty()) unconfirmed[lba] = static_cast<uint16_t>(trace.unconfirmed);
				unconfirmedBits += trace.unconfirmed;
				conflicts += trace.conflictingCounters;
				changedAudio += trace.recheck == C2ReadTrace::Recheck::DifferentAudio;
				unavailable += trace.recheck == C2ReadTrace::Recheck::Unavailable;
			}
			readings[lba] = !readOk ? SurfaceMapPlot::failed : review ? SurfaceMapPlot::review : c2Errors;
			if (c2Errors > 0) {
				errorSectors++;
				totalC2Errors += c2Errors;
			}

			// Only write rows for problem sectors
			if (mapFile.is_open() && event.Flagged()) {
				// Write header on first problem row
				if (!headerWritten) {
					mapFile << "LBA,Track,Region,Time_MMSSFF,C2_Errors,Read_Status,Severity,"
						"UnconfirmedBits,Evidence,FirstRawPointers,RecheckPointers\n";
					headerWritten = true;
				}

				const char* region = (lba < t.startLBA) ? "PREGAP" : "AUDIO";

				// Convert LBA to MM:SS:FF (75 frames per second)
				DWORD absLba = lba + 150; // adjust for 2-second offset
				int mm = absLba / (75 * 60);
				int ss = (absLba / 75) % 60;
				int ff = absLba % 75;

				// Classify severity
				const char* severity = "CRITICAL";
				if (readOk) {
					if (review)             severity = "REVIEW";
					else if (c2Errors > 50) severity = "HIGH";
					else if (c2Errors > 10) severity = "MEDIUM";
					else                    severity = "LOW";
				}

				mapFile << lba << ","
					<< t.trackNumber << ","
					<< region << ","
					<< std::setfill('0') << std::setw(2) << mm << ":"
					<< std::setw(2) << ss << ":"
					<< std::setw(2) << ff << ","
					<< c2Errors << ","
					<< (readOk ? "OK" : "FAIL") << ","
					<< severity << "," << trace.unconfirmed << "," << event.Status() << ",";
				if (trace.attempts && trace.commands[0].ok) mapFile << trace.commands[0].pointers;
				mapFile << ",";
				if (trace.recheck != C2ReadTrace::Recheck::None && trace.attempts &&
					trace.commands[trace.attempts-1].ok) mapFile << trace.commands[trace.attempts-1].pointers;
				mapFile << "\n";
			}

			scannedSectors++;
			progress.Update(static_cast<int>(scannedSectors), static_cast<int>(totalSectors));
			if (lba == t.endLBA) break;
		}
	}

	if (scannedSectors != totalSectors || g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
		progress.Finish(false);
		return false;
	}
	// If no problems were found, write a clean summary instead
	if (mapFile.is_open() && !headerWritten) {
		mapFile << "No errors detected. All " << scannedSectors
			<< " sectors read successfully with zero C2 errors.\n";
	}

	if (reports) {
		const bool rendered = WriteSurfaceView(html, disc, readings, unconfirmed, velocity, pitch);
		mapFile.close();
		html.close();
		if (!rendered || !mapFile || !html) {
			Console::Error("Could not save the radial map and CSV together.\n");
			progress.Finish(false);
			return false;
		}
	}
	if (!mediaPresent()) {
		progress.Finish(false);
		return lostMedia();
	}
	if (g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey()) {
		progress.Finish(false);
		return false;
	}
	if (reports && !reports->Commit()) {
		Console::Error("Could not replace the radial map and CSV together.\n");
		progress.Finish(false);
		return false;
	}
	progress.Finish(true);
	m_drive.SetSpeed(0);

	std::cout << "\n" << std::string(60, '=') << "\n";
	std::cout << "              SURFACE MAP SUMMARY\n";
	std::cout << std::string(60, '=') << "\n";
	std::cout << "  Sectors scanned:  " << scannedSectors << "\n";
	std::cout << "  Good (zero C2):   " << scannedSectors - errorSectors - failedReads - reviewOnly << "\n";
	if (reviewOnly) std::cout << "  Review only:      " << reviewOnly << " (unresolved readings)\n";
	std::cout << "  Weak (C2):        " << errorSectors;
	if (scannedSectors > 0)
		std::cout << " (" << std::fixed << std::setprecision(3)
		<< (errorSectors * 100.0 / scannedSectors) << "%)";
	std::cout << "\n";
	std::cout << "  Total C2 errors:  " << totalC2Errors << "\n";
	if (conflicts) std::cout << "  Sectors with counter conflicts: " << conflicts << "\n";
	if (unconfirmedBits) std::cout << "  Unconfirmed C2:    " << unconfirmedBits << " (excluded from totals)\n";
	if (changedAudio) std::cout << "  Audio changed on reread: " << changedAudio << "\n";
	if (unavailable) std::cout << "  Compact recheck unavailable: " << unavailable << "\n";
	std::cout << "  Bad (read failed): " << failedReads << "\n";
	std::cout << "  Unscanned:         " << length - scannedSectors << "\n";

	if (!filename.empty()) {
		std::wcout << L"  Interactive HTML: " << htmlPath.wstring() << L"\n";
		std::cout << "  Estimated positions from " << (velocity ? "Pioneer" : "nominal CD")
			<< " geometry. Inspect the disc to verify scratches.\n";
		std::wcout << L"  Sector log:       " << filename << L"\n";
		if (headerWritten)
			std::cout << "  (CSV contains only problem sectors)\n";
		else
			std::cout << "  (No C2 activity or failed reads in this pass)\n";
	}
	std::cout << std::string(60, '=') << "\n";
	auto advice = failedReads || changedAudio ? DiscAdvice::CheckAudio :
		errorSectors ? DiscAdvice::CheckC2 :
		retriedReads ? DiscAdvice::CheckRetries :
		reviewOnly || conflicts ? DiscAdvice::CheckMeasurement : DiscAdvice::Clean;
	advice.detail = "Surface scan: " + std::to_string(failedReads) + " failed reads, " +
		std::to_string(retriedReads) + " retried reads, " + std::to_string(changedAudio) + " changed audio rereads in " + std::to_string(scannedSectors) + " sectors.";
	advice.Print(std::cout);
	// Queue the picture after the reports and identity checks have succeeded.
	// Never rescan the disc or reopen a file on the UI thread.
	try {
		auto plot = std::make_shared<SurfaceMapPlot>(readings, velocity, pitch);
		if (finalMap) *finalMap = std::move(plot);
		else GuiSink::AppendSurfaceMap(std::move(plot));
	}
	catch (const std::bad_alloc&) {
		Console::Warning("Insufficient memory to display the disc in the console.\n");
	}
	return true;
}
