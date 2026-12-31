// Button prompts for the device in use: PlayStation buttons, or the keys and mouse buttons bound in
// [KeyboardMouse], in place of the Xbox 360 pictures in the game's texts.
//
// The texts name buttons as ~PAD_A~ or, by what they do, ~INPUT_PICKUP~. sub_821DC1E8 (the text after
// the first ~) turns a token into a code: 256 + n a button (n in the order of [BUTTONS] in
// common/data/fonts.dat, below), 1000 + n a radar blip. The game measures a token in sub_821DD718 and
// draws it in sub_821DE770 / sub_821DBDC0: the sprite n + 1 of 0x82B8E500 for a button (textures of
// buttons_360.xtd), a square of 0.06558 of the screen times the text's scale, advancing by its width
// from fonts.dat. Texts are read again every frame, so prompts follow the device at once.
//
// Here the parser returns kCodeBase + n for a picture of ours. The game takes it for a blip (the
// advance is the blips' width, 29, the same as the buttons'), and the hooks below draw it on the
// buttons' path with our sprite, as wide as the picture is. Pictures are drawn on first use
// (ui/button_glyphs.cpp) into guest textures copied from the game's own, and kept.

#include <stdafx.h>
#include "gta4_controls.h"
#include <cpu/ppc_context.h>
#include <hid/hid.h>
#include <kernel/heap.h>
#include <kernel/memory.h>
#include <ui/button_glyphs.h>
#include <user/config.h>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace
{
    constexpr int32_t kCodeBase = 2000, kMaxGlyphs = 512;
    constexpr float kQuadSize = 0.06558f; // 0x82003738

    // The game's buttons, 256 + these.
    enum Button : int32_t
    {
        Up, Down, Left, Right,
        DpadUp, DpadDown, DpadLeft, DpadRight, DpadNone, DpadAll, DpadUpDown, DpadLeftRight,
        LStickUp, LStickDown, LStickLeft, LStickRight, LStickNone, LStickAll, LStickUpDown, LStickLeftRight,
        RStickUp, RStickDown, RStickLeft, RStickRight, RStickNone, RStickAll, RStickUpDown, RStickLeftRight,
        A, B, X, Y, LB, LT, RB, RT, Start, Back, AcceptButton, CancelButton,
        ButtonCount
    };

    // INPUT_* indices (gta4_actions.inl).
    enum Action : uint32_t
    {
        kNextCamera = 0, kJump = 2, kEnter = 3, kAttack = 4, kAim = 6, kLookBehind = 7, kMoveLeft = 12, kMoveRight = 13,
        kMoveUp = 14, kMoveDown = 15, kLookLeft = 16, kLookDown = 19, kDuck = 20, kPickup = 23, kCover = 28,
        kVehGunLeft = 34, kVehGunDown = 37, kVehAttack = 38, kVehAccelerate = 40, kVehBrake = 41, kVehHeadlight = 42,
        kVehExit = 43, kVehHandbrake = 44, kVehLookBehind = 50, kVehHorn = 54, kMenuDown = 64, kMenuUp = 65,
        kMenuLeft = 66, kMenuRight = 67, kPause = 76, kMenuAccept = 77, kMenuCancel = 78, kMenuX = 79, kMenuY = 80,
        kMenuPrevTab = 81, kMenuNextTab = 82, kMenuLT = 83, kMenuRT = 84, kActionCount = 86
    };

    uint32_t Load(uint32_t address) { return ByteSwap(*static_cast<const uint32_t*>(g_memory.Translate(address))); }
    void Store(uint8_t* at, uint32_t value) { value = ByteSwap(value); memcpy(at, &value, 4); }

    struct Glyph
    {
        uint32_t sprite; // guest: a pointer to the texture, as the game's sprites are
        float aspect;
    };

    std::array<Glyph, kMaxGlyphs> g_glyphs;
    std::atomic<int32_t> g_glyphCount{ 0 };
    std::mutex g_mutex; // creation; the texts are read on the game's main and render threads
    std::unordered_map<std::string, int32_t> g_codes;

    const Glyph* Find(int32_t code)
    {
        const int32_t index = code - kCodeBase;
        return index >= 0 && index < g_glyphCount.load(std::memory_order_acquire) ? &g_glyphs[size_t(index)] : nullptr;
    }

    // The code of a picture (ButtonGlyphs::Draw), or -1 while the game's own textures are not loaded.
    int32_t CodeOf(const std::string& spec)
    {
        std::lock_guard lock(g_mutex);
        // The size of the game's pictures; twice that where the game itself is drawn that much larger.
        const uint32_t height = float(Config::ResolutionScale) > 1.5f ? 128 : 64;
        const std::string key = std::to_string(height) + spec;
        if (const auto it = g_codes.find(key); it != g_codes.end())
            return it->second;

        const int32_t index = g_glyphCount.load(std::memory_order_relaxed);
        const uint32_t model = Load(GuestAddress(0x82B8E500) + 4 * (Button::A + 1));
        const uint32_t modelTexture = model != 0 ? Load(model + 24) : 0;
        if (modelTexture == 0 || index >= kMaxGlyphs)
            return -1;

        const ButtonGlyphs::Image image = ButtonGlyphs::Draw(spec, height);
        const uint32_t pitch = (image.width + 31) & ~31u, rows = (image.height + 31) & ~31u;
        auto* pixels = static_cast<uint8_t*>(g_userHeap.AllocPhysical(size_t(pitch) * rows * 4, 0x1000));
        auto* objects = static_cast<uint8_t*>(g_userHeap.Alloc(144));
        if (pixels == nullptr || objects == nullptr)
            return -1;
        memset(pixels, 0, size_t(pitch) * rows * 4);
        for (uint32_t y = 0; y < image.height; y++)
            memcpy(pixels + size_t(y) * pitch * 4, image.rgba.data() + size_t(y) * image.width * 4, size_t(image.width) * 4);

        // The sprite, a rage::grcTextureXenon (+24 its D3DTexture, +28 / +30 the size) and a D3DTexture
        // (+28 the fetch constant): linear k_8_8_8_8, bytes in order.
        const uint32_t sprite = g_memory.MapVirtual(objects), texture = sprite + 16, resource = sprite + 80;
        memset(objects, 0, 144);
        memcpy(objects + 16, g_memory.Translate(model), 64);
        memcpy(objects + 80, g_memory.Translate(modelTexture), 52);
        Store(objects, texture);
        Store(objects + 16 + 8, 1);
        Store(objects + 16 + 24, resource);
        Store(objects + 16 + 28, image.width << 16 | image.height);
        Store(objects + 80 + 4, 1);
        Store(objects + 80 + 28, (Load(modelTexture + 28) & 0x003FFFFF) | (pitch / 32) << 22);
        Store(objects + 80 + 32, (g_memory.MapVirtual(pixels) & 0x1FFFF000) | 6);
        Store(objects + 80 + 36, (image.height - 1) << 13 | (image.width - 1));
        Store(objects + 80 + 48, Load(modelTexture + 48) & 0xFFF); // no mips

        g_glyphs[size_t(index)] = { sprite, float(image.width) / float(image.height) };
        g_glyphCount.store(index + 1, std::memory_order_release);
        g_codes.emplace(key, kCodeBase + index);
        return kCodeBase + index;
    }

    // PlayStation

    std::string PlayStationGlyph(int32_t button, hid::EPromptDevice device)
    {
        switch (button)
        {
        case A: case AcceptButton: return "face:cross";
        case B: case CancelButton: return "face:circle";
        case X: return "face:square";
        case Y: return "face:triangle";
        case LB: return "shoulder:L1";
        case RB: return "shoulder:R1";
        case LT: return "trigger:L2";
        case RT: return "trigger:R2";
        case Start: return device == hid::EPromptDevice::PlayStation3 ? "pill:START" : "pill:OPTIONS";
        case Back: return device == hid::EPromptDevice::PlayStation3 ? "pill:SELECT" : device == hid::EPromptDevice::PlayStation4 ? "pill:SHARE" : "pill:CREATE";
        case LStickNone: return "stick:L3";
        case RStickNone: return "stick:R3";
        case DpadUp: return "dpad:U";
        case DpadDown: return "dpad:D";
        case DpadLeft: return "dpad:L";
        case DpadRight: return "dpad:R";
        case DpadNone: return "dpad:";
        case DpadAll: return "dpad:UDLR";
        case DpadUpDown: return "dpad:UD";
        case DpadLeftRight: return "dpad:LR";
        default: return {}; // the sticks and arrows look the same
        }
    }

    // Keyboard and mouse

    // The label of a key bound in [KeyboardMouse] (an SDL key name).
    std::string KeyLabel(const std::string& key)
    {
        static const std::unordered_map<std::string_view, std::string_view> kShort =
        {
            { "Return", "Enter" }, { "Escape", "Esc" }, { "Left Shift", "Shift" }, { "Right Shift", "R Shift" },
            { "Left Ctrl", "Ctrl" }, { "Right Ctrl", "R Ctrl" }, { "Left Alt", "Alt" }, { "Right Alt", "R Alt" },
            { "PageUp", "PgUp" }, { "PageDown", "PgDn" }, { "Insert", "Ins" }, { "Delete", "Del" }, { "CapsLock", "Caps" },
            { "Comma", "," }, { "Period", "." }, { "Keypad Enter", "Num Enter" },
        };
        if (const auto it = kShort.find(key); it != kShort.end())
            return std::string(it->second);
        if (key.rfind("Keypad ", 0) == 0)
            return "Num " + key.substr(7);
        return key;
    }

    std::string BindingGlyph(const std::string& input)
    {
        if (input == "Mouse1") return "mouse:left";
        if (input == "Mouse2") return "mouse:right";
        if (input == "Mouse3") return "mouse:middle";
        if (input == "Mouse4") return "mouse:4";
        if (input == "Mouse5") return "mouse:5";
        if (input == "WheelUp") return "mouse:up";
        if (input == "WheelDown") return "mouse:down";
        return "key:" + (input.empty() ? std::string("Unbound") : KeyLabel(input));
    }

    std::string ActionGlyph(uint32_t action)
    {
        const std::string input = GTA4Controls::FirstInput(action);
        // Looking and aiming a vehicle's gun: the mouse, unless a key does it.
        const uint32_t look = action >= kLookLeft && action <= kLookDown ? action - kLookLeft :
            action >= kVehGunLeft && action <= kVehGunDown ? action - kVehGunLeft : UINT32_MAX;
        if (input.empty() && look != UINT32_MAX)
            return std::string("mouse:") + "LRUD"[look];
        return BindingGlyph(input);
    }

    // Several directions: one wide key for four letters or arrows (W A S D), else key by key.
    std::string DirectionsGlyph(std::initializer_list<uint32_t> actions)
    {
        std::string merged, apart;
        bool merge = actions.size() > 2;
        for (const uint32_t action : actions)
        {
            const std::string glyph = ActionGlyph(action);
            const std::string label = glyph.rfind("key:", 0) == 0 ? glyph.substr(4) : "";
            merge = merge && (label.size() == 1 || label == "Up" || label == "Down" || label == "Left" || label == "Right");
            merged += (merged.empty() ? "key:" : "\t") + label;
            apart += (apart.empty() ? "" : "\n") + glyph;
        }
        return merge ? merged : apart;
    }

    // The texts name a pad button where the script or the game reads just that; the key is the one of
    // the action the button has in the pad's standard layout.
    std::string KeyboardGlyph(int32_t button)
    {
        const bool menu = GTA4Controls::IsPauseMenuActive(), driving = !menu && GTA4Controls::IsPlayerDriving();
        const auto action = [&](uint32_t inMenu, uint32_t onFoot, uint32_t inVehicle) { return ActionGlyph(menu ? inMenu : driving ? inVehicle : onFoot); };
        const uint32_t up = menu ? kMenuUp : kMoveUp, down = menu ? kMenuDown : kMoveDown, left = menu ? kMenuLeft : kMoveLeft, right = menu ? kMenuRight : kMoveRight;
        switch (button)
        {
        case Up: case DpadUp: return ActionGlyph(kMenuUp);
        case Down: case DpadDown: return ActionGlyph(kMenuDown);
        case Left: case DpadLeft: return ActionGlyph(kMenuLeft);
        case Right: case DpadRight: return ActionGlyph(kMenuRight);
        case DpadNone: case DpadAll: return DirectionsGlyph({ kMenuUp, kMenuLeft, kMenuDown, kMenuRight });
        case DpadUpDown: return DirectionsGlyph({ kMenuUp, kMenuDown });
        case DpadLeftRight: return DirectionsGlyph({ kMenuLeft, kMenuRight });
        case LStickUp: return ActionGlyph(up);
        case LStickDown: return ActionGlyph(down);
        case LStickLeft: return ActionGlyph(left);
        case LStickRight: return ActionGlyph(right);
        case LStickAll: return DirectionsGlyph({ up, left, down, right });
        case LStickUpDown: return DirectionsGlyph({ up, down });
        case LStickLeftRight: return DirectionsGlyph({ left, right });
        case LStickNone: return ActionGlyph(driving ? kVehHorn : kDuck);
        case RStickUp: return "mouse:U";
        case RStickDown: return "mouse:D";
        case RStickLeft: return "mouse:L";
        case RStickRight: return "mouse:R";
        case RStickAll: return "mouse:UDLR";
        case RStickUpDown: return "mouse:UD";
        case RStickLeftRight: return "mouse:LR";
        case RStickNone: return ActionGlyph(driving ? kVehLookBehind : kLookBehind);
        case A: case AcceptButton: return ActionGlyph(kMenuAccept);
        case B: case CancelButton: return ActionGlyph(kMenuCancel);
        case X: return action(kMenuX, kJump, kVehHeadlight);
        case Y: return action(kMenuY, kEnter, kVehExit);
        case LB: return action(kMenuPrevTab, kPickup, kVehAttack);
        case RB: return action(kMenuNextTab, kCover, kVehHandbrake);
        case LT: return action(kMenuLT, kAim, kVehBrake);
        case RT: return action(kMenuRT, kAttack, kVehAccelerate);
        case Start: return ActionGlyph(kPause);
        case Back: return ActionGlyph(kNextCamera);
        default: return {};
        }
    }

    // The action of an INPUT_* token, from the game's table (44 bytes each: the name, its group).
    uint32_t ActionOf(std::string_view token)
    {
        for (uint32_t i = 0; i < kActionCount; i++)
        {
            const char* name = static_cast<const char*>(g_memory.Translate(GuestAddress(0x82A233A0) + i * 44));
            if (token == std::string_view(name, strnlen(name, 40)))
                return i;
        }
        return UINT32_MAX;
    }

    bool IsBound(uint32_t action)
    {
        return action < 68 || (action >= kPause && action < kActionCount); // 68-75: the pad's axes in menus
    }
}

