#include "menu_kit.h"

#include <liberation_sans.h>
#include <xbox.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>

namespace
{
    using namespace MenuKit;

    std::mutex g_mutex;
    std::vector<Key> g_keys;
    std::atomic<bool> g_usingPad{ false };
    std::atomic<bool> g_playStationPad{ false };

    // Pad (the thread that draws).
    uint16_t g_previous = 0;
    bool g_prime = true; // the next SetPad only notes what is held
    int64_t g_repeatAt = 0;
    constexpr uint16_t kDirections = XAMINPUT_GAMEPAD_DPAD_UP | XAMINPUT_GAMEPAD_DPAD_DOWN | XAMINPUT_GAMEPAD_DPAD_LEFT | XAMINPUT_GAMEPAD_DPAD_RIGHT;

    constexpr std::pair<uint16_t, Key> kPadKeys[] =
    {
        { XAMINPUT_GAMEPAD_DPAD_UP, Key::Up }, { XAMINPUT_GAMEPAD_DPAD_DOWN, Key::Down },
        { XAMINPUT_GAMEPAD_DPAD_LEFT, Key::Left }, { XAMINPUT_GAMEPAD_DPAD_RIGHT, Key::Right },
        { XAMINPUT_GAMEPAD_A, Key::Accept }, { XAMINPUT_GAMEPAD_B, Key::Back }, { XAMINPUT_GAMEPAD_BACK, Key::Back },
        { XAMINPUT_GAMEPAD_X, Key::Default }, { XAMINPUT_GAMEPAD_Y, Key::Scope },
        { XAMINPUT_GAMEPAD_LEFT_SHOULDER, Key::PrevTab }, { XAMINPUT_GAMEPAD_RIGHT_SHOULDER, Key::NextTab },
    };

    int64_t NowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // Liberation Sans baked at these heights in pixels; text uses the nearest one that is not
    // smaller, so it is only ever scaled down, by a third at most.
    constexpr float kBoldSizes[] = { 18.0f, 26.0f, 36.0f, 52.0f, 76.0f, 112.0f };
    constexpr float kRegularSizes[] = { 18.0f, 26.0f, 36.0f, 52.0f };
    ImFont* g_bold[std::size(kBoldSizes)] = {};
    ImFont* g_regular[std::size(kRegularSizes)] = {};

    // ImGui measures a font from its ascent to its descent; a design measures the em.
    constexpr float kFontHeight = 0.905273f + 0.211914f;

    struct FontAt { ImFont* font; float size; };
    FontAt FontFor(const Canvas& canvas, float size, bool bold)
    {
        const float height = size * kFontHeight * canvas.scale;
        const auto pick = [&](ImFont* const* fonts, const float* sizes, size_t count) -> ImFont*
        {
            for (size_t i = 0; i < count; i++)
                if (sizes[i] >= height * canvas.pixels - 0.5f)
                    return fonts[i];
            return fonts[count - 1];
        };
        return { bold ? pick(g_bold, kBoldSizes, std::size(kBoldSizes)) : pick(g_regular, kRegularSizes, std::size(kRegularSizes)), height };
    }
}

bool MenuKit::OnKeyDown(SDL_Keycode code, bool repeat)
{
    Key key;
    switch (code)
    {
    case SDLK_UP:        key = Key::Up; break;
    case SDLK_DOWN:      key = Key::Down; break;
    case SDLK_LEFT:      key = Key::Left; break;
    case SDLK_RIGHT:     key = Key::Right; break;
    case SDLK_RETURN:
    case SDLK_KP_ENTER:
    case SDLK_SPACE:     key = Key::Accept; break;
    case SDLK_ESCAPE:
    case SDLK_BACKSPACE: key = Key::Back; break;
    case SDLK_DELETE:
    case SDLK_X:         key = Key::Default; break;
    case SDLK_TAB:
    case SDLK_Y:         key = Key::Scope; break;
    case SDLK_Q:         key = Key::PrevTab; break;
    case SDLK_E:         key = Key::NextTab; break;
    default:             return false;
    }
    g_usingPad = false;
    if (!repeat || key <= Key::Right)
        Push(key);
    return true;
}

