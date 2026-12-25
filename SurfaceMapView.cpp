#define NOMINMAX
#include "SurfaceMapView.h"
#include "SurfaceMapPlot.h"
#include "Theme.h"

#include <gdiplus.h>
#include <string>

namespace SurfaceMapView {
namespace {
    using namespace Gdiplus;
    using Cell = SurfaceMapPlot::Cell;
    constexpr float legendWidth = 212;
    constexpr float tau = 2 * std::numbers::pi_v<float>;

    Color Ink(COLORREF c, BYTE alpha = 255) {
        return Color(alpha, GetRValue(c), GetGValue(c), GetBValue(c));
    }

    const Color unscanned(87, 101, 120);
    const Color outside(32, 42, 54);

    Color Swatch(Cell cell) {
        switch (cell) {
        case Cell::Good:      return Color(67, 214, 158);
        case Cell::Review:    return Color(181, 151, 255);
        case Cell::Weak:      return Color(255, 189, 66);
        case Cell::Bad:       return Color(255, 81, 93);
        default:              return Ink(ActiveTheme().outputBg);
        }
    }

    std::wstring Number(int count) {
        auto digits = std::to_wstring(count);
        for (int i = static_cast<int>(digits.size()) - 3; i > 0; i -= 3)
            digits.insert(i, 1, L',');
        return digits;
    }

    void Label(Graphics& g, const Font& font, Color color, float x, float y,
               const wchar_t* text, StringAlignment align = StringAlignmentNear) {
        StringFormat format(StringFormat::GenericTypographic());
        format.SetAlignment(align);
        format.SetLineAlignment(StringAlignmentCenter);
        SolidBrush ink(color);
        g.DrawString(text, -1, &font, PointF(x, y), &format, &ink);
    }

