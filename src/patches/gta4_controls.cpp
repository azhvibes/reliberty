// Keyboard and mouse controls (issue #6). The game keeps one ioValue per player action in CControl
// (player 0 at 0x82ACC138, 4220 bytes): action i (the INPUT_* index, gta4_actions.inl) at
// +2328 + 12 * i. CControl's setup (sub_821ED1D0) maps pad buttons and axes onto them per the
// controller layout chosen in the pause menu, through four rage::ioMapper (sub_82863C28 = Map);
// CControl::Update (sub_821EEA40) runs the mappers, then stamps the time of the last input. Between
// the two (0x821EEB20) the keys and mouse buttons bound in [KeyboardMouse] are merged into the
// values the way a mapper merges its sources, so they work next to the pad and the layout does not
// change them.
//
// ioValue (12 bytes): +0 the value's XOR mask, +2 the current value, +3 the previous one, +4 / +8
// a history slot and buffer. The game reads (current ^ mask): buttons 0..255, axes 0..255 with the
// rest at 127.5 (sub_821EE5C8). A source replaces the current value when it is further from rest.
//
// Mouse look: hooked cameras take the look delta 1:1 (gta4_camera_look.cpp). While none has taken it
// lately (vehicles, the sniper scope, ...), it is turned into look-stick deflection here instead.
//
// Script buttons (issue #10): the mission scripts, the phone among them (answer, hang up, its menus),
// read the pad's buttons, not the actions: IS_BUTTON_PRESSED / IS_BUTTON_JUST_PRESSED(pad, button)
// look up the script pad (CPad, 188 bytes per pad at 0x82ACBD60, new state at +4, old at +84;
// sub_82592940 / sub_82592AA0). The button numbers are the PAD_BUTTON order of the scripts (8-11
// the d-pad, 16 A, 17 B). The menu arrows, accept and cancel keys press those buttons for the scripts
// only, so the actions the pad layout gives A, B and the d-pad (sprint, reload, weapons) stay off.
// The other buttons are pressed by the key of the action they have on the pad (kScriptButtons), the
// one the prompts show. The sticks (0-3, and GET_POSITION_OF_ANALOGUE_STICKS) follow the movement
// keys, in a vehicle the steering ones, and the look keys and the mouse. Darts, pool, vendors,
// wardrobes, taxis and many missions need them.
//
// Drive-by aim (issue #10): the pad's drive-by aims and fires while VEH_ATTACK is held. In a vehicle,
// sub_82442D38(ped) (the trigger held) starts the drive-by and keeps it aiming; the drive-by task
// only shoots while VEH_ATTACK itself is held (its fire flag, read directly). While Key_VehAim is
// held and the player is in a vehicle, sub_82442D38 sees VEH_ATTACK held: the gun comes up and
// stays up, and fires with the fire key. The reticle (sub_8212C320) gets the same. See
// docs/engine-notes.md (issue #10).

#include <stdafx.h>
#include "gta4_controls.h"
#include <cpu/ppc_context.h>
#include <kernel/memory.h>
#include <hid/hid.h>
#include <os/logger.h>
#include <ui/imgui_menu.h>
#include <ui/game_window.h>
#include <user/config.h>
#include <debugging/debug_options.h>
#include <SDL3/SDL.h>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <cmath>
#include <string>
#include <vector>

bool GTA4_CameraLookActive(); // gta4_camera_look.cpp
extern std::atomic<int64_t> g_gameplayStartNs; // kernel/xam.cpp

namespace
{
    enum class Kind { Button, AxisNeg, AxisPos };

    struct Action
    {
        uint32_t index;
        const char* name;
        Kind kind;
        ConfigDef<std::string>* binding;
    };

    const Action kActions[] =
    {
#define GTA4_ACTION(index, name, kind, binding) { index, #name, Kind::kind, &Config::Key_##name },
#include "gta4_actions.inl"
#undef GTA4_ACTION
    };

    constexpr uint32_t kActionsOffset = 2328;
    constexpr uint32_t kPadIndexOffset = 3412;
    constexpr uint32_t kLookLeft = 16, kLookUp = 18;
    constexpr uint32_t kMoveFirst = 12, kMoveLast = 15;
    constexpr uint32_t kFrontendFirst = 64, kFrontendLast = 84;
    constexpr uint32_t kMenuOnlyFirst = 79, kMenuOnlyLast = 84;
    constexpr uint32_t kVehAttack = 38;
    constexpr uint32_t kVehMoveFirst = 30, kVehMoveLast = 33; // steer, lean / pitch