void MenuKit::SetPad(uint16_t buttons, float x, float y)
{
    constexpr float kStick = 0.6f;
    if (std::fabs(x) > std::fabs(y))
        buttons |= x > kStick ? XAMINPUT_GAMEPAD_DPAD_RIGHT : x < -kStick ? XAMINPUT_GAMEPAD_DPAD_LEFT : 0;
    else
        buttons |= y > kStick ? XAMINPUT_GAMEPAD_DPAD_UP : y < -kStick ? XAMINPUT_GAMEPAD_DPAD_DOWN : 0;

    if (g_prime)
    {
        g_prime = false;
        g_previous = buttons;
        g_repeatAt = INT64_MAX;
        return;
    }
    const int64_t now = NowMs();
    uint16_t pressed = buttons & ~g_previous;
    if ((pressed & kDirections) != 0)
        g_repeatAt = now + 380;
    else if ((buttons & kDirections) != 0 && now >= g_repeatAt)
    {
        pressed |= buttons & kDirections;
        g_repeatAt = now + 90;
    }
    g_previous = buttons;
    if (pressed == 0)
        return;
    for (const auto& [button, key] : kPadKeys)
    {
        if ((pressed & button) != 0)
        {
            g_usingPad = true;
            Push(key);
        }
    }
}

void MenuKit::SetUsingPad(bool pad)
{
    g_usingPad = pad;
}

void MenuKit::SetPlayStationPad(bool playStation)
{
    g_playStationPad = playStation;
}

bool MenuKit::PadHeld()
{
    return (g_previous & kDirections) != 0;
}

void MenuKit::Push(Key key)
{
    std::lock_guard lock(g_mutex);
    g_keys.push_back(key);
}

bool MenuKit::PushNamed(std::string_view name)
{
    constexpr const char* kNames[] = { "up", "down", "left", "right", "accept", "back", "default", "scope", "prev", "next" };
    for (size_t i = 0; i < std::size(kNames); i++)
    {
        if (name == kNames[i])
        {
            Push(Key(i));
            return true;
        }
    }
    return false;
}

std::vector<Key> MenuKit::TakeKeys()
{
    std::lock_guard lock(g_mutex);
    return std::exchange(g_keys, {});
}

void MenuKit::Reset()
{
    std::lock_guard lock(g_mutex);
    g_keys.clear();
    g_prime = true;
}

void MenuKit::AddFonts(ImFontAtlas* atlas)
{
    // Latin, dashes, quotes, the ellipsis and arrows; the largest sizes (titles) without accents.
    static constexpr ImWchar kAll[] = { 0x20, 0x7E, 0xA0, 0xFF, 0x2013, 0x2014, 0x2018, 0x201D, 0x2026, 0x2026, 0x2190, 0x2193, 0 };
    static constexpr ImWchar kTitles[] = { 0x20, 0x7E, 0x2019, 0x2019, 0x2026, 0x2026, 0 };
    const auto add = [&](const uint8_t* data, size_t bytes, float size, const char* name)
    {
        ImFontConfig config;
        config.FontDataOwnedByAtlas = false;
        config.OversampleH = size < 30.0f ? 2 : 1;
        snprintf(config.Name, sizeof(config.Name), "Liberation Sans %s %gpx", name, size);
        return atlas->AddFontFromMemoryTTF(const_cast<uint8_t*>(data), int(bytes), size, &config, size > 60.0f ? kTitles : kAll);
    };
    for (size_t i = 0; i < std::size(kBoldSizes); i++)
        g_bold[i] = add(g_liberationSansBold, sizeof(g_liberationSansBold), kBoldSizes[i], "Bold");
    for (size_t i = 0; i < std::size(kRegularSizes); i++)
        g_regular[i] = add(g_liberationSansRegular, sizeof(g_liberationSansRegular), kRegularSizes[i], "Regular");
}

