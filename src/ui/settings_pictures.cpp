#include "settings_pictures.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace
{
    using MenuKit::Canvas;
    using MenuKit::Color;
    using MenuKit::Rect;

    // A grey image of columns x rows values (0..1), as large squares or blended between their middles.
    template<typename F>
    void Image(const Canvas& c, const Rect& r, int columns, int rows, bool blended, F&& value)
    {
        const auto grey = [&](int x, int y)
        {
            const uint32_t v = uint32_t(std::clamp(value(x, y), 0.0f, 1.0f) * 255.0f + 0.5f);
            return IM_COL32(v, v, v, 255);
        };
        ImDrawList* list = c.list;
        const ImVec2 uv = list->_Data->TexUvWhitePixel;
        const ImVec2 from = c.At(r.x, r.y), to = c.At(r.Right(), r.Bottom());
        const ImVec2 cell((to.x - from.x) / float(columns), (to.y - from.y) / float(rows));
        if (!blended)
        {
            for (int y = 0; y < rows; y++)
            {
                // Runs of one shade are one rectangle.
                for (int x = 0, start = 0; x < columns; x = start)
                {
                    const ImU32 color = grey(x, y);
                    for (start = x + 1; start < columns && grey(start, y) == color; start++) {}
                    const ImVec2 a(from.x + cell.x * float(x), from.y + cell.y * float(y));
                    const ImVec2 b(from.x + cell.x * float(start), a.y + cell.y);
                    list->PrimReserve(6, 4);
                    list->PrimRect(a, b, color);
                }
            }
            return;
        }
        // One vertex per value; the outer half cells keep the edge's shade.
        const int across = columns + 2, down = rows + 2;
        list->PrimReserve((across - 1) * (down - 1) * 6, across * down);
        const unsigned int base = list->_VtxCurrentIdx;
        const auto place = [](int i, int count) { return std::clamp(float(i) - 0.5f, 0.0f, float(count)); };
        for (int y = 0; y < down; y++)
            for (int x = 0; x < across; x++)
                list->PrimWriteVtx(ImVec2(from.x + cell.x * place(x, columns), from.y + cell.y * place(y, rows)), uv,
                    grey(std::clamp(x - 1, 0, columns - 1), std::clamp(y - 1, 0, rows - 1)));
        for (int y = 0; y + 1 < down; y++)
        {
            for (int x = 0; x + 1 < across; x++)
            {
                const unsigned int a = base + unsigned(y * across + x), b = a + unsigned(across);
                for (const unsigned int i : { a, a + 1, b + 1, a, b + 1, b })
                    list->PrimWriteIdx(ImDrawIdx(i));
            }
        }
    }

    void Resolution(const Canvas& c, const Rect& r, int option, ImU32 accent)
    {
        static constexpr float kSizes[][2] = { { 1280.0f, 720.0f }, { 1920.0f, 1080.0f }, { 2560.0f, 1440.0f }, { 3840.0f, 2160.0f } };
        const float unit = (r.h - 24.0f) / 2160.0f, left = r.x + (r.w - 3840.0f * unit) * 0.5f, bottom = r.Bottom() - 12.0f;
        for (int i = 3; i >= 0; i--)
        {
            const Rect size{ left, bottom - kSizes[i][1] * unit, kSizes[i][0] * unit, kSizes[i][1] * unit };
            c.Fill(size, i == option ? accent : i < option ? Color(0x000000, 0.16f) : Color(0x1D1D1D));
            c.Frame(size, i == option ? accent : Color(0x555555), 2.0f);
        }
    }

    void Aspect(const Canvas& c, const Rect& r, int option, ImU32 accent)
    {
        const float height = r.h * 0.74f, width = height * 21.0f / 9.0f;
        const Rect screen{ r.x + (r.w - width) * 0.5f, r.y + (r.h - height) * 0.5f, width, height };
        const float imageWidth = option == 1 ? width : height * 16.0f / 9.0f, stretch = imageWidth / (height * 16.0f / 9.0f);
        c.Fill(screen, Color(0x000000));
        c.Fill({ r.x + (r.w - imageWidth) * 0.5f, screen.y, imageWidth, height }, Color(0x3A3A3A));
        c.list->AddEllipseFilled(c.At(r.x + r.w * 0.5f, screen.Middle()), ImVec2(height * 0.306f * stretch * c.scale, height * 0.306f * c.scale), accent);
        c.Frame(screen, Color(0x999999), 3.0f);
    }

    void Scaling(const Canvas& c, const Rect& r, int option)
    {
        Image(c, r, 64, 20, option == 1, [](int x, int y)
        {
            const float dx = float(x) - 32.0f, dy = float(y) - 10.0f;
            return std::hypot(dx, dy) < 7.0f ? 0.82f : std::fabs(dy - dx * 0.3f) < 1.0f ? 0.5f : 0.1f;
        });
    }

    void AntiAliasing(const Canvas& c, const Rect& r, int option)
    {
        const int samples = option == 0 ? 1 : option == 1 ? 2 : 4;
        const float spread = option == 3 ? 1.7f : 1.0f;
        Image(c, r, 94, 29, false, [&](int x, int y)
        {
            float sum = 0.0f;
            for (int a = 0; a < samples; a++)
                for (int b = 0; b < samples; b++)
                {
                    const float px = float(x) + (float(a) + 0.5f) / float(samples) * spread, py = float(y) + (float(b) + 0.5f) / float(samples) * spread;
                    sum += py - (7.0f + px * 0.17f) < 0.0f ? 0.12f : 0.72f;
                }
            return sum / float(samples * samples);
        });
    }

    // A road running away from the viewer, blurrier with less filtering.
    void Anisotropic(const Canvas& c, const Rect& r, int option)
    {
        constexpr int kColumns = 250, kRows = 76;
        static constexpr float kLevels[] = { 1.0f, 2.0f, 4.0f, 8.0f, 16.0f };
        const float level = kLevels[std::clamp(option, 0, 4)];
        Image(c, r, kColumns, kRows, true, [&](int column, int row)
        {
            const float z = 1.0f / (float(row) / float(kRows) + 0.035f), x = (float(column) - kColumns * 0.5f) * z / 46.5f, y = z * 2.2f;
            const float blur = std::min(1.0f, z * z / (level * 26.0f));
            const float line = std::fabs(x - std::floor(x) - 0.5f) < 0.06f ? 1.0f : 0.0f;
            const float road = (int(std::floor(y * 2.0f)) & 1) != 0 ? 0.34f : 0.2f;
            return road * (1.0f - blur) + 0.27f * blur + (line * (1.0f - blur) + 0.12f * blur) * 0.55f;
        });
    }

    void Shadow(const Canvas& c, const Rect& r, int option)
    {
        Image(c, r, 48, 15, option == 1, [](int column, int row)
        {
            const float x = float(column), y = float(row);
            const float edge = std::max(std::fabs(x - 24.0f) - 13.0f, y < 9.0f ? 9.0f - y : -1.0f) + std::sin(x * 0.6f) * 1.4f + std::sin(y * 0.8f);
            return edge < 0.0f ? 0.14f : 0.62f;
        });
    }
}

void SettingsPictures::Draw(const Canvas& c, const Rect& r, Picture picture, int option, ImU32 accent)
{
    c.Fill(r, Color(0x141414));
    switch (picture)
    {
    case Picture::Resolution:   Resolution(c, r, option, accent); break;
    case Picture::Aspect:       Aspect(c, r, option, accent); break;
    case Picture::Scaling:      Scaling(c, r, option); break;
    case Picture::AntiAliasing: AntiAliasing(c, r, option); break;
    case Picture::Anisotropic:  Anisotropic(c, r, option); break;
    case Picture::Shadow:       Shadow(c, r, option); break;
    default: break;
    }
}
