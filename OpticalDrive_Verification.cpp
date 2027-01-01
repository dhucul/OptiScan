#define NOMINMAX
#include "OpticalDrive.h"
#include "DiscCrcComparison.h"
#include "MultiPassVerification.h"
#include "FileUtils.h"
#include "InterruptHandler.h"
#include "MenuHelpers.h"
#include <iostream>
#include <iomanip>
#include <vector>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

// ============================================================================
// Multi-Pass Verification & Disc CRC Comparison
// ============================================================================

bool OpticalDrive::RunMultiPassVerification(DiscInfo& disc,std::vector<MultiPassResult>& results,
    int passes,int scanSpeed,MultiPassMode mode,MultiPassSummary* output,const std::wstring& workDir) {
    using namespace MultiPass;
    results.clear();
    MultiPassSummary local;
    auto& summary=output ? *output : local;
    summary={};
    summary.started=true;
    const auto ranges=Extents(disc);
    if (passes<2 || passes>10 || ranges.empty() || scanSpeed<0 ||
        (mode!=MultiPassMode::Quick && mode!=MultiPassMode::Adaptive && mode!=MultiPassMode::Full)) {
        Console::Warning("Invalid pass count, mode or audio layout. Verification incomplete.\n");
        return false;
    }
    auto stop=[] {return g_interrupt.IsInterrupted() || g_interrupt.CheckEscapeKey();};
    if (stop()) return false;
    DriveDoorLockGuard door(m_drive);
    ScopedDriveSpeed restore(m_drive);
    try {
        DriveCapabilities caps;
        if (!m_drive.DetectCapabilities(caps) || stop()) {
            Console::Warning("Cannot establish drive capabilities. Verification incomplete.\n");
            return false;
        }
        const auto transport=Diagnostics::DiagnosticC2Mode(m_drive,caps);
        if (stop()) return false;
        Scan scan(mode,passes,ranges);
        scan.c2=transport!=C2Mode::NotSupported;
        scan.bufferKB=caps.bufferSizeKB;
        auto& history=scan.history;
        history.layout=Diagnostics::ScanDiscIdentity(disc);
        history.method=std::string("MultiPass ")+Name(mode)+" / "+std::to_string(passes)+" passes / "+
            Diagnostics::ReadMethod(transport)+" / buffer KiB "+std::to_string(scan.bufferKB);
        std::cout<<"\n=== "<<Name(mode)<<" multi-pass verification ("<<passes<<" passes) ===\n"
                 <<"Press Escape or Ctrl+C to cancel.\n";
        ProgressIndicator progress(40);
        progress.SetShowTransferRate(false);
        bool active=false;
        auto update=[&](int done,int total) {
            if (done==1) {
                progress.SetLabel("  Audio");
                progress.Start();
                active=true;
            }
            progress.Update(done,total);
            if (done==total) {progress.Finish(true);active=false;}
        };
        if (!Measure(scan,m_drive,disc,scanSpeed,caps.supportedReadSpeeds,stop,update) || stop()) {
            if (active) progress.Finish(false);
            Console::Warning("Verification cancelled. No final grade or history entry.\n");
            return false;
        }
        int rawErrors=0;
        // A failed raw channel never invalidates the audio measurement.
        RunSubchannelScan(disc,rawErrors,scanSpeed,nullptr,{},&summary.saveFailed,&scan.q);
        if (stop()) return false;
        m_drive.SetSpeed(scanSpeed);
        Diagnostics::Identify(history,m_drive,caps,ranges,stop);
        if (stop()) return false;
        std::ostringstream report;
        Publish(scan,disc,summary,results,report);
        if (stop()) {results.clear();summary.complete=false;return false;}
        // Resolve history before displaying the recommendation or saving the report.
        auto publishReport = [&] {
            std::cout << report.view();
            summary.advice.Print(std::cout);
            summary.advice.Print(report);
            summary.report=report.str();
        };
        std::filesystem::path path;
        std::string comparison;
        if (Diagnostics::SaveDiagnostic(workDir.empty() ? GetWorkingDirectory() : workDir,false,history,
                [&](const auto& file){
                    publishReport();
                    return SaveMap(file,scan,disc,summary.report);
                },path,comparison,&summary.advice)) {
            std::cout<<comparison;
            std::wcout<<L"Multi-pass report: "<<path.wstring()<<L"\n";
        } else {
            summary.saveFailed=true;
            if (summary.report.empty()) publishReport();
            Console::Warning("Could not save the multi-pass report.\n");
        }
        return summary.complete;
    } catch (const std::exception& e) {
        results.clear();
        summary.complete=false;
        std::cout<<"\nVerification incomplete: "<<e.what()<<'\n';
        return false;
    }
}

