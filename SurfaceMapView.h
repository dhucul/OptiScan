#pragma once
#include <windows.h>
#include <algorithm>

struct SurfaceMapPlot;

namespace SurfaceMapView {
    // Use complete text rows and the same top margin as the output control.
    // Even a short Overview pane must show both edges of the disc at once.
    inline int Rows(int width, int height, int lineHeight, UINT dpi) {
        const float scale = dpi / 96.f;
        // Use the full viewport. A tall, narrow pane needs at most a disc
        // as wide as the pane plus the two-row legend below it.
        const int target = width + static_cast<int>(80 * scale);
        return std::max(1, std::min(height, target) / lineHeight);
    }

    void Draw(HDC dc, const SurfaceMapPlot& plot, int y, int width, int height, UINT dpi, bool selected);
}