    // Fields of the player info and the ped that moved in EFLC (its CPed is 16 to 32 bytes larger).
#ifdef RELIBERTY_GAME_EFLC
    constexpr uint32_t kInfoPed = 1400, kPedFlags = 572, kPedVehicle = 2688;
#else
    constexpr uint32_t kInfoPed = 1384, kPedFlags = 568, kPedVehicle = 2656;
#endif
    constexpr uint32_t kVehicleDriver = 3904;

    // The player's ped (sub_822FDDA0(0): the player index at 0x82A2CFC8, the player infos at
    // 0x82C51C10, the ped at +1384) drives a vehicle (sub_82236588: ped+568 bit 0x20000000, the
    // vehicle at ped+2656, its driver at vehicle+3904).
    bool PlayerDriving()
    {
        auto load = [](uint32_t address) { return ByteSwap(*static_cast<const uint32_t*>(g_memory.Translate(address))); };
        const uint32_t player = load(GuestAddress(0x82A2CFC8));
        if (player >= 32)
            return false;
        const uint32_t info = load(GuestAddress(0x82C51C10) + player * 4);
        if (info == 0)
            return false;
        const uint32_t ped = load(info + kInfoPed);
        if (ped == 0 || (load(ped + kPedFlags) & 0x20000000) == 0)
            return false;
        const uint32_t vehicle = load(ped + kPedVehicle);
        return vehicle != 0 && load(vehicle + kVehicleDriver) == ped;
    }

    // The actions that press the script pad's buttons 4..19 (PAD_BUTTON numbers), by where the player is.
    struct ScriptButton { uint32_t menu, onFoot, inVehicle; };
    constexpr uint32_t kFirstScriptButton = 4;
    constexpr ScriptButton kScriptButtons[] =
    {
        { 81, 23, 38 }, // 4 LB: MenuPrevTab, Pickup, VehAttack
        { 83, 6, 41 },  // 5 LT: MenuLT, Aim, VehBrake
        { 82, 28, 44 }, // 6 RB: MenuNextTab, Cover, VehHandbrake
        { 84, 4, 40 },  // 7 RT: MenuRT, Attack, VehAccelerate
        { 65, 65, 65 }, // 8 d-pad up: MenuUp
        { 64, 64, 64 }, // 9 d-pad down: MenuDown
        { 66, 66, 66 }, // 10 d-pad left: MenuLeft
        { 67, 67, 67 }, // 11 d-pad right: MenuRight
        { 76, 76, 76 }, // 12 Start: Pause
        { 0, 0, 0 },    // 13 Back: NextCamera
        { 79, 2, 42 },  // 14 X: MenuX, Jump, VehHeadlight
        { 80, 3, 43 },  // 15 Y: MenuY, Enter, VehExit
        { 77, 77, 77 }, // 16 A: MenuAccept
        { 78, 78, 78 }, // 17 B: MenuCancel
        { 20, 20, 54 }, // 18 L3: Duck, VehHorn
        { 7, 7, 50 },   // 19 R3: LookBehind, VehLookBehind
    };
    constexpr uint32_t kPickup = 23;
    constexpr uint32_t kScriptLB = 4;

    // A binding's inputs: scancodes, mouse buttons (1..5), wheel directions.
    struct Input
    {
        enum class Type { Key, MouseButton, WheelUp, WheelDown } type;
        int code;
    };