    void Disc(Graphics& g, const SurfaceMapPlot& plot, float cx, float cy, float size, const Font& smallFont) {
        const auto& theme = ActiveTheme();
        const bool clock = size >= 190;
        const float rim = size / 2 - (clock ? 9.f : 2.f);
        const float unit = rim / static_cast<float>(plot.rimMm);
        const float inner = unit * static_cast<float>(plot.innerMm);
        const float outer = unit * static_cast<float>(plot.outerMm);
        const float recorded = unit * static_cast<float>(plot.recordedMm);
        auto bounds = [&](float r) { return RectF(cx - r, cy - r, r * 2, r * 2); };

        // Keep the unwritten rim distinct from data tracks. Paint each audio
        // span at its own radius, even when it shares a band with a gap.
        SolidBrush blank(outside), data(unscanned), center(Ink(theme.outputBg));
        g.FillEllipse(&blank, bounds(rim));
        g.FillEllipse(&data, bounds(recorded));
        auto audio = [&](double a, double b) {
            if (a >= b) return;
            const float r = static_cast<float>((a + b) / 2) * unit;
            Pen green(Swatch(Cell::Good), std::max(2.f, static_cast<float>(b - a) * unit));
            g.DrawEllipse(&green, bounds(r));
        };
        double start = plot.innerMm;
        for (const auto& gap : plot.gaps) {
            audio(start, gap.startMm);
            start = gap.endMm;
        }
        audio(start, plot.recordedMm);
        g.FillEllipse(&center, bounds(inner));

        // A subpixel gap gets a broken hairline, leaving the audio visible.
        Pen narrowGap(unscanned, 1.f);
        narrowGap.SetDashStyle(DashStyleDash);
        for (const auto& gap : plot.gaps) {
            if ((gap.endMm - gap.startMm) * unit < 1)
                g.DrawEllipse(&narrowGap, bounds(static_cast<float>((gap.startMm + gap.endMm) / 2) * unit));
        }

        // Match the inspector's issue overlay. Draw failure arcs last, with
        // enough thickness to keep a single sector visible on small consoles.
        constexpr float degrees = 360.f / SurfaceMapPlot::slices;
        const float band = unit * static_cast<float>(plot.bandMm);
        auto issues = [&](Cell kind) {
            Pen pen(Swatch(kind), std::max(2.5f, band + 1.f));
            for (int row = 0; row < plot.bands; ++row) {
                const auto& cells = plot.cells[row];
                const auto rect = bounds(inner + (row + .5f) * band);
                for (int i = 0; i < plot.slices;) {
                    if (cells[i] != kind) { ++i; continue; }
                    int end = i + 1;
                    while (end < plot.slices && cells[end] == kind) ++end;
                    g.DrawArc(&pen, rect, i * degrees - 90, (end - i) * degrees);
                    i = end;
                }
            }
        };
        if (plot.reviewOnly) issues(Cell::Review);
        if (plot.weak) issues(Cell::Weak);
        if (plot.bad) issues(Cell::Bad);

        Pen grid(Color(132, 8, 24, 32), .8f);
        Pen spoke(Color(142, 8, 24, 32), 1.f);
        Pen outline(Ink(theme.fg, 138), 1.f);
        Pen tick(Ink(theme.dim, 180), 1.f);
        const int rings = size >= 225 ? 16 : size >= 120 ? 8 : 4;
        for (int i = 1; i < rings; ++i) {
            const float r = inner + (outer - inner) * i / rings;
            if (r < recorded) g.DrawEllipse(&grid, bounds(r));
        }
        for (int i = 0; i < 60; ++i) {
            const float angle = i * tau / 60;
            const float x = std::sin(angle), y = -std::cos(angle);
            auto line = [&](Pen& pen, float from, float to) {
                g.DrawLine(&pen, cx + x * from, cy + y * from, cx + x * to, cy + y * to);
            };
            if (i % 5 == 0 && size >= 80) line(spoke, inner, recorded);
            if (!clock) continue;
            line(tick, rim + 2, rim + (i % 5 ? 4 : 7));
            if (i % 15 == 0) {
                const auto hour = std::to_wstring(i ? i / 5 : 12);
                // Put clock labels in the unused hub so they take no space
                // away from the disc and never obscure the measured area.
                Label(g, smallFont, Ink(theme.fg), cx + x * (inner - 12), cy + y * (inner - 12),
                      hour.c_str(), StringAlignmentCenter);
            }
        }
        if (recorded - inner > 3) g.DrawEllipse(&outline, bounds(inner));
        for (const float r : {rim, unit * 7.5f})
            g.DrawEllipse(&outline, bounds(r));
    }
}

void Draw(HDC dc, const SurfaceMapPlot& plot, int y, int width, int height, UINT dpi, bool selected) {
    if (width < 1 || height < 1) return;
    const auto& theme = ActiveTheme();
    Graphics g(dc);
    g.SetClip(Rect(0, y, width, height));
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    if (selected) {
        SolidBrush bg(Ink(theme.selection));
        g.FillRectangle(&bg, 0, y, width, height);
    }
    const float scale = std::max(1.f, std::min({dpi / 96.f, height / 225.f, width / 320.f}));
    g.TranslateTransform(0, static_cast<float>(y));
    g.ScaleTransform(scale, scale);
    const float w = width / scale, h = height / scale;
    // Stack the legend when it would squeeze the disc against the left edge.
    const float beside = std::min(w - legendWidth - 48, h - 6);
    const int count = plot.reviewOnly ? 5 : 4;
    const int rows = (count + 1) / 2;
    const float extra = plot.reviewOnly ? 22.f : 0.f;
    const float above = std::min(w - 6, h - 82 - extra);
    const bool wide = w >= 400 && beside >= above;
    const bool compact = wide && h < 210;
    const bool mini = h < (wide ? 112 + extra : 185 + extra);
    const Font smallFont(L"Segoe UI", 12, FontStyleRegular, UnitPixel);
    const Font body(L"Segoe UI", 14, FontStyleRegular, UnitPixel);
    const Font heading(L"Segoe UI", 16, FontStyleBold, UnitPixel);

    struct Entry { Color color; const wchar_t* label; int count; };
    const Entry entries[] = {
        {Swatch(Cell::Good), L"Good", plot.good},
        {Swatch(Cell::Weak), wide ? L"Weak (C2)" : L"Weak", plot.weak},
        {Swatch(Cell::Bad), wide && !mini ? L"Bad (read failed)" : L"Bad", plot.bad},
        {unscanned, L"Unscanned", plot.skipped},
        {Swatch(Cell::Review), L"Review", plot.reviewOnly}
    };
    auto entry = [&](const Entry& e, const Font& font, float x, float y, float end) {
        SolidBrush ink(e.color);
        g.FillRectangle(&ink, x, y - 5, 10.f, 10.f);
        Label(g, font, Ink(theme.fg), x + 17, y, e.label);
        Label(g, font, Ink(theme.bright), end, y, Number(e.count).c_str(), StringAlignmentFar);
    };
    if (mini) {
        // Short Overview panes get a two-column key. On very narrow panes the
        // text summary immediately above the plot already provides the totals.
        const float col = std::min(184.f, (w - h - 20) / 2);
        const bool key = col >= 142 && h >= rows * 18;
        const float size = std::min(w, h) - 2;
        if (size < 10) return;
        const float left = (w - size - (key ? col * 2 + 16 : 0)) / 2;
        Disc(g, plot, left + size / 2, h / 2, size, smallFont);
        if (key) {
            for (int i = 0; i < count; ++i) {
                const float x = left + size + 16 + (i % 2) * col;
                const float rowY = h / 2 + (i / 2 - (rows-1) * .5f) * std::min(24.f, h / rows);
                entry(entries[i], smallFont, x, rowY, x + col - 12);
            }
        }
        return;
    }
    const float size = wide ? beside : above;
    if (size < 32) return;
    const float left = (w - size - (wide ? legendWidth + 28 : 0)) / 2;
    Disc(g, plot, left + size / 2, wide ? h / 2 : (h - 74 - extra) / 2, size, smallFont);
    const float step = std::min(34.f, (h - (compact ? 44 : 106)) / count);
    const float top = (h - step * count) / 2 + (compact ? 0 : 4);
    const float x = left + size + 28;
    Pen rule(Ink(theme.dim, 110), 1);
    if (compact) {
        Label(g, body, Ink(theme.bright), x, top - 11, L"Disc surface");
    } else if (wide) {
        Label(g, heading, Ink(theme.bright), x, top - 42, L"Disc surface");
        const int scanned = plot.good + plot.reviewOnly + plot.weak + plot.bad;
        const auto total = Number(scanned) + (scanned == 1 ? L" sector scanned" : L" sectors scanned");
        Label(g, body, Ink(theme.fg), x, top - 20, total.c_str());
        g.DrawLine(&rule, x, top - 3, x + legendWidth, top - 3);
    }
    const float col = std::min(196.f, (w - 16) / 2);
    for (int i = 0; i < count; ++i) {
        const float lx = wide ? x : w / 2 - col + (i % 2) * col + 3;
        const float ly = wide ? top + (i + .5f) * step : h - 62 - extra + (i / 2) * 22.f;
        const float end = lx + (wide ? legendWidth : col - 12);
        const auto& font = (wide && h >= 140) || (!wide && col >= 170) ? body : smallFont;
        entry(entries[i], font, lx, ly, end);
    }
    if (compact) {
        Label(g, smallFont, Ink(theme.dim), x, top + step * count + 11, L"Positions are estimates");
    } else if (wide) {
        const float bottom = top + step * count;
        g.DrawLine(&rule, x, bottom + 3, x + legendWidth, bottom + 3);
        SolidBrush blank(outside);
        g.FillRectangle(&blank, x, bottom + 15, 10.f, 10.f);
        Label(g, smallFont, Ink(theme.fg), x + 17, bottom + 20, L"Outside recording");
        Label(g, smallFont, Ink(theme.dim), x, bottom + 38, L"Positions are estimates");
    } else {
        Label(g, smallFont, Ink(theme.dim), w / 2, h - 14, L"Dark rim beyond recording  ·  Estimates", StringAlignmentCenter);
    }
}
}
