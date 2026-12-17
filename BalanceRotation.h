#pragma once
#include "DiagnosticEvidence.h"
#include "HardwareSweep.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <set>
#include <vector>

namespace Diagnostics {
// Neither MODE SENSE nor a sector timer is a tachometer. Compare only
// profiles consistent with simple rotation physics, independently per pass.
struct BalanceTimingPoint { DWORD lba; double ms; };
struct BalanceTiming {
    double meanMs=0,rawCV=0,scoredMs=0,jitterCV=0;
    const char* profile="Unadjusted";
    double explained=0,correction=0;
};

inline BalanceTiming AnalyzeBalanceTiming(std::vector<BalanceTimingPoint> points,
                                         const Ranges& ranges,bool localCav=false,double velocity=1.2) {
    BalanceTiming result;
    if (points.size()<2) return result;
    // Trim by duration but keep the LBA attached. The raw and residual CVs
    // must describe the same observations, including on incomplete passes.
    std::stable_sort(points.begin(),points.end(),[](const auto& a,const auto& b){return a.ms<b.ms;});
    const size_t trim=points.size()<5 ? 0 : (std::max)(size_t{1},points.size()/10);
    const size_t n=points.size()-2*trim;
    const auto first=points.begin()+trim,last=points.end()-trim;
    double sum=0;
    for (auto it=first;it!=last;++it) sum+=it->ms;
    const double mean=sum/n;
    result.meanMs=result.scoredMs=mean;
    if (mean<=0.001) return result;
    double total=0;
    for (auto it=first;it!=last;++it) total+=(it->ms-mean)*(it->ms-mean);
    result.rawCV=result.jitterCV=std::sqrt(total/(n-1))/mean;
    if (points.size()<10 || ranges.empty() || total<=1e-12) return result;

    const double outer=BalanceRadius(ranges.back().second,velocity);
    double lo=outer,hi=0;
    std::array<int,3> count{};
    std::array<double,3> zone{};
    for (auto it=first;it!=last;++it) {
        const auto k=BalanceRegion(it->lba,ranges);
        ++count[k];
        zone[k]+=it->ms;
        const double r=BalanceRadius(it->lba,velocity);
        lo=(std::min)(lo,r);
        hi=(std::max)(hi,r);
    }
    if (hi<1.05*lo) return result;
    for (int k=0;k<3;++k) {
        if (count[k]<2) return result;
        zone[k]/=count[k];
    }
    // CLV rotation period grows with radius. Under CAV the transfer time
    // per sector falls as 1/r. A fixed cost (command, seek) can coexist
    // with either, but neither the cost nor the variable delay can be negative.
    const bool clv=zone[0]<zone[1] && zone[1]<zone[2];
    const bool cav=zone[0]>zone[1] && zone[1]>zone[2];
    if ((!clv && !cav) || (localCav && !cav)) return result;
    auto factor=[&](DWORD at) {
        const double r=BalanceRadius(at,velocity);
        return clv ? r/outer : outer/r;
    };
    double avgX=0;
    for (auto it=first;it!=last;++it) avgX+=factor(it->lba);
    avgX/=n;
    double covariance=0,variance=0;
    for (auto it=first;it!=last;++it) {
        const double dx=factor(it->lba)-avgX;
        covariance+=dx*(it->ms-mean);
        variance+=dx*dx;
    }
    if (variance<=0) return result;
    const double b=std::clamp(covariance/variance,0.0,mean/avgX);
    const double a=mean-b*avgX;
    double residual=0;
    for (auto it=first;it!=last;++it) {
        const double error=it->ms-(a+b*factor(it->lba));
        residual+=error*error;
    }
    // Fade in the fitted trend. A timer tick near the old 85% gate must
    // not switch both jitter and scaling between two different time bases.
    const double explained=std::clamp(1-residual/total,0.0,1.0);
    const double t=std::clamp((explained-0.80)/0.05,0.0,1.0);
    if (t<=0) return result;
    const double weight=t*t*(3-2*t);
    result.profile=clv ? "CLV-like" : "CAV-like";
    result.explained=explained;
    result.correction=weight;
    result.scoredMs=mean+weight*(a+b-mean);
    double corrected=0;
    for (auto it=first;it!=last;++it) {
        const double error=(it->ms-mean)-weight*b*(factor(it->lba)-avgX);
        corrected+=error*error;
    }
    result.jitterCV=std::sqrt(corrected/(n-1))/mean;
    return result;
}

// Some drives return the selected ceiling, others the current local kB/s.
// Under CAV the latter divided by radius should be constant. Retain raw
// readings independently for the hard speed limit and for the audit log.
struct BalanceLocalRates {
    // A CD can be recorded at 1.20 to 1.40 m/s. Each candidate must
    // explain every located reading, including warm-ups. Never choose
    // the geometry based on timing, C2 counts or the resulting score.
    static constexpr int candidates=21;
    static double Velocity(int i) {return (120+i)/100.0;}
    static double Fraction(const Ranges& ranges,int i) {
        return BalanceRadius(ranges.front().first,Velocity(i))/BalanceRadius(ranges.back().second,Velocity(i));
    }
    struct Projection {
        HardwareSpeedEvidence rates;
        double lowerPeak=0;
        void Add(WORD kb,double scale) {
            const auto value=std::lround(kb*scale);
            rates.Record(value>0 && value<CD_SPEED_MAX,static_cast<WORD>(value));
            // The source is rounded to whole kB/s. Projection magnifies
            // that uncertainty near the hub. Use a lower bound only for
            // classifying the 16x band, never for matching or the hard stop.
            lowerPeak=(std::max)(lowerPeak,(kb-0.5)*scale);
        }
    };
    std::array<Projection,candidates> projections{};
    HardwareSpeedEvidence before,local;
    std::set<DWORD> sites;
    unsigned regions=0;
    int selected=0;
    bool locked=false,possible=false;
    void Lock(int index) {selected=index; locked=true;}
    const HardwareSpeedEvidence& Outer() const {return projections[selected].rates;}
    int BandPeak(const HardwareSpeedEvidence& raw) const {
        return (std::max)(int(raw.maximumKB),int(std::lround(projections[selected].lowerPeak)));
    }
    static bool Feasible(const HardwareSpeedEvidence& start,const HardwareSpeedEvidence& projected,double fraction) {
        // Begin independently verifies the two command polls. A vendor
        // probe may then move the head before a known LBA is available.
        return !start.missing && start.readbacks>=2 && start.minimumKB*1.05>=projected.maximumKB*fraction &&
            start.maximumKB<=1.05*projected.minimumKB;
    }
    void Record(const HardwareSpeedEvidence& prior,WORD kb,DWORD at,const Ranges& ranges,bool site) {
        if (!local.readbacks) before=prior;
        local.Record(true,kb);
        if (site) {
            sites.insert(at);
            regions|=1u<<BalanceRegion(at,ranges);
        }
        possible=false;
        double best=0;
        const int first=locked ? selected : 0, end=locked ? selected+1 : candidates;
        for (int i=first;i<end;++i) {
            auto& p=projections[i];
            const double outer=BalanceRadius(ranges.back().second,Velocity(i));
            p.Add(kb,outer/BalanceRadius(at,Velocity(i)));
            const auto& rates=p.rates;
            if (rates.missing || !WithinSpeedTolerance(rates.minimumKB,rates.maximumKB)) continue;
            const double fraction=Fraction(ranges,i);
            if (fraction*1.05>=1 || !Feasible(before,rates,fraction)) continue;
            const double spread=double(rates.maximumKB)/rates.minimumKB;
            if (!possible || spread<best) {
                possible=true;
                best=spread;
                selected=i;
            }
        }
    }
    bool Possible(const HardwareSpeedEvidence& raw) const {
        return possible && !raw.missing && raw.readbacks==before.readbacks+local.readbacks;
    }
    bool Verified(const HardwareSpeedEvidence& raw) const {
        // Confirmation may cover a narrower interval than the primary
        // endpoints. Test the already established model at its actual LBAs.
        return sites.size()>=6 && regions==7 && (locked || !local.Stable()) && Possible(raw);
    }
};
}