    std::vector<Input> Parse(const std::string& binding)
    {
        std::vector<Input> inputs;
        size_t at = 0;
        while (at <= binding.size())
        {
            size_t end = binding.find(',', at);
            if (end == std::string::npos)
                end = binding.size();
            std::string token = binding.substr(at, end - at);
            at = end + 1;
            while (!token.empty() && token.front() == ' ') token.erase(token.begin());
            while (!token.empty() && token.back() == ' ') token.pop_back();
            if (token.empty())
                continue;
            if (SDL_strncasecmp(token.c_str(), "Mouse", 5) == 0 && token.size() == 6 && token[5] >= '1' && token[5] <= '5')
            {
                // Mouse1..5 = left, right, middle, back, forward (SDL numbers middle 2, right 3).
                constexpr int kButtons[] = { SDL_BUTTON_LEFT, SDL_BUTTON_RIGHT, SDL_BUTTON_MIDDLE, SDL_BUTTON_X1, SDL_BUTTON_X2 };
                inputs.push_back({ Input::Type::MouseButton, kButtons[token[5] - '1'] });
            }
            else if (SDL_strcasecmp(token.c_str(), "WheelUp") == 0)
                inputs.push_back({ Input::Type::WheelUp, 0 });
            else if (SDL_strcasecmp(token.c_str(), "WheelDown") == 0)
                inputs.push_back({ Input::Type::WheelDown, 0 });
            else if (SDL_strcasecmp(token.c_str(), "Comma") == 0)
                inputs.push_back({ Input::Type::Key, int(SDL_SCANCODE_COMMA) });
            else if (SDL_strcasecmp(token.c_str(), "Period") == 0)
                inputs.push_back({ Input::Type::Key, int(SDL_SCANCODE_PERIOD) });
            else if (const SDL_Scancode code = SDL_GetScancodeFromName(token.c_str()); code != SDL_SCANCODE_UNKNOWN)
                inputs.push_back({ Input::Type::Key, int(code) });
            else
                LOGF_WARNING("[KeyboardMouse] unknown key \"{}\" in \"{}\"", token, binding);
        }
        return inputs;
    }

    struct Bindings
    {
        std::vector<Input> actions[std::size(kActions)];
        std::vector<Input> walk;
        std::vector<Input> vehAim;
    };

    // The settings menu changes bindings from another thread (SetBinding): they are parsed again
    // at the next update.
    std::mutex g_bindingsMutex;
    std::atomic<uint32_t> g_bindingsVersion{ 1 };

    std::array<std::atomic<bool>, SDL_SCANCODE_COUNT> g_boundKeys{}; // IsBoundKey

    void UpdateBoundKeys(const Bindings& bindings)
    {
        std::array<bool, SDL_SCANCODE_COUNT> bound{};
        const auto add = [&](const std::vector<Input>& inputs)
        {
            for (const Input& input : inputs)
                if (input.type == Input::Type::Key && input.code >= 0 && input.code < int(bound.size()))
                    bound[size_t(input.code)] = true;
        };
        for (const std::vector<Input>& inputs : bindings.actions)
            add(inputs);
        add(bindings.walk);
        add(bindings.vehAim);
        for (size_t i = 0; i < bound.size(); i++)
            g_boundKeys[i].store(bound[i], std::memory_order_relaxed);
    }

    const Bindings& GetBindings()
    {
        static Bindings s_bindings;
        static uint32_t s_version = 0;
        if (const uint32_t version = g_bindingsVersion.load(); version != s_version)
        {
            std::lock_guard lock(g_bindingsMutex);
            for (size_t i = 0; i < std::size(kActions); i++)
                s_bindings.actions[i] = Parse(kActions[i].binding->Value);
            s_bindings.walk = Parse(Config::Key_Walk.Value);
            s_bindings.vehAim = Parse(Config::Key_VehAim.Value);
            UpdateBoundKeys(s_bindings);
            s_version = version;
        }
        return s_bindings;
    }

    // One wheel notch is a press for one update, then a release for one.
    struct Wheel
    {
        bool pressed = false;
        bool Step(int& pending)
        {
            if (pressed)
                pressed = false;
            else if (pending > 0)
            {
                pending--;
                pressed = true;
            }
            return pressed;
        }
    };

    struct InputState
    {
        const bool* keys;
        int keyCount;
        SDL_MouseButtonFlags mouse;
        bool wheelUp, wheelDown;
        std::vector<Input> autoKeys; // inputs AUTOKEY holds ("key:<binding>")

        bool Pressed(const std::vector<Input>& inputs, const std::vector<const std::vector<Input>*>& except = {}) const
        {
            for (const Input& input : inputs)
            {
                if (std::any_of(except.begin(), except.end(), [&](const std::vector<Input>* other) {
                        return std::any_of(other->begin(), other->end(), [&](const Input& o) { return o.type == input.type && o.code == input.code; });
                    }))
                    continue;
                if (std::any_of(autoKeys.begin(), autoKeys.end(), [&](const Input& held) { return held.type == input.type && held.code == input.code; }))
                    return true;
                switch (input.type)
                {
                case Input::Type::Key:
                    if (input.code < keyCount && keys[input.code])
                        return true;
                    break;
                case Input::Type::MouseButton:
                    if (mouse & SDL_BUTTON_MASK(input.code))
                        return true;
                    break;
                case Input::Type::WheelUp:
                    if (wheelUp)
                        return true;
                    break;
                case Input::Type::WheelDown:
                    if (wheelDown)
                        return true;
                    break;
                }
            }
            return false;
        }
    };

