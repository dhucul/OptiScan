#pragma once
#include "Cl9pTrackChecks.h"

// Shared C2 and AccurateRip reporting for the two CL9P scan graphs.
namespace Cl9pReport {
inline const char* PeakName(PeakMark m) {
    switch (m) {
    case PeakMark::Silence: return "silence";
    case PeakMark::Verified: return "verified";
    case PeakMark::NoMatch: return "ar_no_match";
    case PeakMark::Review: return "review";
    case PeakMark::Unknown: return "unverified";
    case PeakMark::Warning: return "read_warning";
    default: return "";
    }
}

inline void Markers(const std::vector<PeakMark>& marks) {
    for (PeakMark mark:marks) {
        switch (mark) {
        case PeakMark::Verified: Console::SetColor(Console::Color::Cyan); std::cout << 'V'; break;
        case PeakMark::NoMatch: Console::SetColor(Console::Color::Red); std::cout << 'X'; break;
        case PeakMark::Warning: Console::SetColor(Console::Color::Red); std::cout << '!'; break;
        case PeakMark::Unknown: Console::SetColor(Console::Color::White); std::cout << '?'; break;
        case PeakMark::Review: Console::SetColor(Console::Color::Yellow); std::cout << 'R'; break;
        case PeakMark::Silence: Console::SetColor(Console::Color::Green); std::cout << 'S'; break;
        default: std::cout << ' '; break;
        }
    }
    Console::Reset();
}

inline void TrackEvidence(std::ostream& line,const Cl9pTrackCheck& t) {
    line << " C2 " << t.c2 << '/' << t.paired;
    if (t.paired<t.end-t.first) line << " incomplete (" << t.end-t.first << " planned)";
    if (t.changed) line << "  Audio differences " << t.changed;
    if (t.disputed) line << "  Disputed " << t.disputed;
    if (t.tail20) line << "  Unconfirmed 0x20 " << t.tail20;
    if (!t.reference) line << "  AR unavailable";
    else if (!t.calculated) line << "  AR incomplete";
    else if (!t.Matched()) line << "  AR no match at +6";
    else {
        line << "  AR match";
        if (t.confidence1) line << "  v1 " << t.confidence1;
        if (t.confidence2) line << "  v2 " << t.confidence2;
    }
}

inline void WriteTracks(std::ostream& file,const std::vector<Cl9pTrackCheck>& checks) {
    for (const auto& t:checks) {
        file << "# track_" << t.number << "=start " << t.first << " end_exclusive " << t.end
             << " paired " << t.paired << " c2 " << t.c2 << " pcm_diff " << t.changed
             << " disputed " << t.disputed << " tail20 " << t.tail20 << " reference " << t.reference
             << " result " << PeakName(t.Mark());
        if (t.calculated) file << " v1 " << std::hex << std::setw(8) << std::setfill('0') << t.v1
            << " v2 " << std::setw(8) << t.v2 << std::dec << " confidence1 " << t.confidence1
            << " confidence2 " << t.confidence2;
        file << '\n';
    }
}
} // namespace Cl9pReport
