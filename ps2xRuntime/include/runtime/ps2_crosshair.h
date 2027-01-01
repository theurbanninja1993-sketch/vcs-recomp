#ifndef PS2_CROSSHAIR_H
#define PS2_CROSSHAIR_H

#include <algorithm>
#include <cmath>

// Free aim's crosshairs (settings.ini crosshair=<index>): the same shapes for
// the game's picture and for the menu's preview. White with a dark outline,
// drawn here, none of the game's art. New ones go at the end: the index is saved.
inline constexpr const char *kPs2Crosshairs[] = {"Dot", "Vice City", "Cross", "Cross with dot", "Ring",
                                                 "Ring with dot", "T shape", "X", "Chevron"};
inline constexpr int kPs2CrosshairCount = static_cast<int>(sizeof(kPs2Crosshairs) / sizeof(kPs2Crosshairs[0]));

// Canvas: disc(x, y, radius, outline), rect(x0, y0, x1, y1, outline),
// line(x0, y0, x1, y1, width, outline) and ring(x, y, inner, outer, fromDegrees,
// toDegrees, outline). unit: 1/480 of the picture's height, at least 1, times the size chosen.
template <class Canvas>
void ps2DrawCrosshair(Canvas &canvas, int style, float x, float y, float unit)
{
    enum { Up = 1, Down = 2, Left = 4, Right = 8, All = 15 };
    const float cx = std::round(x), cy = std::round(y);
    const float half = std::max(1.0f, std::round(0.65f * unit)); // the bars are an even number of pixels wide: the same on both sides
    const float edge = std::max(1.0f, std::round(0.7f * unit));
    for (const bool outline : {true, false})
    {
        const float grow = outline ? edge : 0.0f;
        const auto dot = [&](float radius) { canvas.disc(cx, cy, radius * unit + (outline ? unit : 0.0f), outline); };
        const auto bars = [&](int which, float from, float to)
        {
            const float a = std::round(from * unit) - grow, b = std::round(to * unit) + grow, w = half + grow;
            if (which & Up)
                canvas.rect(cx - w, cy - b, cx + w, cy - a, outline);
            if (which & Down)
                canvas.rect(cx - w, cy + a, cx + w, cy + b, outline);
            if (which & Left)
                canvas.rect(cx - b, cy - w, cx - a, cy + w, outline);
            if (which & Right)
                canvas.rect(cx + a, cy - w, cx + b, cy + w, outline);
        };
        const auto ring = [&](float inner, float outer) { canvas.ring(cx, cy, inner * unit - grow, outer * unit + grow, 0.0f, 360.0f, outline); };
        const auto fourParts = [&]
        {
            const float more = outline ? 2.8f : 0.0f;
            for (int i = 0; i < 4; ++i)
                canvas.ring(cx, cy, 9.5f * unit - grow, 11.0f * unit + grow, 90.0f * static_cast<float>(i) + 17.0f - more,
                            90.0f * static_cast<float>(i + 1) - 17.0f + more, outline);
        };
        const auto slanted = [&](float dx, float dy, float from, float to)
        {
            const float a = from * unit - grow, b = to * unit + grow;
            canvas.line(cx + dx * a, cy + dy * a, cx + dx * b, cy + dy * b, 2.0f * (half + grow), outline);
        };
        constexpr float kSlant = 0.70710678f;
        switch (style)
        {
        case 1: // as on the PC version of Vice City: a ring in four parts, short marks inside
            fourParts();
            bars(All, 4.5f, 8.5f);
            break;
        case 2:
            bars(All, 3.0f, 9.0f);
            break;
        case 3:
            bars(All, 4.5f, 10.0f);
            dot(1.3f);
            break;
        case 4:
            ring(8.0f, 9.4f);
            break;
        case 5:
            fourParts();
            dot(1.5f);
            break;
        case 6: // nothing above the point aimed at
            bars(Down | Left | Right, 3.0f, 9.0f);
            break;
        case 7:
            for (const float sx : {-kSlant, kSlant})
                for (const float sy : {-kSlant, kSlant})
                    slanted(sx, sy, 3.5f, 9.5f);
            break;
        case 8: // its tip is the point aimed at
            canvas.disc(cx, cy, half + grow, outline);
            slanted(-0.64f, 0.77f, 0.0f, 9.5f);
            slanted(0.64f, 0.77f, 0.0f, 9.5f);
            break;
        default:
            dot(1.5f);
            break;
        }
    }
}

#endif