    // Merges `value` (as the game reads it: 0..255) into the ioValue when it is further from rest.
    void Merge(uint8_t* io, float value, bool axis)
    {
        const float rest = axis ? 127.5f : 0.0f;
        const uint8_t mask = io[0];
        const uint8_t current = io[2] ^ mask;
        if (std::fabs(value - rest) <= std::fabs(float(current) - rest))
            return;
        const uint8_t stored = uint8_t(std::lround(std::clamp(value, 0.0f, 255.0f))) ^ mask;
        io[2] = stored;
        if (const uint32_t history = ByteSwap(*reinterpret_cast<const uint32_t*>(io + 8)); history != 0)
            *static_cast<uint8_t*>(g_memory.Translate(history + (uint32_t(io[4]) << 3))) = stored;
    }

    std::atomic<int> g_wheelUp{ 0 }, g_wheelDown{ 0 };
    std::atomic<uint16_t> g_padButtons{ 0 }; // GTA4Controls::PadButtons
    constexpr uint32_t kPhoneTakeOut = 21, kPhonePutAway = 22;

    // Script pad buttons (bit = PAD_BUTTON number) the keys hold in this and the previous update, and
    // whether Key_VehAim is held. Written by CControl::Update and read by the scripts and the
    // drive-by, all on the game thread.
    uint32_t g_scriptButtons = 0, g_scriptButtonsBefore = 0;
    // The same for the menu actions that are off outside the pause menu (bit = the index - kMenuOnlyFirst):
    // the TV's volume, for one.
    uint32_t g_scriptMenuActions = 0, g_scriptMenuActionsBefore = 0;
    // The script pad's sticks (left x, y, right x, y) the keys and mouse push: -128..127, down and
    // right positive.
    int32_t g_scriptSticks[4] = {};
    bool g_vehAim = false;

    // Testing aid: RELIBERTY_AUTOKEY=<start s>,<end s>,<action>[;...] holds an action (the names in
    // gta4_actions.inl, e.g. MoveUp, Sprint, Enter, or VehAim for Key_VehAim) between those times
    // after gameplay start, as if its key were held; "key:<keys>" (e.g. key:Keypad 8, key:Mouse2)
    // holds keys or buttons instead, through the bindings.
    struct AutoKey { float start, end; std::string action; };

    const std::vector<AutoKey>& AutoKeys()
    {
        static const std::vector<AutoKey> s_keys = []
        {
            std::vector<AutoKey> keys;
            if (const char* value = Debug::Get("AUTOKEY"))
            {
                float start, end;
                char name[64];
                int consumed = 0;
                while (sscanf(value, "%f,%f,%63[^;]%n", &start, &end, name, &consumed) == 3)
                {
                    keys.push_back({ start, end, name });
                    value += consumed;
                    if (*value != ';')
                        break;
                    ++value;
                }
            }
            return keys;
        }();
        return s_keys;
    }

    bool AutoKeyHeld(const char* action, float seconds)
    {
        for (const AutoKey& key : AutoKeys())
            if (seconds >= key.start && seconds < key.end && key.action == action)
                return true;
        return false;
    }

    // Mouse look for cameras without a 1:1 hook: look-stick deflection for the delta's turn rate.
    // About 3 rad/s at full deflection; the root undoes the cameras' squared response and the
    // offset skips the 0.25 deadzone.
    float LookDeflection(float radians, float seconds)
    {
        constexpr float kFullRate = 3.0f;
        if (radians == 0.0f || seconds <= 0.0f)
            return 0.0f;
        const float n = std::min(1.0f, std::sqrt(std::fabs(radians / seconds) / kFullRate));
        return std::copysign(0.25f + 0.75f * n, radians);
    }
}

bool GTA4Controls::IsPauseMenuActive()
{
    // The byte the IS_PAUSE_MENU_ACTIVE native returns (sub_8259B7D0); CControl::Update then only
    // updates the frontend mapper.
    return *static_cast<const uint8_t*>(g_memory.Translate(GuestAddress(0x82BEC860))) != 0;
}

