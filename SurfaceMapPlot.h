#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <span>
#include <vector>

// Immutable after publication. Counts retain sector resolution. The colours
// summarize measured reads only, with separate radial bounds for gaps.
struct SurfaceMapPlot {
    enum class Cell : unsigned char { Empty, Good, Review, Weak, Bad };
    struct Gap { double startMm, endMm; };
    static constexpr int bands = 144, slices = 144;
    static constexpr double innerMm = 25, outerMm = 58, rimMm = 60;
    static constexpr double bandMm = (outerMm - innerMm) / bands;
    static constexpr int review = -3, unscanned = -2, failed = -1;
    std::array<std::array<Cell, slices>, bands> cells{};
    std::vector<Gap> gaps;
    double recordedMm = innerMm;
    int good = 0, reviewOnly = 0, weak = 0, bad = 0, skipped = 0;

    SurfaceMapPlot(std::span<const int> readings, double velocity, double pitch) {
        if (readings.empty()) return;
        // Match the HTML inspector's fixed 25..58 mm bands and CLV spiral.
        const double speed = velocity > 0 ? velocity : 1.2;
        const double length = static_cast<double>(readings.size());
        const double scale = speed / (75 * std::numbers::pi);
        pitch = std::min(pitch > 0 ? pitch : 1.6,
                         (outerMm * outerMm - innerMm * innerMm) / (length * scale));
        const auto radius = [=](double lba) { return std::sqrt(innerMm * innerMm + pitch * scale * lba); };
        recordedMm = radius(length);
        const double steps = 1000 * slices / pitch;
        for (size_t i = 0; i < readings.size();) {
            const double lba = static_cast<double>(i);
            if (readings[i] == unscanned) {
                // A data track can share every angular cell with clean audio.
                // Preserve its actual extent without giving it a read severity.
                const size_t first = i;
                while (i < readings.size() && readings[i] == unscanned) ++i;
                skipped += static_cast<int>(i - first);
                gaps.push_back({radius(lba), radius(static_cast<double>(i))});
                continue;
            }
            Cell value;
            if (readings[i] == failed) { ++bad; value = Cell::Bad; }
            else if (readings[i] == review) { ++reviewOnly; value = Cell::Review; }
            else if (readings[i] > 0) { ++weak; value = Cell::Weak; }
            else { ++good; value = Cell::Good; }

            const int band = std::min(bands - 1, static_cast<int>((radius(lba + .5) - innerMm) / bandMm));
            const int start = static_cast<int>((radius(lba) - innerMm) * steps);
            const int stop = static_cast<int>(std::ceil((radius(lba + 1) - innerMm) * steps));
            for (int j = start; j < stop; ++j) {
                auto& cell = cells[band][j % slices];
                cell = std::max(cell, value);
            }
            ++i;
        }
    }
};
