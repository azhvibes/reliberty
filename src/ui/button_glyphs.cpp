#include "button_glyphs.h"

#include <liberation_sans.h>
#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <string_view>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include <imstb_truetype.h>

namespace
{
    // Everything is laid out on a square of 64 units, the size of the game's own pictures.
    constexpr float kUnits = 64.0f, kMiddle = kUnits * 0.5f;

    struct Point { float x, y; };
    struct Rgb { float r, g, b; };
    constexpr Rgb Color(uint32_t rgb) { return { float(rgb >> 16 & 255) / 255.0f, float(rgb >> 8 & 255) / 255.0f, float(rgb & 255) / 255.0f }; }

    // The game's plates (LB, START) and discs (sticks, d-pad).
    constexpr Rgb kLight = Color(0xE6E6E6), kEdge = Color(0x8E8E8E), kBlack = Color(0x000000), kDisc = Color(0x4A4A4A), kDark = Color(0x2A2A2A);

    const stbtt_fontinfo& Font()
    {
        static const stbtt_fontinfo s_font = []
        {
            stbtt_fontinfo font{};
            stbtt_InitFont(&font, g_liberationSansBold, 0);
            return font;
        }();
        return s_font;
    }

    int NextCodepoint(std::string_view text, size_t& at)
    {
        const uint8_t lead = uint8_t(text[at++]);
        int extra = lead >= 0xF0 ? 3 : lead >= 0xE0 ? 2 : lead >= 0xC0 ? 1 : 0;
        int code = extra == 0 ? lead : lead & (0x3F >> extra);
        while (extra-- > 0 && at < text.size())
            code = code << 6 | (uint8_t(text[at++]) & 0x3F);
        return code;
    }

    float TextWidth(std::string_view text, float size)
    {
        const float scale = stbtt_ScaleForMappingEmToPixels(&Font(), size);
        float width = 0.0f;
        for (size_t at = 0; at < text.size();)
        {
            int advance, bearing;
            stbtt_GetCodepointHMetrics(&Font(), NextCodepoint(text, at), &advance, &bearing);
            width += float(advance) * scale;
        }
        return width;
    }