float GTA4Controls::MouseRadiansPerCount()
{
    const float steps = std::clamp(float(Config::MouseSensitivity), 0.0f, 10.0f);
    return 0.002f * std::exp2((steps - 5.0f) / 2.5f);
}

uint32_t GTA4Controls::ScriptButtonAction(uint32_t button, bool menu, bool driving)
{
    const ScriptButton& actions = kScriptButtons[button - kFirstScriptButton];
    return menu ? actions.menu : driving ? actions.inVehicle : actions.onFoot;
}

bool GTA4Controls::IsPlayerDriving()
{
    return PlayerDriving();
}

std::string GTA4Controls::FirstInput(uint32_t action)
{
    std::lock_guard lock(g_bindingsMutex);
    for (const Action& a : kActions)
    {
        if (a.index != action)
            continue;
        const std::string& binding = a.binding->Value;
        for (size_t at = 0; at < binding.size();)
        {
            const size_t end = std::min(binding.find(',', at), binding.size());
            const size_t first = binding.find_first_not_of(' ', at);
            if (first < end)
                return binding.substr(first, binding.find_last_not_of(' ', end - 1) + 1 - first);
            at = end + 1;
        }
    }
    return {};
}

bool GTA4Controls::IsBoundKey(int scancode)
{
    return scancode >= 0 && scancode < int(g_boundKeys.size()) && g_boundKeys[size_t(scancode)].load(std::memory_order_relaxed);
}

uint16_t GTA4Controls::PadButtons()
{
    return g_padButtons.load(std::memory_order_relaxed);
}

void GTA4Controls::SetBinding(ConfigDef<std::string, false>* binding, const std::string& value)
{
    {
        std::lock_guard lock(g_bindingsMutex);
        *binding = value;
    }
    g_bindingsVersion++;
}

void hid::AddWheel(int notches)
{
    if (notches > 0)
        g_wheelUp += notches;
    else if (notches < 0)
        g_wheelDown -= notches;
}

