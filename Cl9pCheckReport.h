#pragma once
#include "Cl9pTrackChecks.h"

// Shared C2 and AccurateRip reporting for the two CL9P scan graphs.
namespace Cl9pReport {
inline std::string RawOverview(const std::vector<Cl99Servo::Rescan>& groups,
                               std::uint32_t start,std::uint64_t sectors,size_t width,unsigned bias) {
    if (!sectors) return {};
    std::string row(width,' ');
    for (const auto& group:groups) for (const auto& e:group.raw) {
        const char mark=e.verdict=="disc_local" ? 'L' : e.verdict=="widespread" ? 'B' : '?';
        for (auto at=e.first;at<e.end;at+=75) {
            if (at<start) continue;
            auto col=(std::uint64_t{at}+bias-start)*width/sectors;
            if (col<width) row[col]=(row[col]==' ' || row[col]==mark) ? mark : '*';
        }
    }
    return row.find_first_not_of(' ')==std::string::npos ? std::string{} : row;
}
inline void MatchOverview(const std::vector<Cl99Servo::Rescan>& groups,std::uint32_t start,
                          std::uint64_t sectors,size_t width,unsigned bias,const char* prefix) {
    if (!sectors) return;
    std::string row(width,' ');
    for (const auto& group:groups) for (const auto& s:group.seconds) {
        if (s.matchMark==' ' || s.lba<start) continue;
        const auto col=(std::uint64_t{s.lba}+bias-start)*width/sectors;
        if (col<width && row[col]!='M') row[col]=s.matchMark=='0' ? '0' : 'M';
    }
    if (row.find_first_not_of(' ')!=std::string::npos)
        std::cout << prefix << row
                  << "\n  Match M same raw sector and symbol(s) in menus 31 and 33"
                  << "\n        0 compared, none matched   blank no shared readings";
}

inline void MatchDetails(const Cl99Servo::Rescan& group,size_t begin,size_t end) {
    std::string row;
    for (size_t i=begin;i<end;++i) row+=group.seconds[i].matchMark;
    if (row.find_first_not_of(' ')!=std::string::npos) std::cout << "\n  Match  " << row;
}

inline constexpr const char* RawLegend=
    "\n  Raw   L likely disc-local   B errors also nearby   ? inconclusive   * mixed";

inline void RawSummary(const Cl99Servo::Rescan& group,std::uint32_t first) {
    for (const auto& e:group.raw) if (e.first==first) {
        std::cout << "    Raw P-W  ";
        if (e.verdict=="unavailable") std::cout << "Inconclusive. ";
        std::cout << e.note << '\n';
        if (!e.rows.empty()) {
            std::cout << "    Same Q/R-W positions on 3+ of 4 passes   "
                      << e.sites << " in " << (e.end-e.first)/75 << " s vs "
                      << e.controlSites << " in " << e.controls << " s nearby.\n"
                      << "    Also flagged by formatted Q   " << e.corroborated
                      << " sectors. Raw P-W counts are separate from audio errors.\n";
            if (!e.comparison.empty()) std::cout << "    " << e.comparison << '\n';
            if (e.verdict=="widespread") {
                unsigned bad=0,nearby=0;
                for (const auto& row:e.rows) (row.control ? nearby : bad)+=row.badQ;
                std::cout << "    Raw Q failures across four reads   " << bad << '/' << (e.end-e.first)*4
                          << " here, " << nearby << '/' << e.controls*300 << " nearby.\n";
            }
        }
    }
}

inline void WriteRaw(std::ostream& file,const Cl99Servo::Rescan& group) {
    if (group.raw.empty()) return;
    file << "# raw_pw_format=first_lba end_exclusive verdict sites formatted_matches control_sites control_seconds note\n"
         << "# raw_second_format=lba role visits bad_Q_reads sites [lba:slot:second_slot_or_96:pass_mask ...]\n";
    for (const auto& e:group.raw) {
        file << "# raw_pw=" << e.first << ' ' << e.end << ' ' << e.verdict << ' ';
        if (e.rows.empty()) file << "- - - -";
        else file << e.sites << ' ' << e.corroborated << ' ' << e.controlSites << ' ' << e.controls;
        file << ' ' << e.note << '\n';
        for (const auto& row:e.rows) {
            file << "# raw_second=" << row.lba << (row.control ? " control " : " event ")
                 << row.visits << ' ' << row.badQ << ' ' << row.sites.size();
            for (const auto& s:row.sites)
                file << ' ' << s.lba << ':' << unsigned(s.slot) << ':' << unsigned(s.secondSlot) << ':' << unsigned(s.passes);
            file << '\n';
        }
    }
}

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
    else if (!t.Matched()) line << "  AR no match at " << std::showpos << 6+t.verificationOffset << std::noshowpos;
    else {
        line << "  AR match";
        if (t.confidence1) line << "  v1 " << t.confidence1;
        if (t.confidence2) line << "  v2 " << t.confidence2;
    }
    if (t.verificationOffset) line << "  AR offset " << t.verificationOffset << " after +6";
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
        if (t.verificationOffset) file << " verification_offset " << t.verificationOffset;
        file << '\n';
    }
}
} // namespace Cl9pReport