MenuKit::Canvas MenuKit::Canvas::Make(ImDrawList* list, ImVec2 window, float pixels, float enlarge)
{
    Canvas canvas;
    canvas.list = list;
    canvas.window = window;
    canvas.pixels = pixels;
    // The design is 16:9: in the middle of a wider window, taller in a narrower one.
    const float width = std::min(window.x, window.y * 16.0f / 9.0f);
    // Drawn at nine tenths of the mockup's size, which was large on a desktop screen; 100 % is this size.
    constexpr float kSize = 0.9f;
    canvas.scale = std::max(0.05f, width / 1920.0f * kSize * enlarge);
    canvas.width = width / canvas.scale;
    canvas.height = window.y / canvas.scale;
    canvas.origin = ImVec2(std::floor((window.x - width) * 0.5f), 0.0f);
    return canvas;
}

void MenuKit::Canvas::Fill(const Rect& r, ImU32 color, float radius) const
{
    list->AddRectFilled(At(r.x, r.y), At(r.Right(), r.Bottom()), color, radius * scale);
}

void MenuKit::Canvas::Frame(const Rect& r, ImU32 color, float thickness, float radius) const
{
    const float t = std::max(1.0f, thickness * scale), half = t * 0.5f;
    const ImVec2 a = At(r.x, r.y), b = At(r.Right(), r.Bottom());
    list->AddRect(ImVec2(a.x + half, a.y + half), ImVec2(b.x - half, b.y - half), color, radius * scale, 0, t);
}

void MenuKit::Canvas::Bar(const Rect& r, ImU32 color) const
{
    const ImVec2 at = At(r.x, r.y);
    const float x = std::round(at.x), y = std::round(at.y), height = std::max(4.0f, std::round(r.h * scale));
    const float radius = height * 0.5f, width = std::max(height, r.w * scale);
    list->PathArcTo(ImVec2(x + radius, y + radius), radius, IM_PI * 0.5f, IM_PI * 1.5f);
    list->PathArcTo(ImVec2(x + width - radius, y + radius), radius, -IM_PI * 0.5f, IM_PI * 0.5f);
    list->PathFillConvex(color);
}

void MenuKit::Canvas::Dot(float x, float y, float diameter, ImU32 color) const
{
    list->AddCircleFilled(At(x, y), diameter * 0.5f * scale, color);
}

void MenuKit::Canvas::Arrow(float x, float y, float dx, float dy, float size, ImU32 color) const
{
    const float half = size * 0.5f, wide = size * 0.75f;
    list->AddTriangleFilled(At(x + dx * half, y + dy * half), At(x - dx * half + dy * wide, y - dy * half + dx * wide),
        At(x - dx * half - dy * wide, y - dy * half - dx * wide), color);
}

void MenuKit::Canvas::Clip(const Rect& r) const
{
    list->PushClipRect(At(r.x, r.y), At(r.Right(), r.Bottom()), true);
}

void MenuKit::Canvas::Unclip() const
{
    list->PopClipRect();
}

float MenuKit::Canvas::TextWidth(std::string_view text, float size, bool bold) const
{
    const FontAt font = FontFor(*this, size, bold);
    return font.font->CalcTextSizeA(font.size, FLT_MAX, 0.0f, text.data(), text.data() + text.size()).x / scale;
}

float MenuKit::Canvas::Text(float x, float middle, std::string_view text, float size, ImU32 color, bool bold) const
{
    if (text.empty())
        return 0.0f;
    const FontAt font = FontFor(*this, size, bold);
    const ImVec2 at = At(x, middle);
    list->AddText(font.font, font.size, ImVec2(at.x, at.y - font.size * 0.5f), color, text.data(), text.data() + text.size());
    return TextWidth(text, size, bold);
}

float MenuKit::Canvas::TextRight(float right, float middle, std::string_view text, float size, ImU32 color, bool bold) const
{
    const float w = TextWidth(text, size, bold);
    Text(right - w, middle, text, size, color, bold);
    return w;
}