// CControl::Update (sub_821EEA40) after its mappers.
void GTA4_InjectControls(PPCRegister& r31)
{
    const uint32_t control = r31.u32;
    if (ByteSwap(*static_cast<const uint32_t*>(g_memory.Translate(control + kPadIndexOffset))) != 0)
        return;

    static Wheel s_wheelUp, s_wheelDown;
    int up = g_wheelUp.exchange(0), down = g_wheelDown.exchange(0);
    static int s_pendingUp = 0, s_pendingDown = 0;
    s_pendingUp = std::min(s_pendingUp + up, 8);
    s_pendingDown = std::min(s_pendingDown + down, 8);

    float autoKeySeconds = -1.0f;
    if (!AutoKeys().empty())
        if (const int64_t start = g_gameplayStartNs.load(std::memory_order_relaxed); start != 0)
            autoKeySeconds = float(double(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count() - start) * 1e-9);

    g_padButtons = 0;
    g_vehAim = false;
    // The game updates two CControls a frame for this pad, the player's first. The scripts' pad moves
    // on with that one only: the other would end every press and mouse movement at once.
    const bool scriptPad = control == GuestAddress(0x82ACC138);
    float scriptYaw = 0.0f, scriptPitch = 0.0f;
    bool scriptLook = false;
    if (scriptPad)
    {
        g_scriptButtonsBefore = g_scriptButtons;
        g_scriptButtons = 0;
        g_scriptMenuActionsBefore = g_scriptMenuActions;
        g_scriptMenuActions = 0;
        std::fill(std::begin(g_scriptSticks), std::end(g_scriptSticks), 0);
        scriptLook = hid::TakeScriptLookDelta(scriptYaw, scriptPitch);
    }
    if (!GameWindow::s_isFocused && !Config::AllowBackgroundInput && autoKeySeconds < 0.0f)
        return;
    // The cheats and settings menus have the keyboard and mouse (their scrolling isn't kept for later either).
    if (ImGuiMenu::BlocksInput())
    {
        s_pendingUp = s_pendingDown = 0;
        return;
    }

    int keyCount = 0;
    InputState input{ SDL_GetKeyboardState(&keyCount), 0, SDL_GetMouseState(nullptr, nullptr), false, false };
    input.keyCount = keyCount;
    input.wheelUp = s_wheelUp.Step(s_pendingUp);
    input.wheelDown = s_wheelDown.Step(s_pendingDown);
    if (autoKeySeconds >= 0.0f)
        for (const AutoKey& key : AutoKeys())
            if (key.action.rfind("key:", 0) == 0 && autoKeySeconds >= key.start && autoKeySeconds < key.end)
                for (const Input& held : Parse(key.action.substr(4)))
                    input.autoKeys.push_back(held);

    const bool menu = GTA4Controls::IsPauseMenuActive();
    const Bindings& bindings = GetBindings();
    const bool walk = input.Pressed(bindings.walk);
    uint8_t* values = static_cast<uint8_t*>(g_memory.Translate(control + kActionsOffset));
    uint16_t padButtons = 0;
    uint32_t scriptButtons = 0;
    float scriptSticks[4] = {}; // -1..1
    const bool driving = PlayerDriving();

    // While driving, the keys of the vehicle's steering and lean / pitch (Keypad 8 by default) don't
    // also press the phone and menu arrows (Keypad 8 is also Up): flying forward would take out the
    // phone. A key held that way stays off until released, so leaving the vehicle doesn't press it.
    std::vector<const std::vector<Input>*> vehicleMoves;
    if (!menu && driving)
        for (size_t i = 0; i < std::size(kActions); i++)
            if (kActions[i].index >= kVehMoveFirst && kActions[i].index <= kVehMoveLast)
                vehicleMoves.push_back(&bindings.actions[i]);
    static bool s_vehicleHeld[std::size(kActions)] = {};

    for (size_t i = 0; i < std::size(kActions); i++)
    {
        const Action& action = kActions[i];
        const bool frontend = action.index >= kFrontendFirst && action.index <= kFrontendLast;
        if (menu && !frontend)
            continue;
        if (!menu && action.index >= kMenuOnlyFirst && action.index <= kMenuOnlyLast)
        {
            if (scriptPad && (input.Pressed(bindings.actions[i]) || (autoKeySeconds >= 0.0f && AutoKeyHeld(action.name, autoKeySeconds))))
                g_scriptMenuActions |= 1u << (action.index - kMenuOnlyFirst);
            continue;
        }
        const bool dpad = action.index == kPhoneTakeOut || action.index == kPhonePutAway || (action.index >= 64 && action.index <= 67);
        bool pressed = input.Pressed(bindings.actions[i]);
        if (dpad)
        {
            if (!pressed)
                s_vehicleHeld[i] = false;
            else if (!vehicleMoves.empty())
            {
                pressed = input.Pressed(bindings.actions[i], vehicleMoves);
                s_vehicleHeld[i] = s_vehicleHeld[i] || !pressed;
            }
            else if (s_vehicleHeld[i])
                pressed = false;
        }
        if (!pressed && !(autoKeySeconds >= 0.0f && AutoKeyHeld(action.name, autoKeySeconds)))
            continue;

        for (uint32_t button = kFirstScriptButton; button < kFirstScriptButton + std::size(kScriptButtons); button++)
            if (action.index == GTA4Controls::ScriptButtonAction(button, menu, driving))
                scriptButtons |= 1u << button;
        // Texts that name Pickup may belong to a script that reads LB, in a vehicle as well.
        if (action.index == kPickup)
            scriptButtons |= 1u << kScriptLB;
        // Left, right, up, down.
        if (const uint32_t direction = action.index - (driving ? kVehMoveFirst : kMoveFirst); direction < 4)
            scriptSticks[direction / 2] += (direction & 1 ? 1.0f : -1.0f) * (walk ? 0.5f : 1.0f);
        if (const uint32_t direction = action.index - kLookLeft; direction < 4)
            scriptSticks[2 + direction / 2] += direction & 1 ? 1.0f : -1.0f;
        if (action.index == kPhoneTakeOut)
            padButtons |= XAMINPUT_GAMEPAD_DPAD_UP;
        else if (action.index == kPhonePutAway)
            padButtons |= XAMINPUT_GAMEPAD_DPAD_DOWN;
        uint8_t* io = values + action.index * 12;
        switch (action.kind)
        {
        case Kind::Button:
            Merge(io, 255.0f, false);
            break;
        case Kind::AxisNeg:
        case Kind::AxisPos:
        {
            const bool move = action.index >= kMoveFirst && action.index <= kMoveLast;
            const float amount = (move && walk ? 0.5f : 1.0f) * 127.5f;
            Merge(io, action.kind == Kind::AxisNeg ? 127.5f - amount : 127.5f + amount, true);
            break;
        }
        }
    }

    g_padButtons = padButtons;
    // The d-pad the phone keys hold reaches the script pad itself (one update later): pressing it
    // here too would make two presses.
    if (padButtons & XAMINPUT_GAMEPAD_DPAD_UP)
        scriptButtons &= ~(1u << 8);
    if (padButtons & XAMINPUT_GAMEPAD_DPAD_DOWN)
        scriptButtons &= ~(1u << 9);
    if (scriptPad)
        g_scriptButtons = scriptButtons;
    g_vehAim = !menu && (input.Pressed(bindings.vehAim) || (autoKeySeconds >= 0.0f && AutoKeyHeld("VehAim", autoKeySeconds)));

    // Mouse look where no camera takes it 1:1.
    static auto s_previous = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const float seconds = std::chrono::duration<float>(now - s_previous).count();
    s_previous = now;
    if (!menu && Config::MouseLook && scriptLook)
    {
        scriptSticks[2] += LookDeflection(scriptYaw, seconds);
        scriptSticks[3] -= LookDeflection(scriptPitch, seconds);
    }
    for (size_t i = 0; scriptPad && i < std::size(scriptSticks); i++)
        g_scriptSticks[i] = int32_t(std::lround(std::clamp(scriptSticks[i] * 128.0f, -128.0f, 127.0f)));
    if (!menu && Config::MouseLook && !GTA4_CameraLookActive())
    {
        float yaw, pitch;
        if (hid::TakeLookDelta(yaw, pitch))
        {
            // Right is positive on LOOK_LEFT/RIGHT, up is negative on LOOK_UP/DOWN; the pad feeds both halves.
            const float x = 127.5f + 127.5f * LookDeflection(yaw, seconds);
            const float y = 127.5f - 127.5f * LookDeflection(pitch, seconds);
            for (uint32_t k = 0; k < 2; k++)
            {
                Merge(values + (kLookLeft + k) * 12, x, true);
                Merge(values + (kLookUp + k) * 12, y, true);
            }
        }
    }
}