// The code of the token at r3 (see the top).
extern "C" PPC_FUNC(__imp__sub_821DC1E8);
PPC_FUNC(sub_821DC1E8)
{
    const uint32_t text = ctx.r3.u32;
    __imp__sub_821DC1E8(ctx, base);
    const hid::EPromptDevice device = hid::GetPromptDevice();
    if (text == 0 || device == hid::EPromptDevice::Xbox)
        return;

    // Not a button: colours, new lines, blips.
    const char* start = static_cast<const char*>(g_memory.Translate(text));
    size_t length = 0;
    while (length < 40 && start[length] != '~' && start[length] != 0)
        length++;
    const std::string_view token(start, length);
    const bool input = token.substr(0, 6) == "INPUT_";
    if (!input && token.substr(0, 4) != "PAD_" && token != "ACCEPT" && token != "CANCEL")
        return;

    const int32_t button = ctx.r3.s32 >= 256 && ctx.r3.s32 < 256 + ButtonCount ? ctx.r3.s32 - 256 : -1;
    std::string glyph;
    if (device != hid::EPromptDevice::Keyboard)
        glyph = PlayStationGlyph(button, device);
    else if (const uint32_t action = input ? ActionOf(token) : UINT32_MAX; action != UINT32_MAX && IsBound(action))
        glyph = ActionGlyph(action);
    else
        glyph = KeyboardGlyph(button); // PAD_*, and INPUT_PHONE_ACCEPT / _CANCEL (A / B, not actions)
    if (glyph.empty())
        return;
    if (const int32_t code = CodeOf(glyph); code >= 0)
        ctx.r3.s64 = code;
}

// The advance of a token, measured and drawn: f0 is a blip's, before the text's scale.
void GTA4_ButtonGlyphAdvance(PPCRegister& code, PPCRegister& f0)
{
    if (const Glyph* glyph = Find(code.s32))
        f0.f64 = float(f0.f64 + (glyph->aspect - 1.0f) * kQuadSize);
}

// Ours are drawn like buttons (with the text's shadow), not like blips.
bool GTA4_IsButtonGlyph(PPCRegister& code)
{
    return Find(code.s32) != nullptr;
}

void GTA4_ButtonGlyphSprite(PPCRegister& code, PPCRegister& r3)
{
    if (const Glyph* glyph = Find(code.s32))
        r3.u64 = glyph->sprite;
}

// f0: the text's horizontal scale, which the quad's width is a multiple of.
void GTA4_ButtonGlyphWidth(PPCRegister& code, PPCRegister& f0)
{
    if (const Glyph* glyph = Find(code.s32))
        f0.f64 = float(f0.f64 * glyph->aspect);
}