uint32_t OpticalDrive::CalculateSectorHash(const BYTE* data) {
	uint32_t hash = 2166136261u;
	for (int i = 0; i < AUDIO_SECTOR_SIZE; i++) {
		hash ^= data[i];
		hash *= 16777619u;
	}
	return hash;
}

bool OpticalDrive::FlushDriveCache() {
	BYTE cdb[10] = { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	return m_drive.SendSCSI(cdb, 10, nullptr, 0);
}

// ============================================================================
// Disc CRC comparison
// ============================================================================

bool OpticalDrive::CompareDiscCRCs(const std::vector<std::pair<int, uint32_t>>& originalCRCs,
	const std::vector<std::pair<int, uint32_t>>& copyCRCs) {
	Console::Heading("\n=== CRC Comparison Results ===\n");

	std::unordered_map<int, uint32_t> copyByTrack;
	for (const auto& p : copyCRCs) {
		copyByTrack[p.first] = p.second;
	}

	const DiscCrcComparisonSummary comparison =
		AnalyzeDiscCrcSets(originalCRCs, copyCRCs);
	std::unordered_set<int> originalTracks;

	std::cout << "  Track   Original CRC   Copy CRC       Result\n";
	std::cout << "  -----   ------------   --------       ------\n";

	for (const auto& o : originalCRCs) {
		const int trackNo = o.first;
		const uint32_t origCRC = o.second;
		originalTracks.insert(trackNo);

		auto it = copyByTrack.find(trackNo);
		if (it == copyByTrack.end()) {
			std::cout << "  " << std::setw(5) << trackNo << "   "
				<< std::hex << std::setfill('0') << std::setw(8) << origCRC
				<< "       " << "--------" << std::dec << std::setfill(' ')
				<< "       ";
			Console::SetColor(Console::Color::Yellow);
			std::cout << "MISSING";
			Console::Reset();
			std::cout << "\n";
			continue;
		}

		const uint32_t copyCRC = it->second;
		const bool match = (origCRC == copyCRC);

		std::cout << "  " << std::setw(5) << trackNo << "   "
			<< std::hex << std::setfill('0') << std::setw(8) << origCRC
			<< "       "
			<< std::setw(8) << copyCRC << std::dec << std::setfill(' ')
			<< "       ";

		if (match) {
			Console::SetColor(Console::Color::Green);
			std::cout << "MATCH";
		}
		else {
			Console::SetColor(Console::Color::Red);
			std::cout << "MISMATCH";
		}
		Console::Reset();
		std::cout << "\n";
	}

	for (const auto& c : copyCRCs) {
		if (originalTracks.find(c.first) != originalTracks.end()) continue;
		std::cout << "  " << std::setw(5) << c.first << "   "
			<< "--------" << "       "
			<< std::hex << std::setfill('0') << std::setw(8) << c.second
			<< std::dec << std::setfill(' ') << "       ";
		Console::SetColor(Console::Color::Yellow);
		std::cout << "EXTRA";
		Console::Reset();
		std::cout << "\n";
	}

	std::cout << "\n  Summary: " << comparison.matched << " matched, "
		<< comparison.mismatched << " mismatched";
	if (comparison.missingOnCopy > 0) {
		std::cout << ", " << comparison.missingOnCopy << " missing on copy";
	}
	if (comparison.extraOnCopy > 0) {
		std::cout << ", " << comparison.extraOnCopy << " extra on copy";
	}
	std::cout << "\n";

	if (comparison.Identical()) {
		Console::Success("\n  *** ALL TRACKS MATCH - COPY IS IDENTICAL ***\n");
	}
	else {
		Console::Error("\n  *** CRC MISMATCH DETECTED - COPY DIFFERS FROM ORIGINAL ***\n");
	}

	return comparison.Identical();
}

int OpticalDrive::DetectSampleOffset(
	const std::vector<std::vector<BYTE>>& origSectors,
	const std::vector<std::vector<BYTE>>& copySectors,
	int maxOffsetSamples)
{
	// Convert raw sector bytes to int16 sample arrays for correlation.
	// Only use the first ~100 sectors -- enough for reliable detection
	// without excessive memory or compute.
	auto toSamples = [](const std::vector<std::vector<BYTE>>& sectors, size_t maxSecs) {
		std::vector<int16_t> out;
		size_t n = std::min(maxSecs, sectors.size());
		out.reserve(n * (AUDIO_SECTOR_SIZE / 2));
		for (size_t i = 0; i < n; i++) {
			const auto& s = sectors[i];
			for (size_t j = 0; j + 1 < s.size() && j + 1 < AUDIO_SECTOR_SIZE; j += 2) {
				out.push_back(static_cast<int16_t>(s[j] | (s[j + 1] << 8)));
			}
		}
		return out;
	};

	auto orig = toSamples(origSectors, 100);
	auto copy = toSamples(copySectors, 100);

	if (orig.size() < 5000 || copy.size() < 5000)
		return 0;

	// Compare in the middle of the probe to avoid lead-in / boundary artefacts.
	size_t winStart = orig.size() / 4;
	size_t winLen = std::min<size_t>(orig.size() / 4, 20000);

	int64_t bestSSD = INT64_MAX;
	int     bestOff = 0;
	size_t  bestCnt = 0;

	for (int off = -maxOffsetSamples; off <= maxOffsetSamples; off++) {
		// Each stereo sample pair = 2 int16 values in the interleaved array.
		int shift = off * 2;
		int64_t ssd = 0;
		size_t  cnt = 0;

		for (size_t i = 0; i < winLen; i++) {
			ptrdiff_t oi = static_cast<ptrdiff_t>(winStart + i);
			ptrdiff_t ci = oi + shift;
			if (ci < 0 || ci >= static_cast<ptrdiff_t>(copy.size()))
				continue;

			int d = static_cast<int>(orig[oi]) - static_cast<int>(copy[ci]);
			ssd += static_cast<int64_t>(d) * d;
			cnt++;
		}

		if (cnt > 0 && ssd < bestSSD) {
			bestSSD = ssd;
			bestOff = off;
			bestCnt = cnt;
		}
	}

	// Reject if the best alignment is still noisy -- means genuinely different audio.
	if (bestCnt == 0) return 0;
	double avgSSD = static_cast<double>(bestSSD) / bestCnt;
	if (avgSSD > 10.0) return 0;

	return bestOff;
}

void OpticalDrive::ApplySampleOffset(std::vector<std::vector<BYTE>>& rawSectors, int offsetSamples)
{
	if (offsetSamples == 0 || rawSectors.empty()) return;

	int64_t byteOffset = static_cast<int64_t>(offsetSamples) * 4;

	// Flatten into one contiguous buffer
	std::vector<BYTE> all;
	all.reserve(rawSectors.size() * AUDIO_SECTOR_SIZE);
	for (auto& s : rawSectors)
		all.insert(all.end(), s.begin(),
			s.begin() + std::min(s.size(), static_cast<size_t>(AUDIO_SECTOR_SIZE)));

	// Shift
	std::vector<BYTE> shifted;
	if (byteOffset > 0) {
		if (static_cast<size_t>(byteOffset) >= all.size()) return;
		shifted.assign(all.begin() + byteOffset, all.end());
		shifted.resize(all.size(), 0);
	}
	else {
		// Negative shift: prepend |byteOffset| zeros, then copy the input up
		// to (end - |byteOffset|). Bound check prevents iterator underflow
		// when an absurdly large negative offset is requested for a tiny buffer.
		size_t absOff = static_cast<size_t>(-byteOffset);
		if (absOff >= all.size()) return;
		shifted.resize(absOff, 0);
		shifted.insert(shifted.end(), all.begin(), all.end() + byteOffset);
	}

	// Write back into per-sector buffers
	size_t pos = 0;
	for (auto& s : rawSectors) {
		const size_t stride = std::min(s.size(), static_cast<size_t>(AUDIO_SECTOR_SIZE));
		if (pos >= shifted.size()) break;
		memcpy(s.data(), &shifted[pos], std::min(stride, shifted.size() - pos));
		pos += stride;
	}
}

uint32_t OpticalDrive::CalculateTrackCRC(const DiscInfo& disc, int trackIndex) {
	if (trackIndex < 0 || trackIndex >= static_cast<int>(disc.tracks.size())) return 0;
	if (disc.rawSectors.empty()) return 0;

	// For disc-to-disc comparison, use INDEX 01 boundaries (startLBA) and
	// avoid fragile pregap-derived edge sectors that can differ on CD-R copies.
	constexpr DWORD EDGE_TRIM_SECTORS = 16; // 16 * 2352 = 37632 bytes at each edge

	const auto& track = disc.tracks[trackIndex];

	// Start from INDEX 01 (stable TOC anchor)
	DWORD trackStart = track.startLBA;

	// Prefer canonical end from next track INDEX 01 when available
	DWORD canonicalEnd = track.endLBA;
	if (trackIndex + 1 < static_cast<int>(disc.tracks.size())) {
		DWORD nextStart = disc.tracks[trackIndex + 1].startLBA;
		if (nextStart > 0) {
			DWORD endFromNext = nextStart - 1;
			if (endFromNext < canonicalEnd) canonicalEnd = endFromNext;
		}
	}

	if (canonicalEnd < trackStart) return 0;
	DWORD trackSectors = canonicalEnd - trackStart + 1;

	// Compute starting raw-sector index using the same canonical scheme
	size_t sectorIdx = 0;
	for (int i = 0; i < trackIndex; i++) {
		DWORD s = disc.tracks[i].startLBA;
		DWORD e = disc.tracks[i].endLBA;
		if (i + 1 < static_cast<int>(disc.tracks.size())) {
			DWORD nextStart = disc.tracks[i + 1].startLBA;
			if (nextStart > 0) {
				DWORD endFromNext = nextStart - 1;
				if (endFromNext < e) e = endFromNext;
			}
		}
		if (e >= s) sectorIdx += static_cast<size_t>(e - s + 1);
	}

	// Trim edge sectors to remove boundary/pregap variance
	DWORD trim = (trackSectors > EDGE_TRIM_SECTORS * 2) ? EDGE_TRIM_SECTORS : 0;
	DWORD startSector = trim;
	DWORD endSectorExclusive = trackSectors - trim;

	uint32_t crc = 0xFFFFFFFF;
	const uint32_t polynomial = 0xEDB88320;

	for (DWORD i = startSector; i < endSectorExclusive; i++) {
		size_t idx = sectorIdx + i;
		if (idx >= disc.rawSectors.size()) break;

		const auto& sector = disc.rawSectors[idx];
		const size_t len = std::min(sector.size(), static_cast<size_t>(AUDIO_SECTOR_SIZE));
		for (size_t j = 0; j < len; j++) {
			crc ^= sector[j];
			for (int bit = 0; bit < 8; bit++) {
				crc = (crc >> 1) ^ ((crc & 1) ? polynomial : 0);
			}
		}
	}

	return ~crc;
}