namespace
{
    // A stick of the script pad: the keys' or mouse's value when it is further out than the pad's.
    int32_t ScriptStick(uint32_t axis, int32_t pad)
    {
        return std::abs(g_scriptSticks[axis]) > std::abs(pad) ? g_scriptSticks[axis] : pad;
    }
}

// IS_BUTTON_PRESSED and GET_PAD_STATE: sub_82592940(pad, button) returns the button's value in the
// script pad. Pads 0-3 all read the player's pad.
extern "C" PPC_FUNC(__imp__sub_82592940);
PPC_FUNC(sub_82592940)
{
    const uint32_t pad = ctx.r3.u32, button = ctx.r4.u32;
    __imp__sub_82592940(ctx, base);
    if (pad < 4 && button < 4)
        ctx.r3.s64 = ScriptStick(button, ctx.r3.s32);
    else if (ctx.r3.u32 == 0 && pad < 4 && button < 32 && (g_scriptButtons >> button & 1) != 0)
        ctx.r3.u64 = 255;
}

// IS_BUTTON_JUST_PRESSED: sub_82592AA0(pad, button), pressed in the script pad's new state and not
// in its old one.
extern "C" PPC_FUNC(__imp__sub_82592AA0);
PPC_FUNC(sub_82592AA0)
{
    const uint32_t pad = ctx.r3.u32, button = ctx.r4.u32;
    __imp__sub_82592AA0(ctx, base);
    if ((ctx.r3.u32 & 0xFF) == 0 && pad < 4 && button < 32 && ((g_scriptButtons & ~g_scriptButtonsBefore) >> button & 1) != 0)
        ctx.r3.u64 = 1;
}

// IS_CONTROL_PRESSED and IS_CONTROL_JUST_PRESSED: sub_82592F40 / sub_82592FB8(which CControl, action).
extern "C" PPC_FUNC(__imp__sub_82592F40);
PPC_FUNC(sub_82592F40)
{
    const uint32_t action = ctx.r4.u32 - kMenuOnlyFirst;
    __imp__sub_82592F40(ctx, base);
    if (action < 32 && (g_scriptMenuActions >> action & 1) != 0)
        ctx.r3.u64 = 1;
}