float MenuKit::Canvas::Paragraph(float x, float y, float wrap, std::string_view text, float size, float lineHeight, ImU32 color, bool bold) const
{
    const FontAt font = FontFor(*this, size, bold);
    const char* at = text.data();
    const char* end = at + text.size();
    float top = y;
    while (at < end)
    {
        const char* next = font.font->CalcWordWrapPositionA(font.size / font.font->FontSize, at, end, wrap * scale);
        if (next == at)
            next = at + 1;
        if (color != 0)
            Text(x, top + lineHeight * 0.5f, std::string_view(at, size_t(next - at)), size, color, bold);
        top += lineHeight;
        at = next;
        while (at < end && *at == ' ')
            at++;
    }
    return top - y;
}

void MenuKit::Canvas::Rule(float y, bool rainbow) const
{
    const float top = std::floor(At(0.0f, y).y), bottom = top + std::max(1.0f, std::round(3.0f * scale));
    if (!rainbow)
    {
        list->AddRectFilled(ImVec2(0.0f, top), ImVec2(window.x, bottom), Color(0x3A3A3A));
        return;
    }
    static constexpr std::pair<float, ImU32> kStops[] = { { 0.0f, Color(0xC9A416) }, { 0.48f, Color(0xE0187A) }, { 0.72f, Color(0x8F3FA0) }, { 1.0f, Color(0x4A6FAE) } };
    for (size_t i = 0; i + 1 < std::size(kStops); i++)
        list->AddRectFilledMultiColor(ImVec2(window.x * kStops[i].first, top), ImVec2(window.x * kStops[i + 1].first, bottom),
            kStops[i].second, kStops[i + 1].second, kStops[i + 1].second, kStops[i].second);
}

void MenuKit::Canvas::Selection(const Rect& r, ImU32 accent) const
{
    constexpr float kLine = 7.0f, kRadius = 12.0f;
    Clip({ r.x, r.y, kLine, r.h });
    Fill(r, accent, kRadius);
    Unclip();
    Clip({ r.x + kLine, r.y, r.w - kLine, r.h });
    Fill(r, Color(0x151515), kRadius);
    Unclip();
}

float MenuKit::Canvas::Button(float x, float middle, std::string_view pad, std::string_view keyboard, bool draw) const
{
    constexpr float kHeight = 34.0f;
    if (!g_usingPad)
    {
        const float textWidth = TextWidth(keyboard, 20.0f), w = std::max(kHeight, textWidth + 22.0f);
        if (draw)
        {
            Frame({ x, middle - kHeight * 0.5f, w, kHeight }, Color(0x6A6A6A), 2.0f, 6.0f);
            Text(x + (w - textWidth) * 0.5f, middle, keyboard, 20.0f, Color(0xCFCFCF));
        }
        return w;
    }
    if (g_playStationPad)
    {
        if (pad.size() == 1) // A, B, X, Y
        {
            if (draw)
            {
                const ImVec2 c = At(x + kHeight * 0.5f, middle);
                const float unit = kHeight * 0.5f * scale, r = unit * 0.5f, line = unit * 0.19f;
                const auto point = [&](float px, float py) { return ImVec2(c.x + px * r, c.y + py * r); };
                list->AddCircleFilled(c, unit, Color(0x2A2A2A));
                if (pad == "A")
                {
                    list->AddLine(point(-0.85f, -0.85f), point(0.85f, 0.85f), Color(0x8AB4F5), line);
                    list->AddLine(point(0.85f, -0.85f), point(-0.85f, 0.85f), Color(0x8AB4F5), line);
                }
                else if (pad == "B")
                    list->AddCircle(c, r, Color(0xF4605C), 0, line);
                else if (pad == "X")
                    list->AddRect(point(-0.85f, -0.85f), point(0.85f, 0.85f), Color(0xEC94CC), 0.0f, 0, line);
                else
                    list->AddTriangle(point(0.0f, -1.1f), point(1.05f, 0.7f), point(-1.05f, 0.7f), Color(0x4FD3A8), line);
            }
            return kHeight;
        }
        pad = pad == "LB" ? "L1" : pad == "RB" ? "R1" : pad;
    }
    const bool directions = pad == "LR" || pad == "UD";
    const float textWidth = directions ? 30.0f : TextWidth(pad, 20.0f), w = std::max(kHeight, textWidth + 18.0f);
    if (!draw)
        return w;
    const uint32_t fill = pad == "A" ? 0x3F8F1F : pad == "B" ? 0xB3201C : pad == "X" ? 0x2160A8 : pad == "Y" ? 0xC79A12 : 0x3C3C3C;
    Fill({ x, middle - kHeight * 0.5f, w, kHeight }, Color(fill), kHeight * 0.5f);
    const float centre = x + w * 0.5f;
    if (pad == "LR")
    {
        Arrow(centre - 9.0f, middle, -1.0f, 0.0f, 9.0f, Color(0xFFFFFF));
        Arrow(centre + 9.0f, middle, 1.0f, 0.0f, 9.0f, Color(0xFFFFFF));
    }
    else if (pad == "UD")
    {
        Arrow(centre - 9.0f, middle, 0.0f, -1.0f, 9.0f, Color(0xFFFFFF));
        Arrow(centre + 9.0f, middle, 0.0f, 1.0f, 9.0f, Color(0xFFFFFF));
    }
    else
        Text(centre - textWidth * 0.5f, middle, pad, 20.0f, Color(0xFFFFFF));
    return w;
}