    // Signed distances, negative inside.
    float RoundedBox(Point p, float x0, float y0, float x1, float y1, float radius)
    {
        const float dx = std::fabs(p.x - (x0 + x1) * 0.5f) - (x1 - x0) * 0.5f + radius;
        const float dy = std::fabs(p.y - (y0 + y1) * 0.5f) - (y1 - y0) * 0.5f + radius;
        return std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f)) + std::min(std::max(dx, dy), 0.0f) - radius;
    }

    float Circle(Point p, float x, float y, float radius) { return std::hypot(p.x - x, p.y - y) - radius; }

    float Segment(Point p, Point a, Point b)
    {
        const float bx = b.x - a.x, by = b.y - a.y, px = p.x - a.x, py = p.y - a.y;
        const float t = std::clamp((px * bx + py * by) / (bx * bx + by * by), 0.0f, 1.0f);
        return std::hypot(px - bx * t, py - by * t);
    }

    float Polygon(Point p, std::initializer_list<Point> points)
    {
        const Point* v = points.begin();
        const size_t n = points.size();
        float distance = 1e9f;
        bool inside = false;
        for (size_t i = 0, j = n - 1; i < n; j = i++)
        {
            distance = std::min(distance, Segment(p, v[i], v[j]));
            if ((v[i].y > p.y) != (v[j].y > p.y) && p.x < (v[j].x - v[i].x) * (p.y - v[i].y) / (v[j].y - v[i].y) + v[i].x)
                inside = !inside;
        }
        return inside ? -distance : distance;
    }

    class Painter
    {
        struct Pixel { float r = 0, g = 0, b = 0, a = 0; }; // premultiplied
        uint32_t m_width, m_height;
        float m_scale;
        std::vector<Pixel> m_pixels;

        void Blend(uint32_t x, uint32_t y, Rgb color, float alpha)
        {
            Pixel& p = m_pixels[size_t(y) * m_width + x];
            p = { color.r * alpha + p.r * (1 - alpha), color.g * alpha + p.g * (1 - alpha), color.b * alpha + p.b * (1 - alpha), alpha + p.a * (1 - alpha) };
        }

    public:
        Painter(float units, uint32_t height) : m_width(uint32_t(std::ceil(units * float(height) / kUnits))), m_height(height),
            m_scale(float(height) / kUnits), m_pixels(size_t(m_width) * height) {}

        template<typename Distance>
        void Fill(Rgb color, Distance&& distance)
        {
            for (uint32_t y = 0; y < m_height; y++)
                for (uint32_t x = 0; x < m_width; x++)
                    if (const float alpha = std::clamp(0.5f - distance(Point{ (float(x) + 0.5f) / m_scale, (float(y) + 0.5f) / m_scale }) * m_scale, 0.0f, 1.0f); alpha > 0.0f)
                        Blend(x, y, color, alpha);
        }

        // Centred on (centre, middle) by the height of its capitals.
        void Text(float centre, float middle, std::string_view text, float size, Rgb color)
        {
            constexpr float kCapitals = 0.729f; // of the em, Liberation Sans Bold
            const float scale = stbtt_ScaleForMappingEmToPixels(&Font(), size * m_scale);
            float x = (centre - TextWidth(text, size) * 0.5f) * m_scale;
            const float baseline = std::round((middle + size * kCapitals * 0.5f) * m_scale);
            for (size_t at = 0; at < text.size();)
            {
                const int code = NextCodepoint(text, at);
                int advance, bearing, width = 0, height = 0, left = 0, top = 0;
                stbtt_GetCodepointHMetrics(&Font(), code, &advance, &bearing);
                const float whole = std::floor(x);
                if (uint8_t* bitmap = stbtt_GetCodepointBitmapSubpixel(&Font(), scale, scale, x - whole, 0.0f, code, &width, &height, &left, &top))
                {
                    for (int row = 0; row < height; row++)
                        for (int column = 0; column < width; column++)
                        {
                            const int px = int(whole) + left + column, py = int(baseline) + top + row;
                            if (px >= 0 && py >= 0 && px < int(m_width) && py < int(m_height))
                                Blend(uint32_t(px), uint32_t(py), color, float(bitmap[row * width + column]) / 255.0f);
                        }
                    stbtt_FreeBitmap(bitmap, nullptr);
                }
                x += float(advance) * scale;
            }
        }

        // A triangle like the game's arrows, its middle at (x, y).
        void Arrow(float x, float y, char direction, float size, Rgb color)
        {
            const float s = size * 0.5f, w = size * 0.5f;
            Fill(color, [&](Point p)
            {
                switch (direction)
                {
                case 'U': return Polygon(p, { { x, y - s }, { x + w, y + s }, { x - w, y + s } });
                case 'D': return Polygon(p, { { x, y + s }, { x + w, y - s }, { x - w, y - s } });
                case 'L': return Polygon(p, { { x - s, y }, { x + s, y - w }, { x + s, y + w } });
                default:  return Polygon(p, { { x + s, y }, { x - s, y - w }, { x - s, y + w } });
                }
            });
        }

        ButtonGlyphs::Image Finish() const
        {
            ButtonGlyphs::Image image{ m_width, m_height, std::vector<uint8_t>(m_pixels.size() * 4) };
            const auto byte = [](float v) { return uint8_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
            for (size_t i = 0; i < m_pixels.size(); i++)
            {
                const Pixel& p = m_pixels[i];
                // Where nothing is drawn, the colour the neighbours fade out with (filtering mixes it in).
                const Rgb color = p.a > 0.0f ? Rgb{ p.r / p.a, p.g / p.a, p.b / p.a } : kDisc;
                image.rgba[i * 4 + 0] = byte(color.r);
                image.rgba[i * 4 + 1] = byte(color.g);
                image.rgba[i * 4 + 2] = byte(color.b);
                image.rgba[i * 4 + 3] = byte(p.a);
            }
            return image;
        }
    };

    std::vector<std::string_view> Split(std::string_view text, char separator)
    {
        std::vector<std::string_view> parts;
        for (size_t at = 0; at <= text.size();)
        {
            const size_t end = std::min(text.find(separator, at), text.size());
            parts.push_back(text.substr(at, end - at));
            at = end + 1;
        }
        return parts;
    }

    char ArrowOf(std::string_view label)
    {
        return label == "Up" ? 'U' : label == "Down" ? 'D' : label == "Left" ? 'L' : label == "Right" ? 'R' : 0;
    }

    constexpr float kLetter = 42.0f, kWord = 31.0f, kArrow = 26.0f, kKeyGap = 12.0f;

    // Labels of one character stand alone in the size of the game's letters, words are smaller.
    float LabelSize(std::string_view label)
    {
        return label.size() == 1 || (uint8_t(label[0]) >= 0xC0 && label.size() <= 4) ? kLetter : kWord;
    }

    float LabelWidth(std::string_view label)
    {
        return ArrowOf(label) != 0 ? kArrow : TextWidth(label, LabelSize(label));
    }

    void DrawKey(Painter& painter, float x, float width, const std::vector<std::string_view>& labels)
    {
        // A key cap: its top face, and its front edge showing below.
        painter.Fill(kEdge, [&](Point p) { return RoundedBox(p, x + 2, 3, x + width - 2, 61, 11); });
        painter.Fill(kLight, [&](Point p) { return RoundedBox(p, x + 2, 3, x + width - 2, 54, 11); });
        float total = kKeyGap * float(labels.size() - 1);
        for (const std::string_view label : labels)
            total += LabelWidth(label);
        float at = x + (width - total) * 0.5f;
        for (const std::string_view label : labels)
        {
            const float w = LabelWidth(label);
            if (const char arrow = ArrowOf(label))
                painter.Arrow(at + w * 0.5f, 28.5f, arrow, kArrow, kBlack);
            else
                painter.Text(at + w * 0.5f, 28.5f, label, LabelSize(label), kBlack);
            at += w + kKeyGap;
        }
    }

    void DrawMouse(Painter& painter, float x, std::string_view what)
    {
        const bool wheel = what == "up" || what == "down", moves = !what.empty() && what.find_first_not_of("UDLR") == std::string_view::npos;
        const float cx = x + (wheel ? 25.0f : kMiddle), half = moves ? 12.0f : 20.0f, top = moves ? 14.0f : 3.0f, bottom = moves ? 50.0f : 61.0f;
        const float split = top + (bottom - top) * 0.45f, line = moves ? 3.0f : 4.0f;
        const auto body = [&](Point p) { return RoundedBox(p, cx - half, top, cx + half, bottom, half * 0.95f); };
        painter.Fill(kLight, body);
        painter.Fill(kDark, [&](Point p) { return body(p) + line; });
        const auto button = [&](bool right)
        {
            painter.Fill(kLight, [&](Point p) { return std::max({ body(p) + line * 0.5f, p.y - split, right ? cx - p.x : p.x - cx }); });
        };
        if (what == "left" || what == "right")
            button(what == "right");
        painter.Fill(kLight, [&](Point p) { return std::max(body(p), std::fabs(p.y - split) - line * 0.5f); });
        if (!wheel && what != "middle")
            painter.Fill(kLight, [&](Point p) { return std::max(body(p), std::max(std::fabs(p.x - cx) - line * 0.5f, p.y - split)); });
        if (wheel || what == "middle")
        {
            painter.Fill(kDark, [&](Point p) { return RoundedBox(p, cx - 9, top + 6, cx + 9, split + 8, 9); });
            painter.Fill(kLight, [&](Point p) { return RoundedBox(p, cx - 5.5f, top + 9, cx + 5.5f, split + 5, 5.5f); });
        }
        if (wheel)
            painter.Arrow(x + 55.0f, kMiddle, what == "up" ? 'U' : 'D', 17.0f, kLight);
        if (what == "4" || what == "5")
            painter.Text(cx, 44.0f, what, 24.0f, kLight);
        if (moves)
        {
            constexpr float kReach = 25.0f, kSize = 11.0f;
            for (const char direction : what)
                painter.Arrow(cx + (direction == 'L' ? -kReach : direction == 'R' ? kReach : 0.0f),
                    kMiddle + (direction == 'U' ? -kReach - 1.0f : direction == 'D' ? kReach + 1.0f : 0.0f), direction, kSize, kLight);
        }
    }

    void DrawFace(Painter& painter, float x, std::string_view what)
    {
        constexpr float kHalf = 2.9f; // half the stroke
        const float cx = x + kMiddle;
        painter.Fill(kDark, [&](Point p) { return Circle(p, cx, kMiddle, 30.0f); });
        if (what == "cross")
            painter.Fill(Color(0x8AB4F5), [&](Point p) { return std::min(Segment(p, { cx - 13, 19 }, { cx + 13, 45 }), Segment(p, { cx + 13, 19 }, { cx - 13, 45 })) - kHalf; });
        else if (what == "circle")
            painter.Fill(Color(0xF4605C), [&](Point p) { return std::fabs(Circle(p, cx, kMiddle, 15.5f)) - kHalf; });
        else if (what == "square")
            painter.Fill(Color(0xEC94CC), [&](Point p) { return std::fabs(RoundedBox(p, cx - 13.5f, 18.5f, cx + 13.5f, 45.5f, 1.0f)) - kHalf; });
        else
            painter.Fill(Color(0x4FD3A8), [&](Point p) { return std::fabs(Polygon(p, { { cx, 14.5f }, { cx + 16.5f, 42.0f }, { cx - 16.5f, 42.0f } })) - kHalf; });
    }

    void DrawDpad(Painter& painter, float x, std::string_view lit)
    {
        // Four separate arms, each a rounded square with a point towards the middle.
        const float cx = x + kMiddle;
        for (const char arm : { 'U', 'D', 'L', 'R' })
        {
            const auto distance = [&](Point p)
            {
                float dx = p.x - cx, dy = p.y - kMiddle; // turned so that the arm points up
                if (arm == 'D') dy = -dy;
                else if (arm == 'L') std::swap(dx, dy);
                else if (arm == 'R') { std::swap(dx, dy); dy = -dy; }
                return Polygon({ dx, dy }, { { -7.5f, -28 }, { 7.5f, -28 }, { 7.5f, -13.5f }, { 0, -6 }, { -7.5f, -13.5f } }) - 2.5f;
            };
            const bool on = lit.find(arm) != std::string_view::npos;
            painter.Fill(on ? kLight : Color(0x5A5A5A), distance);
            if (!on)
                painter.Fill(kDisc, [&](Point p) { return distance(p) + 2.0f; });
        }
    }

    float Width(std::string_view kind, std::string_view what)
    {
        if (kind == "key")
        {
            const std::vector<std::string_view> labels = Split(what, '\t');
            float width = 28.0f + kKeyGap * float(labels.size() - 1);
            for (const std::string_view label : labels)
                width += LabelWidth(label);
            return std::max(kUnits, std::ceil(width));
        }
        if (kind == "pill")
            return std::max(kUnits, std::ceil(TextWidth(what, 26.0f) + 32.0f));
        return kUnits;
    }

    void DrawOne(Painter& painter, float x, float width, std::string_view kind, std::string_view what)
    {
        const float cx = x + width * 0.5f;
        if (kind == "key")
            DrawKey(painter, x, width, Split(what, '\t'));
        else if (kind == "mouse")
            DrawMouse(painter, x, what);
        else if (kind == "face")
            DrawFace(painter, x, what);
        else if (kind == "dpad")
            DrawDpad(painter, x, what);
        else if (kind == "stick")
        {
            painter.Fill(kDisc, [&](Point p) { return Circle(p, cx, kMiddle, 30.0f); });
            painter.Text(cx, kMiddle, what, 34.0f, kLight);
        }
        else if (kind == "trigger")
        {
            // Rounder at the top, as seen from the front.
            painter.Fill(kLight, [&](Point p) { return std::max(RoundedBox(p, cx - 23, 2, cx + 23, 80, 19), RoundedBox(p, cx - 23, -20, cx + 23, 62, 7)); });
            painter.Text(cx, 34.0f, what, 35.0f, kBlack);
        }
        else if (kind == "shoulder")
        {
            painter.Fill(kLight, [&](Point p) { return RoundedBox(p, cx - 30, 12, cx + 30, 52, 11); });
            painter.Text(cx, kMiddle, what, 36.0f, kBlack);
        }
        else // pill
        {
            painter.Fill(kLight, [&](Point p) { return RoundedBox(p, x + 2, 12, x + width - 2, 52, 20); });
            painter.Text(cx, kMiddle, what, 26.0f, kBlack);
        }
    }
}

ButtonGlyphs::Image ButtonGlyphs::Draw(const std::string& spec, uint32_t height)
{
    const auto part = [](std::string_view line)
    {
        const size_t colon = std::min(line.find(':'), line.size());
        return std::pair{ line.substr(0, colon), line.substr(std::min(colon + 1, line.size())) };
    };
    const std::vector<std::string_view> lines = Split(spec, '\n');
    float width = 0.0f;
    for (const std::string_view line : lines)
        width += Width(part(line).first, part(line).second);
    Painter painter(width, height);
    float x = 0.0f;
    for (const std::string_view line : lines)
    {
        const auto [kind, what] = part(line);
        const float w = Width(kind, what);
        DrawOne(painter, x, w, kind, what);
        x += w;
    }
    return painter.Finish();
}