extern "C" PPC_FUNC(__imp__sub_82592FB8);
PPC_FUNC(sub_82592FB8)
{
    const uint32_t action = ctx.r4.u32 - kMenuOnlyFirst;
    __imp__sub_82592FB8(ctx, base);
    if (action < 32 && ((g_scriptMenuActions & ~g_scriptMenuActionsBefore) >> action & 1) != 0)
        ctx.r3.u64 = 1;
}

// GET_POSITION_OF_ANALOGUE_STICKS(pad, &left x, &left y, &right x, &right y); r3 is the call context,
// +8 the arguments.
extern "C" PPC_FUNC(__imp__sub_82593668);
PPC_FUNC(sub_82593668)
{
    const uint32_t* arguments = static_cast<const uint32_t*>(g_memory.Translate(
        ByteSwap(*static_cast<const uint32_t*>(g_memory.Translate(ctx.r3.u32 + 8)))));
    uint32_t values[5];
    for (size_t i = 0; i < std::size(values); i++)
        values[i] = ByteSwap(arguments[i]);
    __imp__sub_82593668(ctx, base);
    if (int32_t(values[0]) >= 4)
        return;
    for (uint32_t axis = 0; axis < 4; axis++)
    {
        uint32_t* out = static_cast<uint32_t*>(g_memory.Translate(values[1 + axis]));
        *out = ByteSwap(uint32_t(ScriptStick(axis, int32_t(ByteSwap(*out)))));
    }
}

PPC_EXTERN_FUNC(sub_823C6AB0); // the ped's CControl when it is the local player's ped, else 0
PPC_EXTERN_FUNC(sub_82236588); // the ped is in a vehicle
PPC_EXTERN_FUNC(sub_822FDDA0); // the ped of player r3

namespace
{
    // VEH_ATTACK's ioValue while Key_VehAim is held and `ped` is the player in a vehicle, else null.
    // Clobbers the volatile registers.
    uint8_t* VehAimValue(PPCContext& ctx, uint8_t* base, uint32_t ped)
    {
        if (!g_vehAim || ped == 0)
            return nullptr;
        ctx.r3.u32 = ped;
        sub_823C6AB0(ctx, base);
        const uint32_t control = ctx.r3.u32;
        if (control == 0)
            return nullptr;
        ctx.r3.u32 = ped;
        sub_82236588(ctx, base);
        if ((ctx.r3.u32 & 0xFF) == 0)
            return nullptr;
        return static_cast<uint8_t*>(g_memory.Translate(control + kActionsOffset + kVehAttack * 12));
    }

    // While Key_VehAim is held and `ped` is the player in a vehicle, shows VEH_ATTACK held until
    // Release. Clobbers the volatile registers.
    struct VehAimHold
    {
        uint8_t* io = nullptr;
        uint8_t current = 0;

        VehAimHold(PPCContext& ctx, uint8_t* base, uint32_t ped) : io(VehAimValue(ctx, base, ped))
        {
            if (io == nullptr)
                return;
            current = io[2];
            io[2] = uint8_t(0xFF ^ io[0]);
        }

        void Release()
        {
            if (io != nullptr)
                io[2] = current;
        }
    };
}

// The trigger held (sub_82442D38(ped)): in a vehicle VEH_ATTACK (VEH_ATTACK2 in type 4), on foot
// ATTACK and others. Starts the player's drive-by and keeps it going; with Key_VehAim held it sees
// VEH_ATTACK held, the game's own conditions (controls off, ...) still apply.
extern "C" PPC_FUNC(__imp__sub_82442D38);
PPC_FUNC(sub_82442D38)
{
    const uint32_t ped = ctx.r3.u32;
    VehAimHold hold(ctx, base, ped);
    ctx.r3.u32 = ped;
    __imp__sub_82442D38(ctx, base);
    hold.Release();
}

// The player's reticle (sub_8212C320, no arguments): in a vehicle with a drive-by task (type 1049)
// it shows while VEH_ATTACK is held, read directly. With Key_VehAim it shows while aiming too.
extern "C" PPC_FUNC(__imp__sub_8212C320);
PPC_FUNC(sub_8212C320)
{
    uint32_t ped = 0;
    if (g_vehAim)
    {
        ctx.r3.u32 = 0;
        sub_822FDDA0(ctx, base);
        ped = ctx.r3.u32;
    }
    VehAimHold hold(ctx, base, ped);
    __imp__sub_8212C320(ctx, base);
    hold.Release();
}