void MenuKit::Canvas::Fade(int first, float x0, float x1, float left, float right) const
{
    const float from = At(x0, 0.0f).x, to = At(x1, 0.0f).x;
    for (int i = first; i < list->VtxBuffer.Size; i++)
    {
        ImDrawVert& vertex = list->VtxBuffer[i];
        float alpha = 1.0f;
        if (left > 0.0f)
            alpha *= std::clamp((vertex.pos.x - from) / (left * scale), 0.0f, 1.0f);
        if (right > 0.0f)
            alpha *= std::clamp((to - vertex.pos.x) / (right * scale), 0.0f, 1.0f);
        const uint32_t a = uint32_t(float(vertex.col >> IM_COL32_A_SHIFT) * alpha + 0.5f);
        vertex.col = (vertex.col & ~IM_COL32_A_MASK) | (a << IM_COL32_A_SHIFT);
    }
}

bool MenuKit::Canvas::Hovered(const Rect& r) const
{
    const ImVec2 mouse = ImGui::GetIO().MousePos, a = At(r.x, r.y), b = At(r.Right(), r.Bottom());
    return mouse.x >= a.x && mouse.x < b.x && mouse.y >= a.y && mouse.y < b.y;
}

bool MenuKit::Canvas::Clicked(const Rect& r, ImGuiMouseButton button) const
{
    if (!ImGui::GetIO().MouseClicked[button] || !Hovered(r))
        return false;
    g_usingPad = false;
    return true;
}

void MenuKit::Hints(const Canvas& canvas, float right, float middle, const std::vector<Hint>& hints)
{
    constexpr float kSize = 23.0f, kInner = 11.0f, kGap = 34.0f;
    float x = right;
    for (const Hint& hint : hints)
        x -= canvas.Button(0.0f, 0.0f, hint.pad, hint.keyboard, false) + kInner + canvas.TextWidth(hint.text, kSize);
    x -= kGap * float(std::max<size_t>(hints.size(), 1) - 1);
    for (const Hint& hint : hints)
    {
        const float start = x;
        x += canvas.Button(x, middle, hint.pad, hint.keyboard) + kInner;
        const float textWidth = canvas.TextWidth(hint.text, kSize);
        const Rect rect{ start, middle - 22.0f, x + textWidth - start, 44.0f };
        const bool clickable = strcmp(hint.pad, "LR") != 0 && strcmp(hint.pad, "UD") != 0;
        canvas.Text(x, middle, hint.text, kSize, MenuKit::Color(clickable && canvas.Hovered(rect) ? 0xC8C8C8 : 0x8F8F8F));
        if (clickable && canvas.Clicked(rect))
            Push(hint.key);
        x += textWidth + kGap;
    }
}
