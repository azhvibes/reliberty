#pragma once

#include <SDL3/SDL_keycode.h>
#include <imgui.h>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// What the full-screen menus are made of: PC settings (ui/settings_menu.h) and the launcher
// (src/launcher). They are drawn from a design of 1920x1080 units, scaled to the window, on an ImGui
// draw list, and worked with a pad, the keyboard or the mouse. Nothing here depends on the game.
namespace MenuKit
{
    // Input, as the menus take it. Keyboard: arrows, Enter / Space, Esc / Backspace, Delete / X,
    // Tab / Y, Q / E. Pad: D-pad or left stick, A, B or Back, X, Y, LB / RB.
    enum class Key { Up, Down, Left, Right, Accept, Back, Default, Scope, PrevTab, NextTab };

    // Any thread. True when the menus use this key.
    bool OnKeyDown(SDL_Keycode key, bool repeat);
    // Once per frame while a menu is shown: XAMINPUT_GAMEPAD_* buttons and the left stick (-1..1, up
    // is positive). Directions repeat while held.
    void SetPad(uint16_t buttons, float x, float y);
    // Which hints the menus show, for input while none is open.
    void SetUsingPad(bool pad);
    // The pad has PlayStation buttons: Button draws those.
    void SetPlayStationPad(bool playStation);
    bool PadHeld(); // a direction is held, so frames are needed for its repeats
    void Push(Key key);
    // A key by its name ("up", "accept", ...), for tests.
    bool PushNamed(std::string_view name);
    std::vector<Key> TakeKeys();
    // A menu opens: forgets what is waiting, and buttons held since before do nothing.
    void Reset();

    // Before the atlas is built.
    void AddFonts(ImFontAtlas* atlas);

    constexpr ImU32 Color(uint32_t rgb, float alpha = 1.0f)
    {
        return IM_COL32((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255, uint32_t(alpha * 255.0f + 0.5f));
    }

    struct Rect
    {
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
        float Right() const { return x + w; }
        float Bottom() const { return y + h; }
        float Middle() const { return y + h * 0.5f; }
    };

    // Draws in design units.
    struct Canvas
    {
        ImDrawList* list = nullptr;
        float scale = 1.0f;     // window units per design unit
        float pixels = 1.0f;    // pixels per window unit
        ImVec2 origin;
        float width = 1920.0f, height = 1080.0f; // of the design; less when the menus are enlarged
        ImVec2 window;

        // The window's size, and how much larger than the design the menus are to be.
        static Canvas Make(ImDrawList* list, ImVec2 window, float pixels, float enlarge);

        ImVec2 At(float x, float y) const { return { origin.x + x * scale, origin.y + y * scale }; }

        void Fill(const Rect& rect, ImU32 color, float radius = 0.0f) const;
        void Frame(const Rect& rect, ImU32 color, float thickness, float radius = 0.0f) const;
        // Half circles as its ends, on whole pixels: Fill rounds a thin bar less. At least a dot wide.
        void Bar(const Rect& rect, ImU32 color) const;
        void Dot(float centerX, float centerY, float diameter, ImU32 color) const;
        // A triangle pointing along (dx, dy), its tip `size` from its base.
        void Arrow(float centerX, float centerY, float dx, float dy, float size, ImU32 color) const;
        void Clip(const Rect& rect) const;
        void Unclip() const;

        float TextWidth(std::string_view text, float size, bool bold = true) const;
        // One line, centred on `middle`; returns its width.
        float Text(float x, float middle, std::string_view text, float size, ImU32 color, bool bold = true) const;
        float TextRight(float right, float middle, std::string_view text, float size, ImU32 color, bool bold = true) const;
        // Wrapped at `width`; returns the height, without drawing when color is 0.
        float Paragraph(float x, float y, float width, std::string_view text, float size, float lineHeight, ImU32 color, bool bold = false) const;

        // A line across the window; in The Ballad of Gay Tony's colours when `rainbow`.
        void Rule(float y, bool rainbow) const;
        // The selected row: dark, rounded, with a line in the accent colour at its left.
        void Selection(const Rect& rect, ImU32 accent) const;
        // The button for a key: as on the pad (pad: "A", "LB", "LR" and "UD" for directions) or on the
        // keyboard. Returns its width; middle is its vertical centre. 0 as color: measured only.
        float Button(float x, float middle, std::string_view pad, std::string_view keyboard, bool draw = true) const;

        // The vertices added to the list since `first` (VertexCount) fade out towards x0 and x1.
        int VertexCount() const { return list->VtxBuffer.Size; }
        void Fade(int first, float x0, float x1, float left, float right) const;

        bool Hovered(const Rect& rect) const;
        bool Clicked(const Rect& rect, ImGuiMouseButton button = ImGuiMouseButton_Left) const;
    };

    struct Hint { Key key; const char* pad; const char* keyboard; std::string text; };
    // The buttons that work now, right-aligned at `right`; they can be clicked.
    void Hints(const Canvas& canvas, float right, float middle, const std::vector<Hint>& hints);
}
