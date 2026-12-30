#pragma once
#include "Cl99Servo.h"
#include <bit>
#include <cmath>

// Menu 31. A short radial disturbance can intercept many turns of the CD
// spiral. This screen estimates spacing only, not a defect type or severity.
namespace Cl9pRotation {
using namespace Cl99Servo;
constexpr unsigned MinimumSites=4, Window=12*75;

// A Q slot is one of 96 symbols following two sync symbols per sector.
inline double Location(const RawSite& site) {
    return site.lba+(site.slot+2)/98.0;
}

// Input is ordered by LBA, with one corroborated single-bit site per sector.
// Bound the search even on media with large bursts of unreadable subcode.
inline std::vector<RotationPattern> Find(const std::vector<RawSite>& sites) {
    std::vector<RotationPattern> found;
    constexpr double curvature=0.00029; // pi * 75 * track pitch / linear speed
    constexpr double tolerance=1.5/98; // subcode symbols, not whole sectors
    std::vector<bool> matched(sites.size());
    for (size_t first=0;first+MinimumSites<=sites.size();++first) {
        if (matched[first]) continue;
        const double start=Location(sites[first]);
        // The period in sectors grows with radius. Allow CD scanning speeds
        // 1.2-1.4 m/s, pitch 1.5-1.7 um and a program radius near 25 mm.
        const double low=std::sqrt(69.5+0.00100*(start+150));
        const double high=std::sqrt(98.0+0.00134*(start+150));
        RotationPattern best;
        std::uint64_t selected=0;
        for (size_t last=first+MinimumSites-1;last<sites.size() && last<first+64;++last) {
            if (matched[last]) continue;
            const double distance=Location(sites[last])-start;
            if (distance>Window) break;
            // Fit the first and last sites, allowing missed revolutions.
            const auto minTurns=(std::max)(3,int(distance/(high+0.04)));
            for (int turns=minTurns;turns<=distance/low;++turns) {
                const double step=distance/turns-curvature*turns;
                if (step<low || step>high) continue;
                RotationPattern fit{step,{sites[first]}};
                std::uint64_t mask=1;
                int previous=0;
                for (size_t k=first+1;k<=last;++k) {
                    if (matched[k]) continue;
                    const double gap=Location(sites[k])-start;
                    const int n=int(std::round(gap/step));
                    if (n<=previous || std::abs(gap-n*(step+n*curvature))>tolerance) continue;
                    previous=n;
                    fit.sites.push_back(sites[k]);
                    mask|=std::uint64_t{1}<<(k-first);
                }
                if (fit.sites.size()<MinimumSites || fit.sites.size()<=best.sites.size()) continue;
                // A recurring identical bit (for example, a firmware marker)
                // is insufficient. Require at least three different slots.
                std::array<bool,96> used{};
                unsigned distinct=0;
                for (const auto& s:fit.sites)
                    if (s.slot<used.size() && !used[s.slot]) { used[s.slot]=true; ++distinct; }
                if (distinct<3) continue;
                best=std::move(fit);
                selected=mask;
            }
        }
        if (best.sites.empty()) continue;
        // Separate marks can cross the same turns at different angles.
        // Consume only the selected sites, leaving intervening ones eligible.
        for (size_t i=first;selected;++i,selected>>=1)
            if (selected&1) matched[i]=true;
        found.push_back(std::move(best));
    }
    return found;
}
} // namespace Cl9pRotation
